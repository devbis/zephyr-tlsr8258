/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * IEEE 802.15.4 driver for the WCH CH579 radio.
 *
 * The CH579 has no 802.15.4 MAC. Its BLE link layer engine has a second PHY mode,
 * selected with bit 7 of LLE register 0x50, that runs the 2.4 GHz O-QPSK PHY at
 * 250 kbit/s. The FCS, the frame validation, the address filter and the acknowledgments
 * are done here, the last from the interrupt.
 *
 * Not implemented: hardware CSMA-CA, energy scan, TX power control, timed TX/RX.
 */

#define DT_DRV_COMPAT wch_ch579_ieee802154

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(ieee802154_wch_ch579, CONFIG_IEEE802154_DRIVER_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/irq.h>
#include <zephyr/net/ieee802154_frame.h>
#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <string.h>

#include "ieee802154_wch_ch579_rf.h"

#define CH579_DMA   DT_INST_REG_ADDR_BY_IDX(0, 0)
#define CH579_BB    (CH579_DMA + 0x100U)
#define CH579_LLE   (CH579_DMA + 0x200U)
#define CH579_RFEND DT_INST_REG_ADDR_BY_IDX(0, 1)

#define CH579_CLK_SYS_CFG 0x40001008U

#define CH579_CHANNEL_MIN 11U
#define CH579_CHANNEL_MAX 26U
#define CH579_MAX_PSDU    127U
#define CH579_FCS_LEN     2U

/* LLE+0x50 value that selects the radio state and PHY. Bit 7 is the 802.15.4 PHY. */
#define CH579_LLE_MODE_IDLE  0x5dU
#define CH579_LLE_MODE_15_4_TX 0x9aU
#define CH579_LLE_MODE_15_4_RX 0x99U

/* Offsets of the synthesizer from the channel frequency in kHz, found on air against an
 * nRF52840: the transmitter runs on the channel, the receiver has a 2 MHz intermediate frequency
 */
#define CH579_TX_LO_OFFSET_KHZ 0U
#define CH579_RX_LO_OFFSET_KHZ 2000U

/* Values the BLE link layer needs even for a raw frame: a logical channel index, an access
 * address and a CRC seed. The 802.15.4 PHY ignores them.
 */
#define CH579_BB_ACCESS_ADDR 0x8e89bed6U
#define CH579_BB_CRC_INIT    0x555555U

/* Bit 7 of BB+0x38 is set while the receiver sees a signal on the channel (found by sampling the
 * baseband registers with and without traffic). A CCA window is 8 symbols.
 */
#define CH579_BB_CARRIER_REG 0x38U
#define CH579_BB_CARRIER     BIT(7)
#define CH579_CCA_WINDOW_US  128U
#define CH579_CCA_STEP_US    2U
/* The bit also flickers for single samples on noise, a few samples in a window mean a signal */
#define CH579_CCA_MIN_HITS   8U

/* Waits of the switch between receiving and transmitting. An acknowledgment has to be on the air
 * within a few hundred microseconds of the end of the frame it answers.
 */
#define CH579_RX_ABORT_US    20U
#define CH579_MODE_SETTLE_US 20U

/* An acknowledgment is a frame control field, a sequence number and the FCS */
#define CH579_ACK_PSDU_LEN 5U
/* The acknowledgment of a transmitted frame is on the air in 864 us after it and lasts 352 us */
#define CH579_ACK_WAIT_MS 3
#define CH579_RXQ_DEPTH   3U

#define CH579_TX_POWER_BYTE 0x32U

#define CH579_BUF_SIZE 0x200U

/* LLE+0x08 event flag set when a frame has been received */
#define CH579_LLE_EVT_RX_DONE BIT(10)

struct ch579_rxe {
	uint8_t len;
	uint8_t psdu[CH579_MAX_PSDU];
};

struct ch579_data {
	struct net_if *iface;
	struct ch579_rf rf;
	uint8_t mac[8];
	/* The DMA engine receives into buf[1] and transmits from it as well */
	uint8_t buf[2][CH579_BUF_SIZE] __aligned(4);
	struct k_work rx_work;
	struct k_sem tx_done;
	struct k_sem ack_sem;
	struct k_mutex lock;
	/* Frames received in the interrupt, taken to the network stack by rx_work */
	struct ch579_rxe rxq[CH579_RXQ_DEPTH];
	volatile uint8_t rxq_head;
	volatile uint8_t rxq_tail;
	uint16_t channel;
	uint16_t pan_id;
	uint16_t short_addr;
	uint8_t ext_addr[8];
	uint8_t ack_seq;
	bool ack_fp;
	volatile bool ack_wait;
	volatile bool ack_active;
	bool promiscuous;
	bool started;
	volatile bool tx_busy;
};

/* The organizationally unique identifier of WCH */
static const uint8_t ch579_oui[3] = {0x0c, 0x3d, 0x5e};

static struct ch579_data ch579_data_0;

static uint32_t reg_read(uintptr_t addr)
{
	return sys_read32(addr);
}

static void reg_write(uintptr_t addr, uint32_t val)
{
	sys_write32(val, addr);
}

static void reg_rmw(uintptr_t addr, uint32_t mask, uint32_t val)
{
	sys_write32((sys_read32(addr) & ~mask) | (val & mask), addr);
}

/* CRC-16/KERMIT, the FCS of 802.15.4, four bits at a time: it runs in the interrupt */
static uint16_t ch579_fcs(const uint8_t *p, size_t len)
{
	static const uint16_t tab[16] = {0x0000, 0x1081, 0x2102, 0x3183, 0x4204, 0x5285,
					 0x6306, 0x7387, 0x8408, 0x9489, 0xa50a, 0xb58b,
					 0xc60c, 0xd68d, 0xe70e, 0xf78f};
	uint16_t crc = 0U;

	while (len-- > 0U) {
		crc ^= *p++;
		crc = (crc >> 4) ^ tab[crc & 0xfU];
		crc = (crc >> 4) ^ tab[crc & 0xfU];
	}

	return crc;
}

static uint32_t ch579_freq_khz(uint16_t channel)
{
	return (2405U + 5U * (channel - CH579_CHANNEL_MIN)) * 1000U;
}

/*
 * The index of the BLE channel closest to the frequency, as the vendor library sets it in the
 * baseband when it is given a frequency (its "channel" argument is lo_khz plus 1 MHz).
 */
static uint32_t ch579_bb_idx(uint32_t lo_khz)
{
	const uint32_t f = lo_khz + 1000U;

	if (f < 2404000U) {
		return 37U;
	}
	if (f < 2426000U) {
		return (f - 2402000U) / 2000U - 1U;
	}
	if (f == 2426000U) {
		return 38U;
	}
	if (f >= 2480000U) {
		return 39U;
	}
	return (f - 2402000U) / 2000U - 2U;
}

static void ch579_rx_stop(void)
{
	if ((reg_read(CH579_LLE) & 3U) != 0U) {
		reg_rmw(CH579_LLE + 0x50U, 7U, 0U);
		reg_rmw(CH579_LLE, 8U, 8U);
		k_busy_wait(CH579_RX_ABORT_US);
	}
}

static void ch579_rx_start(struct ch579_data *data)
{
	const uint32_t lo = ch579_freq_khz(data->channel) + CH579_RX_LO_OFFSET_KHZ;

	ch579_rf_set_synth(&data->rf, lo);
	ch579_rx_stop();

	reg_write(CH579_LLE + 0x50U, CH579_LLE_MODE_IDLE);
	k_busy_wait(CH579_MODE_SETTLE_US);
	reg_write(CH579_LLE + 0x50U, CH579_LLE_MODE_15_4_RX);
	reg_rmw(CH579_RFEND + 0x2cU, 0x700000U, 0x200000U);
	reg_rmw(CH579_RFEND + 0x2cU, 0x07000000U, 0x05000000U);
	/* As in the vendor ble_ll_hw_api_rx(): a transmission clears these two */
	reg_rmw(CH579_BB + 0x2cU, 3U, 2U);
	reg_rmw(CH579_BB, 0x10000000U, 0x10000000U);
	reg_rmw(CH579_BB, 0x7fU, ch579_bb_idx(lo));
	reg_write(CH579_BB + 0x08U, CH579_BB_ACCESS_ADDR);
	reg_write(CH579_BB + 0x10U, CH579_BB_ACCESS_ADDR);
	reg_write(CH579_BB + 0x04U, CH579_BB_CRC_INIT);
	reg_write(CH579_BB + 0x0cU, CH579_BB_CRC_INIT);
	reg_rmw(CH579_LLE + 0x04U, 1U, 1U);

	/* Wait for the synthesizer (bit 24 of RFEND+0x90) before the receiver is switched on */
	for (uint32_t waited = 0U; waited < 10000U; waited++) {
		if ((reg_read(CH579_RFEND + 0x90U) & BIT(24)) != 0U) {
			reg_rmw(CH579_RFEND + 0x2cU, 0x700000U, 0x700000U);
			reg_rmw(CH579_RFEND + 0x2cU, 0x07000000U, 0U);
			break;
		}
		k_busy_wait(2);
	}

	/* The receiver does not run again after a transmission unless the length byte of the TX
	 * copy of the frame is cleared. The DMA engine takes that copy from buf[0].
	 */
	data->buf[0][1] = 0U;
	data->buf[1][1] = 0U;
	reg_write(CH579_LLE, 1U);
}

/* Starts the transmission of the frame prepared in buf[1] and returns */
static void ch579_tx_start(struct ch579_data *data, uint8_t psdu_len)
{
	uint32_t pwr_idx = ((uint32_t)psdu_len + 5U) & ~3U;
	uint32_t waited = 0U;

	ch579_rx_stop();

	const uint32_t lo = ch579_freq_khz(data->channel) + CH579_TX_LO_OFFSET_KHZ;

	ch579_rf_set_synth(&data->rf, lo);

	reg_write(CH579_LLE + 0x50U, CH579_LLE_MODE_IDLE);
	k_busy_wait(CH579_MODE_SETTLE_US);
	reg_write(CH579_LLE + 0x50U, CH579_LLE_MODE_15_4_TX);
	reg_rmw(CH579_RFEND + 0x2cU, 0x700000U, 0x200000U);
	reg_rmw(CH579_RFEND + 0x2cU, 0x07000000U, 0x05000000U);
	reg_rmw(CH579_BB, 0x7fU, ch579_bb_idx(lo));
	reg_write(CH579_BB + 0x08U, CH579_BB_ACCESS_ADDR);
	reg_write(CH579_BB + 0x10U, CH579_BB_ACCESS_ADDR);
	reg_write(CH579_BB + 0x04U, CH579_BB_CRC_INIT);
	reg_write(CH579_BB + 0x0cU, CH579_BB_CRC_INIT);
	reg_rmw(CH579_BB + 0x2cU, 3U, 0U);
	reg_rmw(CH579_BB, 0x10000000U, 0U);
	reg_rmw(CH579_DMA + 0x08U, 0x1fffU, psdu_len);
	reg_rmw(CH579_LLE + 0x04U, 1U, 0U);

	/* The DMA engine reads the frame, header byte, PHR and PSDU, from both buffers */
	memcpy(data->buf[0], data->buf[1], pwr_idx);
	data->buf[0][pwr_idx] = CH579_TX_POWER_BYTE;
	data->buf[1][pwr_idx] = CH579_TX_POWER_BYTE;

	/* Wait for the synthesizer to settle (bit 24 of RFEND+0x90) */
	while ((reg_read(CH579_RFEND + 0x90U) & BIT(24)) == 0U && waited < 10000U) {
		k_busy_wait(2);
		waited++;
	}
	if ((reg_read(CH579_RFEND + 0x90U) & BIT(24)) != 0U) {
		reg_rmw(CH579_RFEND + 0x2cU, 0x700000U, 0x700000U);
		reg_rmw(CH579_RFEND + 0x2cU, 0x07000000U, 0U);
	}

	reg_write(CH579_LLE, 2U);
}

static void ch579_rx_work_handler(struct k_work *work)
{
	struct ch579_data *data = CONTAINER_OF(work, struct ch579_data, rx_work);

	while (data->rxq_tail != data->rxq_head) {
		const struct ch579_rxe *e = &data->rxq[data->rxq_tail];
		size_t pkt_len = IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)
					 ? e->len
					 : e->len - CH579_FCS_LEN;
		struct net_pkt *pkt;

		pkt = net_pkt_rx_alloc_with_buffer(data->iface, pkt_len, AF_UNSPEC, 0, K_NO_WAIT);
		if (pkt == NULL) {
			LOG_ERR("No RX packet buffer");
		} else if (net_pkt_write(pkt, e->psdu, pkt_len) != 0) {
			net_pkt_unref(pkt);
		} else {
			net_pkt_set_ieee802154_rssi_dbm(pkt, IEEE802154_MAC_RSSI_DBM_UNDEFINED);
			net_pkt_set_ieee802154_lqi(pkt, 0U);

			if (net_recv_data(data->iface, pkt) < 0) {
				LOG_ERR("net_recv_data failed");
				net_pkt_unref(pkt);
			}
		}

		data->rxq_tail = (data->rxq_tail + 1U) % CH579_RXQ_DEPTH;
	}
}

