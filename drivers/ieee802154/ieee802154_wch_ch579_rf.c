/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Bring-up of the CH579 radio: DMA, baseband, link layer engine and the analog RF front end
 * ("RFEND"). The register sequences were taken from the behaviour of the vendor BLE library.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "ieee802154_wch_ch579_rf.h"

/* DMA registers */
#define DMA_CFG_TX    0x08U
#define DMA_CFG_RX    0x0cU
#define DMA_TX_SRC0   0x10U
#define DMA_TX_SRC1   0x14U
#define DMA_RX_DST0   0x18U
#define DMA_RX_DST1   0x1cU
#define DMA_CFG_IRQ_MASK BIT(13)

/* Baseband registers */
#define BB_CTRL_CFG  0x00U
#define BB_CTRL_TX   0x2cU

/* Link layer registers */
#define LLE_CTRL_CFG 0x04U
#define LLE_INT_EN   0x0cU
#define LLE_TIMING0  0x14U /* then 0x1c, 0x24 ... pairs of slot delay and slot length */
#define LLE_TIMING8  0x58U
#define LLE_MODE     0x50U
#define LLE_MODE_ANALOG_ON 0x5dU

/* RFEND registers */
#define RFEND_TUNE_CTRL   0x04U
#define RFEND_08          0x08U
#define RFEND_0C          0x0cU
#define RFEND_28          0x28U
#define RFEND_2C          0x2cU
#define RFEND_30          0x30U
#define RFEND_TUNE_CODE   0x38U
#define RFEND_3C          0x3cU
#define RFEND_SYNTH       0x44U
#define RFEND_48          0x48U
#define RFEND_4C          0x4cU
#define RFEND_RX_FILTER   0x50U
#define RFEND_54          0x54U
#define RFEND_RX_ADC      0x58U
#define RFEND_5C          0x5cU
#define RFEND_ADC_RESULT  0x8cU
#define RFEND_TUNE_STATUS 0x90U
#define RFEND_TUNE_GA     0x94U
#define RFEND_FILTER_RES  0x9cU
#define RFEND_CO_TABLE    0xa0U /* 4-bit interpolation tables up to 0xd0 */

/* Tuning algorithm limits */
#define TUNE_WAIT_LOOPS    150000U
#define CAL_WAIT_LOOPS     150000U
#define TUNE_DIV_CO_A      39
#define TUNE_DIV_CO_B      40

static uint32_t rd(uintptr_t addr)
{
	return sys_read32(addr);
}

static void wr(uintptr_t addr, uint32_t val)
{
	sys_write32(val, addr);
}

static void set(uintptr_t addr, uint32_t bits)
{
	sys_write32(sys_read32(addr) | bits, addr);
}

static void clr(uintptr_t addr, uint32_t bits)
{
	sys_write32(sys_read32(addr) & ~bits, addr);
}

/* Replaces the field selected by mask with val (already shifted into place) */
static void field(uintptr_t addr, uint32_t mask, uint32_t val)
{
	sys_write32((sys_read32(addr) & ~mask) | (val & mask), addr);
}

void ch579_rf_dma_init(struct ch579_rf *rf)
{
	wr(rf->dma + DMA_TX_SRC0, rf->dma_tx_buf);
	wr(rf->dma + DMA_TX_SRC1, rf->dma_tx_buf);
	wr(rf->dma + DMA_RX_DST0, rf->dma_rx_buf);
	wr(rf->dma + DMA_RX_DST1, rf->dma_rx_buf);
	set(rf->dma + DMA_CFG_TX, DMA_CFG_IRQ_MASK);
	set(rf->dma + DMA_CFG_RX, DMA_CFG_IRQ_MASK);
}

void ch579_rf_bb_init(struct ch579_rf *rf)
{
	wr(rf->bb + BB_CTRL_CFG, 0x010822a5U);
	wr(rf->bb + BB_CTRL_TX, 0x00014e78U);
}

