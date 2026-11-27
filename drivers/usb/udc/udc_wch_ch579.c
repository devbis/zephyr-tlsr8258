/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT wch_ch579_udc

#include "udc_common.h"

#include <string.h>

#include <zephyr/drivers/usb/udc.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(udc_wch_ch579, CONFIG_UDC_DRIVER_LOG_LEVEL);

#define CH579_USB_CTRL            0x00U
#define CH579_UDEV_CTRL           0x01U
#define CH579_USB_INT_EN           0x02U
#define CH579_USB_DEV_AD           0x03U
#define CH579_USB_MIS_ST           0x05U
#define CH579_USB_INT_FG           0x06U
#define CH579_USB_INT_ST           0x07U
#define CH579_USB_RX_LEN           0x08U
#define CH579_UEP4_1_MOD           0x0cU
#define CH579_UEP2_3_MOD           0x0dU
#define CH579_UEP0_DMA             0x10U
#define CH579_UEP1_DMA             0x14U
#define CH579_UEP2_DMA             0x18U
#define CH579_UEP3_DMA             0x1cU
#define CH579_UEP0_CTRL             0x20U

#define CH579_USB_DEV_PULLUP       BIT(5)
#define CH579_USB_INT_BUSY         BIT(3)
#define CH579_USB_DMA_EN            BIT(0)
#define CH579_UDEV_PD_DIS          BIT(7)
#define CH579_UDEV_PORT_EN         BIT(0)

#define CH579_USB_INT_BUS_RESET    BIT(0)
#define CH579_USB_INT_TRANSFER     BIT(1)
#define CH579_USB_INT_SUSPEND      BIT(2)
#define CH579_USB_INT_FIFO_OV      BIT(4)

#define CH579_USB_ST_SUSPEND       BIT(2)
#define CH579_USB_ST_TOG_OK         BIT(6)
#define CH579_USB_TOKEN_MASK       0x30U
#define CH579_USB_EP_MASK          0x0fU
#define CH579_USB_TOKEN_OUT        0x00U
#define CH579_USB_TOKEN_IN         0x20U
#define CH579_USB_TOKEN_SETUP      0x30U

#define CH579_UEP_R_TOG            BIT(7)
#define CH579_UEP_T_TOG            BIT(6)
#define CH579_UEP_R_RES_MASK       0x0cU
#define CH579_UEP_T_RES_MASK       0x03U
#define CH579_UEP_R_ACK            0x00U
#define CH579_UEP_R_NAK            0x08U
#define CH579_UEP_R_STALL          0x0cU
#define CH579_UEP_T_ACK            0x00U
#define CH579_UEP_T_NAK            0x02U
#define CH579_UEP_T_STALL          0x03U

#define CH579_EP_COUNT             5U
#define CH579_EP_MPS               64U
#define CH579_EP_CTRL_OFFSET(ep)   (CH579_UEP0_CTRL + ((ep) * 4U))
#define CH579_EP_DMA_OFFSET(ep)    (CH579_UEP0_DMA + ((ep) * 4U))

struct ch579_setup_msg {
	uint8_t data[8];
};

struct ch579_ep_state {
	size_t tx_offset;
	bool tx_zlp;
};

struct ch579_udc_config {
	uintptr_t base;
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	k_thread_stack_t *thread_stack;
	size_t thread_stack_size;
	struct k_msgq *setup_msgq;
	void (*irq_config)(const struct device *dev);
};

struct ch579_udc_data {
	struct k_thread setup_thread;
	struct ch579_ep_state ep_in[CH579_EP_COUNT];
	uint8_t *ep0_dma;
	uint8_t *ep1_dma;
	uint8_t *ep2_dma;
	uint8_t *ep3_dma;
	uint8_t pending_address;
	bool set_address_request;
	bool set_address_pending;
	bool set_address_status_done;
};

static uint8_t ep0_dma[192] __aligned(4);
static uint8_t ep1_dma[128] __aligned(4);
static uint8_t ep2_dma[128] __aligned(4);
static uint8_t ep3_dma[128] __aligned(4);

static uintptr_t ch579_reg(const struct device *dev, uint32_t offset)
{
	const struct ch579_udc_config *config = dev->config;

	return config->base + offset;
}