/*
 * Whether a received frame is for this device, as a radio with an address filter decides it.
 * *unicast is set when it is addressed to this device alone and so has to be acknowledged.
 */
static bool ch579_frame_for_us(const struct ch579_data *data, const uint8_t *f, uint8_t len,
			       bool *unicast)
{
	const uint8_t dst_mode = (f[1] >> 2) & 3U;
	uint16_t pan;

	*unicast = false;

	if (dst_mode == 0U) {
		return true;
	}
	if (dst_mode == 1U || len < 5U + (dst_mode == 2U ? 2U : 8U)) {
		return false;
	}

	pan = sys_get_le16(&f[3]);
	if (pan != 0xffffU && data->pan_id != 0xffffU && pan != data->pan_id) {
		return false;
	}

	if (dst_mode == 2U) {
		const uint16_t addr = sys_get_le16(&f[5]);

		if (addr == 0xffffU) {
			return true;
		}
		*unicast = addr == data->short_addr;
	} else {
		*unicast = memcmp(&f[5], data->ext_addr, sizeof(data->ext_addr)) == 0;
	}

	return *unicast;
}

static void ch579_tx_start(struct ch579_data *data, uint8_t psdu_len);

/* Answers a frame with an acknowledgment from the interrupt, no time is left for a thread */
static void ch579_send_ack(struct ch579_data *data, uint8_t seq)
{
	uint8_t *buf = data->buf[1];

	buf[0] = 2U;
	buf[1] = CH579_ACK_PSDU_LEN;
	buf[2] = IEEE802154_FRAME_TYPE_ACK;
	buf[3] = 0U;
	buf[4] = seq;
	sys_put_le16(ch579_fcs(&buf[2], 3U), &buf[5]);

	data->ack_active = true;
	ch579_tx_start(data, CH579_ACK_PSDU_LEN);
}