void ch579_rf_lle_init(struct ch579_rf *rf)
{
	/* Four slots, each with a delay and a length, then the last timing register */
	for (uint32_t i = 0U; i < 4U; i++) {
		wr(rf->lle + LLE_TIMING0 + 0x10U * i, rf->tmos_a);
		wr(rf->lle + LLE_TIMING0 + 8U + 0x10U * i, rf->tmos_b);
	}
	wr(rf->lle + LLE_TIMING8, rf->tmos_c);
	wr(rf->lle + LLE_CTRL_CFG, 0x1fU);
	wr(rf->lle + LLE_INT_EN, 0x31fU);
}

/* A short delay between the steps of the reset of the analog block */
static void spin(void)
{
	for (volatile int i = 0; i < 0x14; i++) {
	}
}

static void rfend_reset(struct ch579_rf *rf)
{
	const uintptr_t r = rf->rfend + RFEND_0C;

	set(r, BIT(12));
	spin();
	clr(r, BIT(12));
	spin();
	set(r, BIT(12));
	spin();
	set(r, BIT(0));
	spin();
	clr(r, BIT(0));
	spin();
	set(r, BIT(0));
	spin();
	set(r, BIT(8));
	spin();
	clr(r, BIT(8));
	spin();
	set(r, BIT(8));
	spin();
}

void ch579_rf_rfend_init(struct ch579_rf *rf)
{
	const uintptr_t e = rf->rfend;

	rfend_reset(rf);

	wr(e + RFEND_28, 0x480U);
	field(e + RFEND_48, 0x70000000U, 0x60000000U);
	field(e + RFEND_48, 0x0000f000U, 0x00006000U);
	set(e + RFEND_48, BIT(31));
	clr(e + RFEND_4C, 0x700U);
	set(e + RFEND_54, BIT(7));
	field(e + RFEND_3C, 0x0000f000U, 0x00008000U);
	field(e + RFEND_3C, 0x07000000U, 0x02000000U);
	field(e + RFEND_3C, 0xe0000000U, 0x40000000U);
	set(e + RFEND_5C, 0x70000000U);
	set(e + RFEND_5C, 0x00700000U);
	set(e + RFEND_5C, 0x00070000U);
	clr(e + RFEND_5C, 0x07000000U);
	field(e + RFEND_2C, 0x00700000U, 0x00200000U);
	field(e + RFEND_2C, 0x07000000U, 0x05000000U);
	set(e + RFEND_2C, 0x3000U);
	set(e + RFEND_2C, 0x30000U);
	clr(e + RFEND_30, 0xfU);
	clr(e + RFEND_30, 0xf0U);
	field(e + RFEND_30, 0x70000000U, 0x40000000U);
}

/* Waits until the tuning loop reports that the coarse and the gain loops have locked */
static void wait_tune(struct ch579_rf *rf)
{
	for (uint32_t i = 0U; i < TUNE_WAIT_LOOPS; i++) {
		const uint32_t st = rd(rf->rfend + RFEND_TUNE_STATUS);

		if ((st & BIT(26)) != 0U && (st & BIT(25)) != 0U) {
			return;
		}
	}
	rf->timeouts |= BIT(0);
}

/* Starts a tuning run at the frequency code (bits 8 to 16 of RFEND+0x38) */
static void tune_at(struct ch579_rf *rf, uint32_t code, uint8_t *co, uint8_t *ga)
{
	const uintptr_t e = rf->rfend;

	clr(e + RFEND_TUNE_CTRL, BIT(0));
	field(e + RFEND_TUNE_CODE, 0x0001ff00U, code);
	set(e + RFEND_TUNE_CTRL, BIT(0));
	wait_tune(rf);
	*co = rd(e + RFEND_TUNE_STATUS) & 0x3fU;
	*ga = (rd(e + RFEND_TUNE_GA) & 0x1ffffU) >> 10;
}