static uintptr_t ch579_ep_ctrl_reg(const struct device *dev, uint8_t ep)
{
	return ch579_reg(dev, CH579_EP_CTRL_OFFSET(ep) + 2U);
}

static uint8_t *ch579_ep_rx_buffer(const struct device *dev, uint8_t ep)
{
	struct ch579_udc_data *data = udc_get_private(dev);

	switch (ep) {
	case 0:
		return data->ep0_dma;
	case 1:
		return data->ep1_dma;
	case 2:
		return data->ep2_dma;
	case 3:
		return data->ep3_dma;
	default:
		return data->ep0_dma + CH579_EP_MPS;
	}
}

static uint8_t *ch579_ep_tx_buffer(const struct device *dev, uint8_t ep)
{
	struct ch579_udc_data *data = udc_get_private(dev);

	switch (ep) {
	case 0:
		return data->ep0_dma;
	case 1:
		return data->ep1_dma + CH579_EP_MPS;
	case 2:
		return data->ep2_dma + CH579_EP_MPS;
	case 3:
		return data->ep3_dma + CH579_EP_MPS;
	default:
		return data->ep0_dma + (2U * CH579_EP_MPS);
	}
}

static void ch579_set_response(const struct device *dev, uint8_t ep, bool in, uint8_t response)
{
	uintptr_t addr = ch579_ep_ctrl_reg(dev, ep);
	uint8_t mask = in ? CH579_UEP_T_RES_MASK : CH579_UEP_R_RES_MASK;
	unsigned int key = irq_lock();
	uint8_t value = sys_read8(addr);

	value = (value & ~mask) | response;
	sys_write8(value, addr);
	irq_unlock(key);
}

static void ch579_start_in(const struct device *dev, struct udc_ep_config *cfg)
{
	struct ch579_udc_data *data = udc_get_private(dev);
	struct ch579_ep_state *state = &data->ep_in[USB_EP_GET_IDX(cfg->addr)];
	struct net_buf *buf = udc_buf_peek(cfg);
	size_t remaining;
	uint8_t len;

	if (buf == NULL || cfg->stat.halted) {
		udc_ep_set_busy(cfg, false);
		if (!cfg->stat.halted) {
			ch579_set_response(dev, USB_EP_GET_IDX(cfg->addr), true, CH579_UEP_T_NAK);
		}
		return;
	}

	remaining = buf->len - state->tx_offset;
	if (remaining == 0U && state->tx_offset != 0U && !udc_ep_buf_has_zlp(buf)) {
		struct net_buf *done = udc_buf_get(cfg);

		state->tx_offset = 0U;
		udc_ep_set_busy(cfg, false);
		(void)udc_submit_ep_event(dev, done, 0);
		ch579_start_in(dev, cfg);
		return;
	}

	len = MIN(remaining, cfg->mps);
	if (len > 0U) {
		memcpy(ch579_ep_tx_buffer(dev, USB_EP_GET_IDX(cfg->addr)),
		       buf->data + state->tx_offset, len);
		state->tx_offset += len;
	} else {
		state->tx_zlp = true;
	}

	sys_write8(len, ch579_reg(dev, CH579_EP_CTRL_OFFSET(USB_EP_GET_IDX(cfg->addr))));
	ch579_set_response(dev, USB_EP_GET_IDX(cfg->addr), true, CH579_UEP_T_ACK);
	udc_ep_set_busy(cfg, true);
}

static void ch579_arm_out(const struct device *dev, struct udc_ep_config *cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);

	if (cfg->stat.halted || udc_buf_peek(cfg) == NULL) {
		udc_ep_set_busy(cfg, false);
		/* SETUP is accepted through the EP0 R response: keep it ACK. */
		if (ep != 0U && !cfg->stat.halted) {
			ch579_set_response(dev, ep, false, CH579_UEP_R_NAK);
		}
		return;
	}

	udc_ep_set_busy(cfg, true);
	ch579_set_response(dev, ep, false, CH579_UEP_R_ACK);
}

static int ch579_ep_enqueue(const struct device *dev, struct udc_ep_config *const cfg,
			   struct net_buf *const buf)
{
	struct udc_buf_info *info = udc_get_buf_info(buf);
	struct ch579_udc_data *data = udc_get_private(dev);
	unsigned int key;

	udc_buf_put(cfg, buf);
	if (cfg->stat.halted) {
		return 0;
	}