static void ch579_rx_isr(struct ch579_data *data)
{
	uint8_t *rx = data->buf[1];
	const uint8_t phr = rx[1];
	const uint8_t *psdu = &rx[2];
	uint8_t len;
	bool unicast;

	/* The buffer holds one junk byte, the PHR, then the PSDU with its FCS */
	if (!data->started || data->tx_busy || data->ack_active || phr < CH579_ACK_PSDU_LEN ||
	    phr > CH579_MAX_PSDU) {
		return;
	}

	len = phr - CH579_FCS_LEN;
	/* The receiver also reports noise as frames, only the FCS tells them apart */
	if (ch579_fcs(psdu, len) != sys_get_le16(&psdu[len])) {
		return;
	}

	if ((psdu[0] & 7U) == IEEE802154_FRAME_TYPE_ACK) {
		rx[1] = 0U;
		if (data->ack_wait && phr == CH579_ACK_PSDU_LEN && psdu[2] == data->ack_seq) {
			data->ack_fp = (psdu[0] & BIT(4)) != 0U;
			data->ack_wait = false;
			k_sem_give(&data->ack_sem);
		}
		return;
	}

	if (!ch579_frame_for_us(data, psdu, len, &unicast) && !data->promiscuous) {
		rx[1] = 0U;
		return;
	}

	{
		const uint8_t next = (data->rxq_head + 1U) % CH579_RXQ_DEPTH;
		const uint8_t seq = psdu[2];
		bool ack = false;

		/* A frame that finds no room is dropped and not acknowledged, so it is repeated */
		if (next != data->rxq_tail) {
			data->rxq[data->rxq_head].len = phr;
			memcpy(data->rxq[data->rxq_head].psdu, psdu, phr);
			data->rxq_head = next;
			ack = unicast && (psdu[0] & BIT(5)) != 0U;
		}
		rx[1] = 0U;

		if (ack) {
			ch579_send_ack(data, seq);
		}
	}

	k_work_submit(&data->rx_work);
}