/* Stores the nibble idx of the 4-bit table that starts at RFEND+0xa0 */
static void table_put(struct ch579_rf *rf, uint32_t idx, uint32_t val)
{
	const uintptr_t a = rf->rfend + RFEND_CO_TABLE + 4U * (idx / 8U);
	const uint32_t sh = 4U * (idx % 8U);

	field(a, 0xfU << sh, (val & 0xfU) << sh);
}

/* Division as the vendor library does it, 0 for a zero divisor */
static int32_t divq(int32_t num, int32_t den)
{
	return den == 0 ? 0 : num / den;
}

void ch579_rf_tx_ctune(struct ch579_rf *rf)
{
	const uintptr_t e = rf->rfend;
	int32_t diff_a, diff_b, ga_a, ga_b;
	uint32_t i;

	clr(e + RFEND_TUNE_CTRL, BIT(8));
	clr(e + RFEND_28, BIT(12));
	clr(e + RFEND_2C, BIT(4));
	set(e + RFEND_08, BIT(17));
	set(e + RFEND_TUNE_CTRL, BIT(4));

	if (rf->tune_preset) {
		/* The tuning results were set by the caller, use them once */
		rf->tune_preset = false;
	} else {
		tune_at(rf, 0xc000U, &rf->co_2401, &rf->ga_2401);
		tune_at(rf, 0xe700U, &rf->co_2480, &rf->ga_2480);
		tune_at(rf, 0xd300U, &rf->co_2440, &rf->ga_2440);
	}

	diff_a = (int32_t)rf->co_2401 - rf->co_2440;

	/* Coarse tuning between 2401 and 2440 MHz: 39 steps down from the difference to 0 */
	for (i = 0U; i < 39U; i++) {
		table_put(rf, i, divq(diff_a * (TUNE_DIV_CO_A - (int32_t)i), TUNE_DIV_CO_A));
	}
	/* The last nibble of the 5th word is cleared */
	table_put(rf, 39U, 0U);

	diff_b = (int32_t)rf->co_2440 - rf->co_2480;
	/* Coarse tuning between 2440 and 2480 MHz: 42 steps up from 0 to the difference */
	for (i = 0U; i < 42U; i++) {
		table_put(rf, 40U + i, divq(diff_b * (int32_t)(i + 1U), TUNE_DIV_CO_B));
	}

	/* Gain tuning, the nibbles from index 82 on in the same table (RFEND+0xc8 bits 8 on) */
	ga_a = (int32_t)rf->ga_2440 - rf->ga_2480;
	for (i = 0U; i < 10U; i++) {
		table_put(rf, 82U + i, divq(ga_a * (int32_t)(10U - i), diff_b) | 8U);
	}
	table_put(rf, 92U, 0U);
	ga_b = (int32_t)rf->ga_2401 - rf->ga_2440;
	for (i = 0U; i < 3U; i++) {
		table_put(rf, 93U + i, divq(ga_b * (int32_t)(i + 1U), diff_a));
	}
	for (i = 0U; i < 7U; i++) {
		table_put(rf, 96U + i, divq(ga_b * (int32_t)(i + 4U), diff_a));
	}

	clr(e + RFEND_TUNE_CTRL, BIT(4));
	clr(e + RFEND_TUNE_CTRL, BIT(0));
	set(e + RFEND_28, BIT(12));
	set(e + RFEND_2C, BIT(4));
	field(e + RFEND_TUNE_CODE, 0x3fU, rf->co_2440);
	field(e + RFEND_TUNE_CODE, 0x7f000000U, (uint32_t)rf->ga_2440 << 24);
}

void ch579_rf_tx_ftune(struct ch579_rf *rf)
{
	set(rf->rfend + RFEND_TUNE_CTRL, BIT(8));
}

