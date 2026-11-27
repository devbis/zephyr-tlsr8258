/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define CH579_SYS_BASE         0x40001000UL
#define CH579_CLK_SYS_CFG      (CH579_SYS_BASE + 0x08UL) /* 16 bit, safe access */
#define CH579_HFCK_PWR_CTRL    (CH579_SYS_BASE + 0x0aUL) /* 8 bit, safe access */
#define CH579_SAFE_ACCESS_SIG  (CH579_SYS_BASE + 0x40UL) /* 8 bit */
#define CH579_CFG_FLASH        (CH579_SYS_BASE + 0x4aUL) /* 8 bit, safe access */
#define CH579_RST_WDOG_CTRL    (CH579_SYS_BASE + 0x46UL) /* 8 bit, safe access */

#define CH579_SOFTWARE_RESET   BIT(0)
#define CH579_SAFE_SIG1        0x57U
#define CH579_SAFE_SIG2        0xa8U
#define CH579_CFG_FLASH_X_MASK 0x0fU
#define CH579_CLK_XT32M_PON    BIT(2)
#define CH579_CLK_OSC32M_XT    BIT(9)

/* Fsys taken directly from the external 32 MHz oscillator */
#define CH579_CLK_SYS_32M      ((2U << 6) | 0x08U)
#define CH579_CLK_SYS_32M_HSE  (CH579_CLK_SYS_32M | CH579_CLK_OSC32M_XT)

static void ch579_safe_write8(mm_reg_t reg, uint8_t val)
{
	sys_write8(CH579_SAFE_SIG1, CH579_SAFE_ACCESS_SIG);
	sys_write8(CH579_SAFE_SIG2, CH579_SAFE_ACCESS_SIG);
	sys_write8(val, reg);
	sys_write8(0U, CH579_SAFE_ACCESS_SIG);
}

static void ch579_safe_write16(mm_reg_t reg, uint16_t val)
{
	sys_write8(CH579_SAFE_SIG1, CH579_SAFE_ACCESS_SIG);
	sys_write8(CH579_SAFE_SIG2, CH579_SAFE_ACCESS_SIG);
	sys_write16(val, reg);
	sys_write8(0U, CH579_SAFE_ACCESS_SIG);
}

static void ch579_safe_write32(mm_reg_t reg, uint32_t val)
{
	sys_write8(CH579_SAFE_SIG1, CH579_SAFE_ACCESS_SIG);
	sys_write8(CH579_SAFE_SIG2, CH579_SAFE_ACCESS_SIG);
	sys_write32(val, reg);
	sys_write8(0U, CH579_SAFE_ACCESS_SIG);
}

void soc_early_init_hook(void)
{
	uint8_t flash_cfg = sys_read8(CH579_CFG_FLASH);
	uint8_t x = flash_cfg & CH579_CFG_FLASH_X_MASK;

	/* Same flash timing fix-up as the vendor SystemInit() */
	if (x >= 8U && x <= 13U) {
		x = MIN(2U + (x - 8U), 6U);
		ch579_safe_write8(CH579_CFG_FLASH,
				  (flash_cfg & ~CH579_CFG_FLASH_X_MASK) | x);
	}

	ch579_safe_write16(CH579_CLK_SYS_CFG, CH579_CLK_SYS_32M);
	ch579_safe_write8(CH579_HFCK_PWR_CTRL,
			  sys_read8(CH579_HFCK_PWR_CTRL) | CH579_CLK_XT32M_PON);

	/* Allow the external crystal to stabilize before selecting it. */
	for (uint32_t i = 0U; i < 20000U; i++) {
		__asm__ volatile("nop");
	}

	ch579_safe_write16(CH579_CLK_SYS_CFG, CH579_CLK_SYS_32M_HSE);
	ch579_safe_write32(CH579_SYS_BASE + 0x48UL,
			  sys_read32(CH579_SYS_BASE + 0x48UL) | BIT(2));
}

#ifdef CONFIG_REBOOT
void sys_arch_reboot(int type)
{
	ARG_UNUSED(type);

	/* Global software reset, the same way as the vendor SYS_ResetExecute() */
	ch579_safe_write8(CH579_RST_WDOG_CTRL,
			  sys_read8(CH579_RST_WDOG_CTRL) | CH579_SOFTWARE_RESET);

	for (;;) {
	}
}
#endif