static void ch579_isr(const void *arg)
{
	struct ch579_data *data = (struct ch579_data *)arg;
	uint32_t status = reg_read(CH579_LLE + 8U);

	reg_write(CH579_LLE + 8U, 0U);

	/* What the vendor BLE_IRQHandler() does for these events */
	if ((status & BIT(9)) != 0U) {
		reg_rmw(CH579_BB + 0x2cU, 3U, 2U);
		reg_rmw(CH579_BB, BIT(19), BIT(19));
	}
	if ((status & BIT(1)) != 0U) {
		reg_write(CH579_LLE + 0x50U, CH579_LLE_MODE_IDLE);
		data->tx_busy = false;
		/* The acknowledgment of the frame comes soon: listen at once, not from a thread */
		if (data->started) {
			ch579_rx_start(data);
		}
		if (data->ack_active) {
			data->ack_active = false;
		} else {
			k_sem_give(&data->tx_done);
		}
	}

	if ((status & CH579_LLE_EVT_RX_DONE) != 0U) {
		ch579_rx_isr(data);
	}
}

static enum ieee802154_hw_caps ch579_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* The driver appends and checks the FCS, filters the addresses and acknowledges */
	return IEEE802154_HW_FCS | IEEE802154_HW_FILTER | IEEE802154_HW_TX_RX_ACK;
}