	/* The ISR looks at the same state: decide and arm without it in between */
	key = irq_lock();
	if (cfg->addr == USB_CONTROL_EP_IN && data->set_address_status_done) {
		/* The status IN stage already went out from the ISR. */
		data->set_address_status_done = false;
		(void)udc_buf_get(cfg);
		irq_unlock(key);
		return udc_submit_ep_event(dev, buf, 0);
	}

	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		if (udc_buf_peek(cfg) == buf && !udc_ep_is_busy(cfg)) {
			ch579_start_in(dev, cfg);
		}
	} else if (!info->setup && !udc_ep_is_busy(cfg)) {
		ch579_arm_out(dev, cfg);
	}
	irq_unlock(key);

	return 0;
}

static int ch579_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);

	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		ch579_set_response(dev, ep, true, CH579_UEP_T_NAK);
		((struct ch579_udc_data *)udc_get_private(dev))->ep_in[ep].tx_offset = 0U;
	} else if (ep != 0U) {
		ch579_set_response(dev, ep, false, CH579_UEP_R_NAK);
	}

	udc_ep_set_busy(cfg, false);
	udc_ep_cancel_queued(dev, cfg);

	return 0;
}

static int ch579_ep_enable(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);

	if (ep == 0U) {
		return 0;
	}

	/* Data toggles restart at DATA0 when the endpoint is configured. */
	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		sys_write8(sys_read8(ch579_ep_ctrl_reg(dev, ep)) & ~CH579_UEP_T_TOG,
			   ch579_ep_ctrl_reg(dev, ep));
		ch579_set_response(dev, ep, true, CH579_UEP_T_NAK);
	} else {
		sys_write8(sys_read8(ch579_ep_ctrl_reg(dev, ep)) & ~CH579_UEP_R_TOG,
			   ch579_ep_ctrl_reg(dev, ep));
		ch579_set_response(dev, ep, false, CH579_UEP_R_NAK);
	}

	return 0;
}

static int ch579_ep_disable(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);

	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		ch579_set_response(dev, ep, true, CH579_UEP_T_NAK);
	} else {
		ch579_set_response(dev, ep, false, CH579_UEP_R_NAK);
	}

	udc_ep_set_busy(cfg, false);
	udc_ep_cancel_queued(dev, cfg);

	return 0;
}

static int ch579_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);

	ch579_set_response(dev, ep, USB_EP_DIR_IS_IN(cfg->addr),
			   USB_EP_DIR_IS_IN(cfg->addr) ? CH579_UEP_T_STALL : CH579_UEP_R_STALL);
	if (ep == 0U) {
		ch579_set_response(dev, ep, !USB_EP_DIR_IS_IN(cfg->addr),
				   USB_EP_DIR_IS_IN(cfg->addr) ? CH579_UEP_R_STALL :
								       CH579_UEP_T_STALL);
	} else {
		cfg->stat.halted = true;
	}

	return 0;
}

static int ch579_ep_clear_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep = USB_EP_GET_IDX(cfg->addr);
	uintptr_t addr = ch579_ep_ctrl_reg(dev, ep);
	unsigned int key;

	if (ep == 0U) {
		return 0;
	}

	key = irq_lock();
	sys_write8(sys_read8(addr) & ~(USB_EP_DIR_IS_IN(cfg->addr) ? CH579_UEP_T_TOG :
								      CH579_UEP_R_TOG), addr);
	cfg->stat.halted = false;

	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		ch579_start_in(dev, cfg);
	} else {
		ch579_arm_out(dev, cfg);
	}
	irq_unlock(key);

	return 0;
}

static int ch579_set_address(const struct device *dev, uint8_t addr)
{
	struct ch579_udc_data *data = udc_get_private(dev);

	if (data->set_address_request) {
		data->pending_address = addr & 0x7fU;
		data->set_address_pending = true;
		data->set_address_request = false;
	} else {
		sys_write8(addr & 0x7fU, ch579_reg(dev, CH579_USB_DEV_AD));
	}

	return 0;
}

static int ch579_host_wakeup(const struct device *dev)
{
	return -ENOTSUP;
}

static enum udc_bus_speed ch579_device_speed(const struct device *dev)
{
	return UDC_BUS_SPEED_FS;
}