void ch579_rf_rx_filter(struct ch579_rf *rf)
{
	const uintptr_t e = rf->rfend;

	clr(e + RFEND_RX_FILTER, BIT(16));
	set(e + RFEND_08, BIT(21));
	set(e + RFEND_0C, BIT(4));
	clr(e + RFEND_0C, BIT(4));
	set(e + RFEND_0C, BIT(4));
	set(e + RFEND_TUNE_CTRL, BIT(12));
	for (uint32_t i = 0U; (rd(e + RFEND_FILTER_RES) & BIT(8)) == 0U; i++) {
		if (i >= CAL_WAIT_LOOPS) {
			rf->timeouts |= BIT(1);
			break;
		}
	}
	set(e + RFEND_RX_FILTER, BIT(16));
	field(e + RFEND_RX_FILTER, 0x1fU, rd(e + RFEND_FILTER_RES) & 0x1fU);
	clr(e + RFEND_08, BIT(21));
}

void ch579_rf_rx_adc(struct ch579_rf *rf)
{
	const uintptr_t e = rf->rfend;
	uint8_t a[17] = {0};
	uint32_t n = 0U;
	uint32_t valid = 0U;
	uint32_t v;

	clr(e + RFEND_RX_ADC, BIT(16));
	set(e + RFEND_08, BIT(16));

	if (rf->adc_mode_fixed) {
		clr(e + RFEND_0C, BIT(8));
		clr(e + RFEND_TUNE_CTRL, BIT(16));
		set(e + RFEND_0C, BIT(8));
		set(e + RFEND_TUNE_CTRL, BIT(16));
		return;
	}

	/* Up to 16 measurements, kept in ascending order, until 3 of them are not 0xf */
	for (n = 0U; n < 16U; n++) {
		uint32_t j;

		clr(e + RFEND_0C, BIT(8));
		set(e + RFEND_TUNE_CTRL, BIT(16));
		set(e + RFEND_0C, BIT(8));
		for (uint32_t w = 0U; (rd(e + RFEND_ADC_RESULT) & BIT(8)) == 0U; w++) {
			if (w >= CAL_WAIT_LOOPS) {
				rf->timeouts |= BIT(2);
				break;
			}
		}
		v = rd(e + RFEND_ADC_RESULT) & 0xfU;
		clr(e + RFEND_TUNE_CTRL, BIT(16));
		if (v != 0xfU) {
			valid++;
		}

		for (j = 0U; j < n; j++) {
			if (v < a[j]) {
				break;
			}
		}
		for (uint32_t k = n; k > j; k--) {
			a[k] = a[k - 1U];
		}
		a[j] = (uint8_t)v;

		if (valid == 3U) {
			break;
		}
	}

	if (valid == 0U) {
		field(e + RFEND_RX_ADC, 0x780U, 0x280U);
		return;
	}

	/* The smallest measurement, lowered a bit */
	v = a[0];
	if (v < 9U) {
		if (v > 4U) {
			v -= 2U;
		} else if (v > 1U) {
			v -= 1U;
		} else if (v == 0U) {
			v = 3U;
		}
	} else {
		v -= 3U;
	}
	field(e + RFEND_RX_ADC, 0x780U, (v & 0xfU) << 7);
}

void ch579_rf_set_synth(struct ch579_rf *rf, uint32_t freq_khz)
{
	const uintptr_t e = rf->rfend;
	const uint32_t whole = freq_khz / 64000U;
	const uint32_t rest = freq_khz % 64000U;

	set(e + RFEND_2C, BIT(1));
	field(e + RFEND_SYNTH, 0x01f00000U, (whole & 0x1fU) << 20);
	field(e + RFEND_SYNTH, 0x0003ffffU, (rest << 10) / 250U);
}

void ch579_rf_init(struct ch579_rf *rf)
{
	ch579_rf_dma_init(rf);
	ch579_rf_lle_init(rf);
	ch579_rf_rfend_init(rf);
	ch579_rf_bb_init(rf);

	/* The tuning and calibration run with the analog part on (LLE mode 0x5d) */
	wr(rf->lle + LLE_MODE, LLE_MODE_ANALOG_ON);
	ch579_rf_tx_ctune(rf);
	ch579_rf_tx_ftune(rf);
	ch579_rf_rx_filter(rf);
	ch579_rf_rx_adc(rf);
	wr(rf->lle + LLE_MODE, 0U);
}