static int ch579_cca(const struct device *dev)
{
	struct ch579_data *data = dev->data;
	uint32_t hits = 0U;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->started) {
		k_mutex_unlock(&data->lock);
		return -ENETDOWN;
	}

	/* The receiver runs while the radio is started, the channel is busy if it sees a signal */
	for (uint32_t t = 0U; t < CH579_CCA_WINDOW_US; t += CH579_CCA_STEP_US) {
		if ((reg_read(CH579_BB + CH579_BB_CARRIER_REG) & CH579_BB_CARRIER) != 0U) {
			hits++;
		}
		k_busy_wait(CH579_CCA_STEP_US);
	}
	if (hits >= CH579_CCA_MIN_HITS) {
		ret = -EBUSY;
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int ch579_set_channel(const struct device *dev, uint16_t channel)
{
	struct ch579_data *data = dev->data;

	if (channel < CH579_CHANNEL_MIN || channel > CH579_CHANNEL_MAX) {
		return channel > CH579_CHANNEL_MAX ? -EINVAL : -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->channel = channel;
	if (data->started) {
		const unsigned int key = irq_lock();

		ch579_rx_start(data);
		irq_unlock(key);
	}
	k_mutex_unlock(&data->lock);

	return 0;
}

static int ch579_filter(const struct device *dev, bool set, enum ieee802154_filter_type type,
			const struct ieee802154_filter *filter)
{
	struct ch579_data *data = dev->data;

	switch (type) {
	case IEEE802154_FILTER_TYPE_PAN_ID:
		data->pan_id = set ? filter->pan_id : 0xffffU;
		break;
	case IEEE802154_FILTER_TYPE_SHORT_ADDR:
		data->short_addr = set ? filter->short_addr : 0xffffU;
		break;
	case IEEE802154_FILTER_TYPE_IEEE_ADDR:
		if (set) {
			memcpy(data->ext_addr, filter->ieee_addr, sizeof(data->ext_addr));
		} else {
			memset(data->ext_addr, 0, sizeof(data->ext_addr));
		}
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int ch579_set_txpower(const struct device *dev, int16_t dbm)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(dbm);

	return -ENOTSUP;
}

static int ch579_start(const struct device *dev)
{
	struct ch579_data *data = dev->data;
	unsigned int key;

	k_mutex_lock(&data->lock, K_FOREVER);
	key = irq_lock();
	data->started = true;
	ch579_rx_start(data);
	irq_unlock(key);
	k_mutex_unlock(&data->lock);

	return 0;
}

static int ch579_stop(const struct device *dev)
{
	struct ch579_data *data = dev->data;
	unsigned int key;

	k_mutex_lock(&data->lock, K_FOREVER);
	key = irq_lock();
	data->started = false;
	ch579_rx_stop();
	irq_unlock(key);
	k_mutex_unlock(&data->lock);

	return 0;
}

static int ch579_tx(const struct device *dev, enum ieee802154_tx_mode mode, struct net_pkt *pkt,
		    struct net_buf *frag)
{
	struct ch579_data *data = dev->data;
	uint8_t *buf = data->buf[1];
	uint8_t len = frag->len;
	uint16_t fcs;
	bool ack_required;
	unsigned int key;
	int ret = 0;

	ARG_UNUSED(pkt);

	if (mode != IEEE802154_TX_MODE_DIRECT) {
		return -ENOTSUP;
	}

	if (len > CH579_MAX_PSDU - CH579_FCS_LEN) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	/* An acknowledgment that is being sent from the interrupt uses the radio for a moment */
	for (uint32_t i = 0U; data->ack_active && i < 100U; i++) {
		k_busy_wait(20);
	}

	key = irq_lock();
	/* From here the interrupt leaves the receive buffer alone, the frame is built in it */
	data->tx_busy = true;
	data->ack_active = false;

	ack_required = len >= 3U && (frag->data[0] & BIT(5)) != 0U &&
		       (frag->data[0] & 7U) != IEEE802154_FRAME_TYPE_ACK;
	if (ack_required) {
		data->ack_seq = frag->data[2];
		k_sem_reset(&data->ack_sem);
		data->ack_wait = true;
	}

	/* The DMA buffer starts with a header byte, then the PHR and the PSDU */
	buf[0] = 2U;
	buf[1] = len + CH579_FCS_LEN;
	memcpy(&buf[2], frag->data, len);
	fcs = ch579_fcs(frag->data, len);
	sys_put_le16(fcs, &buf[2 + len]);

	k_sem_reset(&data->tx_done);
	ch579_tx_start(data, len + CH579_FCS_LEN);
	irq_unlock(key);

	if (k_sem_take(&data->tx_done, K_MSEC(20)) != 0) {
		LOG_WRN("TX done timeout");
		key = irq_lock();
		data->tx_busy = false;
		if (data->started) {
			ch579_rx_start(data);
		}
		irq_unlock(key);
	}

	if (ack_required) {
		if (k_sem_take(&data->ack_sem, K_MSEC(CH579_ACK_WAIT_MS)) == 0) {
			/* Let the network layer see the frame pending bit of the acknowledgment */
			struct net_pkt *ack = net_pkt_rx_alloc_with_buffer(
				data->iface, 3U, AF_UNSPEC, 0, K_NO_WAIT);

			if (ack != NULL) {
				const uint8_t frame[3] = {
					IEEE802154_FRAME_TYPE_ACK | (data->ack_fp ? BIT(4) : 0U),
					0U, data->ack_seq};

				if (net_pkt_write(ack, frame, sizeof(frame)) == 0) {
					(void)ieee802154_handle_ack(data->iface, ack);
				}
				net_pkt_unref(ack);
			}
		} else {
			ret = -ENOMSG;
		}
		data->ack_wait = false;
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int ch579_ed_scan(const struct device *dev, uint16_t duration, energy_scan_done_cb_t done_cb)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(duration);
	ARG_UNUSED(done_cb);

	return -ENOTSUP;
}

static int ch579_configure(const struct device *dev, enum ieee802154_config_type type,
			   const struct ieee802154_config *config)
{
	struct ch579_data *data = dev->data;

	switch (type) {
	case IEEE802154_CONFIG_PROMISCUOUS:
		data->promiscuous = config->promiscuous;
		return 0;
	case IEEE802154_CONFIG_PAN_COORDINATOR:
	case IEEE802154_CONFIG_AUTO_ACK_FPB:
	case IEEE802154_CONFIG_ACK_FPB:
		/* Nothing is held for a child: an acknowledgment never has the frame pending bit */
		return 0;
	default:
		return -ENOTSUP;
	}
}

IEEE802154_DEFINE_PHY_SUPPORTED_CHANNELS(ch579_phy_channels, CH579_CHANNEL_MIN, CH579_CHANNEL_MAX);

static int ch579_attr_get(const struct device *dev, enum ieee802154_attr attr,
			  struct ieee802154_attr_value *value)
{
	ARG_UNUSED(dev);

	return ieee802154_attr_get_channel_page_and_range(
		attr, IEEE802154_ATTR_PHY_CHANNEL_PAGE_ZERO_OQPSK_2450_BPSK_868_915,
		&ch579_phy_channels.phy_supported_channels, value);
}

static void ch579_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct ch579_data *data = dev->data;

	data->iface = iface;

	if (net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_IEEE802154) != 0) {
		LOG_WRN("Failed to set the link address");
	}

	ieee802154_init(iface);
}

static const struct ieee802154_radio_api ch579_radio_api = {
	.iface_api.init = ch579_iface_init,
	.get_capabilities = ch579_get_capabilities,
	.cca = ch579_cca,
	.set_channel = ch579_set_channel,
	.filter = ch579_filter,
	.set_txpower = ch579_set_txpower,
	.start = ch579_start,
	.stop = ch579_stop,
	.tx = ch579_tx,
	.ed_scan = ch579_ed_scan,
	.configure = ch579_configure,
	.attr_get = ch579_attr_get,
};

/* Link layer timing parameters, derived from the system clock (the units are microseconds) */
static void ch579_timing_init(struct ch579_data *data)
{
	const uint32_t clk = reg_read(CH579_CLK_SYS_CFG) & 0xffU;
	const uint32_t mode = clk >> 6;
	uint32_t div = clk & 0x1fU;

	if (div == 0U) {
		div = 1U;
	}

	if (mode == 2U) {
		data->rf.tmos_a = 200U;
		data->rf.tmos_b = 16U;
		data->rf.tmos_c = 232U;
	} else if (mode == 1U) {
		data->rf.tmos_a = 2880U / div;
		data->rf.tmos_b = 120U / div;
		data->rf.tmos_c = 3480U / div;
	} else {
		data->rf.tmos_a = 192U / div;
		data->rf.tmos_b = 8U / div;
		data->rf.tmos_c = 232U / div;
	}
}

static int ch579_init(const struct device *dev)
{
	struct ch579_data *data = dev->data;
	uint8_t devid[8] = {0};

	k_mutex_init(&data->lock);
	k_work_init(&data->rx_work, ch579_rx_work_handler);
	k_sem_init(&data->tx_done, 0, 1);
	k_sem_init(&data->ack_sem, 0, 1);
	data->pan_id = 0xffffU;
	data->short_addr = 0xffffU;

	/*
	 * The EUI-64 is the OUI of WCH followed by the unique ID of the chip: bytes 3 to 5 of the
	 * ID folded with bytes 0 to 2, then bytes 6 and 7 as they are.
	 */
	(void)hwinfo_get_device_id(devid, sizeof(devid));
	memcpy(data->mac, ch579_oui, sizeof(ch579_oui));
	for (size_t i = 0U; i < 3U; i++) {
		data->mac[3U + i] = devid[3U + i] ^ devid[i];
	}
	data->mac[6] = devid[6];
	data->mac[7] = devid[7];

	data->channel = CH579_CHANNEL_MIN;

	data->rf.dma = CH579_DMA;
	data->rf.bb = CH579_BB;
	data->rf.lle = CH579_LLE;
	data->rf.rfend = CH579_RFEND;
	data->rf.dma_tx_buf = (uint32_t)(uintptr_t)data->buf[0];
	data->rf.dma_rx_buf = (uint32_t)(uintptr_t)data->buf[1];
	ch579_timing_init(data);
	ch579_rf_init(&data->rf);
	if (data->rf.timeouts != 0U) {
		LOG_WRN("Radio calibration timeouts: 0x%x", data->rf.timeouts);
	}

	/* Link layer slot registers, as left by the vendor library for a running broadcaster */
	reg_write(CH579_LLE + 0x04U, 0x1eU | (reg_read(CH579_LLE + 0x04U) & 1U));
	reg_write(CH579_LLE + 0x0cU, 0x31fU);
	for (uint32_t off = 0x14U; off <= 0x44U; off += 0x10U) {
		reg_write(CH579_LLE + off, 0xc8U);
		reg_write(CH579_LLE + off + 8U, 0x10U);
	}

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), ch579_isr, &ch579_data_0, 0);
	irq_enable(DT_INST_IRQN(0));

	return 0;
}