static void ch579_setup_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct k_msgq *msgq = arg2;
	struct ch579_setup_msg msg;

	ARG_UNUSED(arg3);

	while (true) {
		k_msgq_get(msgq, &msg, K_FOREVER);
		udc_setup_received(dev, msg.data);
	}
}

static int ch579_init(const struct device *dev)
{
	const struct ch579_udc_config *config = dev->config;
	struct ch579_udc_data *data = udc_get_private(dev);
	uintptr_t base = config->base;
	uint8_t pll = sys_read8(0x4000100aU);

	/* The USB SIE uses the 480 MHz PLL; power it from the SoC's 32 MHz source. */
	sys_write8(0x57U, 0x40001040U);
	sys_write8(0xa8U, 0x40001040U);
	sys_write8(pll | BIT(4), 0x4000100aU);
	sys_write8(0U, 0x40001040U);
	k_busy_wait(5000U);

	data->ep0_dma = ep0_dma;
	data->ep1_dma = ep1_dma;
	data->ep2_dma = ep2_dma;
	data->ep3_dma = ep3_dma;

	sys_write8(0U, base + CH579_USB_CTRL);
	sys_write8(BIT(7) | BIT(6) | BIT(3) | BIT(2), base + CH579_UEP4_1_MOD);
	sys_write8(BIT(7) | BIT(6) | BIT(3) | BIT(2), base + CH579_UEP2_3_MOD);
	sys_write16((uint16_t)((uintptr_t)ep0_dma & 0xffffU), base + CH579_UEP0_DMA);
	sys_write16((uint16_t)((uintptr_t)ep1_dma & 0xffffU), base + CH579_UEP1_DMA);
	sys_write16((uint16_t)((uintptr_t)ep2_dma & 0xffffU), base + CH579_UEP2_DMA);
	sys_write16((uint16_t)((uintptr_t)ep3_dma & 0xffffU), base + CH579_UEP3_DMA);

	for (uint8_t ep = 0U; ep < CH579_EP_COUNT; ep++) {
		/* Toggles are handled by hand in the ISR, as in the vendor code. */
		sys_write8(CH579_UEP_R_ACK | CH579_UEP_T_NAK, ch579_ep_ctrl_reg(dev, ep));
	}

	sys_write8(0U, base + CH579_USB_DEV_AD);
	sys_write8(0xffU, base + CH579_USB_INT_FG);
	sys_write8(CH579_USB_INT_TRANSFER | CH579_USB_INT_BUS_RESET |
		   CH579_USB_INT_SUSPEND, base + CH579_USB_INT_EN);
	sys_write16(sys_read16(0x4000101aU) | BIT(7), 0x4000101aU);
	config->irq_config(dev);

	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL,
				   CH579_EP_MPS, 0U) != 0 ||
	    udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL,
				   CH579_EP_MPS, 0U) != 0) {
		return -EIO;
	}

	return 0;
}

static int ch579_enable(const struct device *dev)
{
	uintptr_t base = ch579_reg(dev, 0U);

	sys_write8(CH579_USB_INT_BUSY | CH579_USB_DMA_EN | CH579_USB_DEV_PULLUP,
		   base + CH579_USB_CTRL);
	sys_write8(CH579_UDEV_PD_DIS | CH579_UDEV_PORT_EN, base + CH579_UDEV_CTRL);

	return 0;
}

static int ch579_disable(const struct device *dev)
{
	uintptr_t base = ch579_reg(dev, 0U);

	sys_write8(CH579_USB_INT_BUSY | CH579_USB_DMA_EN, base + CH579_USB_CTRL);
	sys_write8(0U, base + CH579_UDEV_CTRL);

	return 0;
}

static int ch579_shutdown(const struct device *dev)
{
	ch579_disable(dev);
	(void)udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	(void)udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);

	return 0;
}

static void ch579_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void ch579_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

