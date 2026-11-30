/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_IEEE802154_IEEE802154_WCH_CH579_RF_H_
#define ZEPHYR_DRIVERS_IEEE802154_IEEE802154_WCH_CH579_RF_H_

#include <stdint.h>
#include <stdbool.h>

/* Register blocks of the radio. The DMA, BB and LLE blocks follow each other at 0x100 bytes. */
struct ch579_rf {
	uintptr_t dma;
	uintptr_t bb;
	uintptr_t lle;
	uintptr_t rfend;
	/* Buffers of the DMA engine, the 4-byte aligned addresses of the RAM */
	uint32_t dma_tx_buf;
	uint32_t dma_rx_buf;
	/* Link layer timing derived from the system clock (the units are microseconds) */
	uint16_t tmos_a;
	uint16_t tmos_b;
	uint16_t tmos_c;
	/* Tuning results for 2401, 2440 and 2480 MHz: coarse (CO) and gain (GA) */
	uint8_t co_2401, ga_2401, co_2440, ga_2440, co_2480, ga_2480;
	bool adc_mode_fixed;
	bool tune_preset;
	/* Waits that ran out: bit 0 tuning, bit 1 RX filter, bit 2 RX ADC */
	uint8_t timeouts;
};

void ch579_rf_dma_init(struct ch579_rf *rf);
void ch579_rf_bb_init(struct ch579_rf *rf);
void ch579_rf_lle_init(struct ch579_rf *rf);
void ch579_rf_rfend_init(struct ch579_rf *rf);
void ch579_rf_tx_ctune(struct ch579_rf *rf);
void ch579_rf_tx_ftune(struct ch579_rf *rf);
void ch579_rf_rx_filter(struct ch579_rf *rf);
void ch579_rf_rx_adc(struct ch579_rf *rf);

/* Programs the synthesizer. freq_khz is the vendor "channel" argument, see the driver. */
void ch579_rf_set_synth(struct ch579_rf *rf, uint32_t freq_khz);

/* The whole bring-up in the order the vendor library does it */
void ch579_rf_init(struct ch579_rf *rf);

#endif /* ZEPHYR_DRIVERS_IEEE802154_IEEE802154_WCH_CH579_RF_H_ */