#if defined(CONFIG_NET_L2_IEEE802154)
#define CH579_L2          IEEE802154_L2
#define CH579_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(IEEE802154_L2)
#define CH579_MTU         IEEE802154_MTU
#elif defined(CONFIG_NET_L2_OPENTHREAD)
#define CH579_L2          OPENTHREAD_L2
#define CH579_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(OPENTHREAD_L2)
#define CH579_MTU         1280
#elif defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
#define CH579_L2          CUSTOM_IEEE802154_L2
#define CH579_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(CUSTOM_IEEE802154_L2)
#define CH579_MTU         CONFIG_NET_L2_CUSTOM_IEEE802154_MTU
#endif

#if defined(CONFIG_NET_L2_PHY_IEEE802154)
NET_DEVICE_DT_INST_DEFINE(0, ch579_init, NULL, &ch579_data_0, NULL,
			  CONFIG_IEEE802154_WCH_CH579_INIT_PRIO, &ch579_radio_api, CH579_L2,
			  CH579_L2_CTX_TYPE, CH579_MTU);
#else
DEVICE_DT_INST_DEFINE(0, ch579_init, NULL, &ch579_data_0, NULL, POST_KERNEL,
		      CONFIG_IEEE802154_WCH_CH579_INIT_PRIO, &ch579_radio_api);
#endif