static void ch579_handle_setup(const struct device *dev)
{
	const struct ch579_udc_config *config = dev->config;
	struct ch579_udc_data *data = udc_get_private(dev);
	struct ch579_setup_msg msg;
	uint8_t len = sys_read8(ch579_reg(dev, CH579_USB_RX_LEN));

	data->set_address_request = false;
	data->set_address_pending = false;
	data->set_address_status_done = false;
	/* A new SETUP abandons a control IN transfer that is still in progress */
	data->ep_in[0].tx_offset = 0U;
	data->ep_in[0].tx_zlp = false;
	sys_write8(0U, ch579_reg(dev, CH579_EP_CTRL_OFFSET(0U)));
	if (len != sizeof(msg.data)) {
		ch579_set_response(dev, 0U, false, CH579_UEP_R_STALL);
		return;
	}

	memcpy(msg.data, ch579_ep_rx_buffer(dev, 0U), sizeof(msg.data));
	data->set_address_request = msg.data[0] == 0U && msg.data[1] == 5U &&
				    msg.data[3] == 0U && msg.data[4] == 0U &&
				    msg.data[5] == 0U && msg.data[6] == 0U &&
				    msg.data[7] == 0U;
	if (data->set_address_request && msg.data[2] <= 127U) {
		data->pending_address = msg.data[2];
		data->set_address_pending = true;
	}
	if (data->set_address_request && data->set_address_pending) {
		/* Like the vendor code: answer the status IN stage from the ISR. */
		sys_write8(CH579_UEP_R_TOG | CH579_UEP_T_TOG | CH579_UEP_R_ACK | CH579_UEP_T_ACK,
			   ch579_ep_ctrl_reg(dev, 0U));
	} else if ((msg.data[0] & 0x80U) == 0U && (msg.data[6] | msg.data[7]) != 0U) {
		/*
		 * Host to device data stage: the controller acknowledges the data into its buffer,
		 * so keep it NAKed until the stack has queued a buffer to receive it into.
		 */
		sys_write8(CH579_UEP_R_TOG | CH579_UEP_T_TOG | CH579_UEP_R_NAK | CH579_UEP_T_NAK,
			   ch579_ep_ctrl_reg(dev, 0U));
	} else {
		sys_write8(CH579_UEP_R_TOG | CH579_UEP_T_TOG | CH579_UEP_R_ACK | CH579_UEP_T_NAK,
			   ch579_ep_ctrl_reg(dev, 0U));
	}

	if (k_msgq_put(config->setup_msgq, &msg, K_NO_WAIT) != 0) {
		LOG_WRN("Dropping SETUP packet while control path is busy");
		ch579_set_response(dev, 0U, false, CH579_UEP_R_STALL);
	}
}

static void ch579_handle_in(const struct device *dev, uint8_t ep)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_IN | ep);
	struct ch579_udc_data *data = udc_get_private(dev);
	struct ch579_ep_state *state = &data->ep_in[ep];
	struct net_buf *buf = udc_buf_peek(cfg);

	if (ep != 0U) {
		sys_write8(sys_read8(ch579_ep_ctrl_reg(dev, ep)) ^ CH579_UEP_T_TOG,
			   ch579_ep_ctrl_reg(dev, ep));
	}
	ch579_set_response(dev, ep, true, CH579_UEP_T_NAK);
	if (ep == 0U && data->set_address_pending) {
		/* CH579 applies SET_ADDRESS after the status IN handshake. */
		uintptr_t addr_reg = ch579_reg(dev, CH579_USB_DEV_AD);
		uint8_t gp_bit = sys_read8(addr_reg) & BIT(7);

		sys_write8(gp_bit | data->pending_address, addr_reg);
		data->set_address_pending = false;
		data->set_address_request = false;
		sys_write8(CH579_UEP_R_ACK | CH579_UEP_T_NAK,
			   ch579_ep_ctrl_reg(dev, 0U));
		if (buf == NULL) {
			/* The core has not queued its status ZLP yet. */
			data->set_address_status_done = true;
		}
	}

	if (buf == NULL) {
		udc_ep_set_busy(cfg, false);
		return;
	}

	if (state->tx_zlp) {
		state->tx_zlp = false;
		if (udc_ep_buf_has_zlp(buf)) {
			udc_ep_buf_clear_zlp(buf);
		}
	} else if (state->tx_offset < buf->len || udc_ep_buf_has_zlp(buf)) {
		if (ep == 0U) {
			/* EP0 uses manual DATA PID toggling for multi-packet transfers. */
			sys_write8(sys_read8(ch579_ep_ctrl_reg(dev, ep)) ^ CH579_UEP_T_TOG,
				   ch579_ep_ctrl_reg(dev, ep));
		}
		ch579_start_in(dev, cfg);
		return;
	}

	buf = udc_buf_get(cfg);
	state->tx_offset = 0U;
	udc_ep_set_busy(cfg, false);
	(void)udc_submit_ep_event(dev, buf, 0);
	ch579_start_in(dev, cfg);
}

static void ch579_handle_out(const struct device *dev, uint8_t ep)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, ep);
	struct net_buf *buf = udc_buf_peek(cfg);
	struct udc_buf_info *info;
	uint8_t len = sys_read8(ch579_reg(dev, CH579_USB_RX_LEN));
	bool complete;

	/* The ISR only gets here for an in-sequence packet: advance the DATA PID. */
	sys_write8(sys_read8(ch579_ep_ctrl_reg(dev, ep)) ^ CH579_UEP_R_TOG,
		   ch579_ep_ctrl_reg(dev, ep));
	if (ep != 0U) {
		/* SETUP is accepted through the EP0 R response: keep EP0 ACK. */
		ch579_set_response(dev, ep, false, CH579_UEP_R_NAK);
	}

	if (buf == NULL) {
		udc_ep_set_busy(cfg, false);
		return;
	}

	info = udc_get_buf_info(buf);
	if (len > net_buf_tailroom(buf)) {
		buf = udc_buf_get(cfg);
		udc_ep_set_busy(cfg, false);
		(void)udc_submit_ep_event(dev, buf, -EOVERFLOW);
		ch579_arm_out(dev, cfg);
		return;
	}

	if (len > 0U) {
		net_buf_add_mem(buf, ch579_ep_rx_buffer(dev, ep), len);
	}

	complete = info->status || len < cfg->mps || net_buf_tailroom(buf) == 0U;
	if (complete) {
		buf = udc_buf_get(cfg);
		udc_ep_set_busy(cfg, false);
		(void)udc_submit_ep_event(dev, buf, 0);
	}

	ch579_arm_out(dev, cfg);
}

static void ch579_isr(const void *arg)
{
	const struct device *dev = arg;
	uintptr_t base = ch579_reg(dev, 0U);
	uint8_t flags = sys_read8(base + CH579_USB_INT_FG);

	if ((flags & CH579_USB_INT_TRANSFER) != 0U) {
		uint8_t status = sys_read8(base + CH579_USB_INT_ST);
		uint8_t token = status & CH579_USB_TOKEN_MASK;
		uint8_t ep = status & CH579_USB_EP_MASK;

		if (token == CH579_USB_TOKEN_SETUP && ep == 0U) {
			ch579_handle_setup(dev);
		} else if (token == CH579_USB_TOKEN_IN && ep < CH579_EP_COUNT) {
			ch579_handle_in(dev, ep);
		} else if (token == CH579_USB_TOKEN_OUT && ep < CH579_EP_COUNT &&
			   (status & CH579_USB_ST_TOG_OK) != 0U) {
			ch579_handle_out(dev, ep);
		}

		sys_write8(CH579_USB_INT_TRANSFER, base + CH579_USB_INT_FG);
	} else if ((flags & CH579_USB_INT_BUS_RESET) != 0U) {
		struct ch579_udc_data *data = udc_get_private(dev);
		const struct ch579_udc_config *config = dev->config;

		sys_write8(0U, base + CH579_USB_DEV_AD);
		for (uint8_t ep = 0U; ep < CH579_EP_COUNT; ep++) {
			sys_write8(CH579_UEP_R_ACK | CH579_UEP_T_NAK,
				   ch579_ep_ctrl_reg(dev, ep));
			data->ep_in[ep].tx_offset = 0U;
			data->ep_in[ep].tx_zlp = false;
		}
		data->set_address_request = false;
		data->set_address_pending = false;
		k_msgq_purge(config->setup_msgq);
		(void)udc_submit_event(dev, UDC_EVT_RESET, 0);
		sys_write8(CH579_USB_INT_BUS_RESET, base + CH579_USB_INT_FG);
	} else if ((flags & CH579_USB_INT_SUSPEND) != 0U) {
		if ((sys_read8(base + CH579_USB_MIS_ST) & CH579_USB_ST_SUSPEND) != 0U) {
			udc_set_suspended(dev, true);
			(void)udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
		} else {
			udc_set_suspended(dev, false);
			(void)udc_submit_event(dev, UDC_EVT_RESUME, 0);
		}
		sys_write8(CH579_USB_INT_SUSPEND, base + CH579_USB_INT_FG);
	} else {
		sys_write8(flags, base + CH579_USB_INT_FG);
	}

	if ((flags & CH579_USB_INT_FIFO_OV) != 0U) {
		sys_write8(CH579_USB_INT_FIFO_OV, base + CH579_USB_INT_FG);
	}
}

static int ch579_driver_preinit(const struct device *dev)
{
	const struct ch579_udc_config *config = dev->config;
	struct udc_data *udc = dev->data;
	int ret;

	k_mutex_init(&udc->mutex);
	udc->caps.mps0 = UDC_MPS0_64;
	udc->caps.addr_before_status = true;

	for (uint8_t ep = 0U; ep < CH579_EP_COUNT; ep++) {
		struct udc_ep_config *out = &config->ep_cfg_out[ep];
		struct udc_ep_config *in = &config->ep_cfg_in[ep];

		out->addr = ep;
		out->caps.out = 1U;
		out->caps.mps = CH579_EP_MPS;
		in->addr = USB_EP_DIR_IN | ep;
		in->caps.in = 1U;
		in->caps.mps = CH579_EP_MPS;
		if (ep == 0U) {
			out->caps.control = 1U;
			in->caps.control = 1U;
		} else {
			out->caps.bulk = 1U;
			out->caps.interrupt = 1U;
			in->caps.bulk = 1U;
			in->caps.interrupt = 1U;
		}

		ret = udc_register_ep(dev, out);
		if (ret != 0) {
			return ret;
		}
		ret = udc_register_ep(dev, in);
		if (ret != 0) {
			return ret;
		}
	}

	k_thread_create(&((struct ch579_udc_data *)udc->priv)->setup_thread,
			config->thread_stack, config->thread_stack_size,
			ch579_setup_thread, (void *)dev, config->setup_msgq, NULL,
			K_PRIO_COOP(2), 0, K_NO_WAIT);
	k_thread_name_set(&((struct ch579_udc_data *)udc->priv)->setup_thread, dev->name);

	return 0;
}

static const struct udc_api ch579_api = {
	.lock = ch579_lock,
	.unlock = ch579_unlock,
	.device_speed = ch579_device_speed,
	.init = ch579_init,
	.enable = ch579_enable,
	.disable = ch579_disable,
	.shutdown = ch579_shutdown,
	.set_address = ch579_set_address,
	.host_wakeup = ch579_host_wakeup,
	.ep_enable = ch579_ep_enable,
	.ep_disable = ch579_ep_disable,
	.ep_set_halt = ch579_ep_set_halt,
	.ep_clear_halt = ch579_ep_clear_halt,
	.ep_enqueue = ch579_ep_enqueue,
	.ep_dequeue = ch579_ep_dequeue,
};

#define UDC_CH579_DEVICE_DEFINE(n)                                                                 \
	K_THREAD_STACK_DEFINE(ch579_udc_stack_##n, 768);                                           \
	K_MSGQ_DEFINE(ch579_udc_setup_msgq_##n, sizeof(struct ch579_setup_msg), 4, 4);             \
	static struct udc_ep_config ch579_ep_cfg_out_##n[CH579_EP_COUNT];                          \
	static struct udc_ep_config ch579_ep_cfg_in_##n[CH579_EP_COUNT];                           \
	static struct ch579_udc_data ch579_udc_priv_##n;                                           \
	static struct udc_data ch579_udc_data_##n = { .priv = &ch579_udc_priv_##n };               \
	static void ch579_irq_config_##n(const struct device *dev)                                 \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), ch579_isr,                  \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct ch579_udc_config ch579_udc_cfg_##n = {                                 \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.ep_cfg_out = ch579_ep_cfg_out_##n,                                                \
		.ep_cfg_in = ch579_ep_cfg_in_##n,                                                  \
		.thread_stack = ch579_udc_stack_##n,                                               \
		.thread_stack_size = K_THREAD_STACK_SIZEOF(ch579_udc_stack_##n),                   \
		.setup_msgq = &ch579_udc_setup_msgq_##n,                                           \
		.irq_config = ch579_irq_config_##n,                                                \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, ch579_driver_preinit, NULL, &ch579_udc_data_##n,                  \
			      &ch579_udc_cfg_##n, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, \
			      &ch579_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_CH579_DEVICE_DEFINE)
