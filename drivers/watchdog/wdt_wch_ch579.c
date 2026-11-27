/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT wch_ch579_wdt

#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define CH579_WDT_COUNT_OFFSET 0x00U
#define CH579_WDT_CTRL_OFFSET  0x03U

#define CH579_WDT_RESET_ENABLE BIT(1)

#define CH579_WDT_TICK_CYCLES  131072U
#define CH579_WDT_COUNTER_TICKS 256U

struct wdt_ch579_config {
	uintptr_t base;
	uint32_t clock_frequency;
};

struct wdt_ch579_data {
	uint8_t reload;
	bool timeout_installed;
	bool enabled;
};

static void wdt_ch579_write_ctrl(uintptr_t addr, uint8_t value)
{
	sys_write8(0x57U, addr - 6U);
	sys_write8(0xa8U, addr - 6U);
	sys_write8(value, addr);
	sys_write8(0U, addr - 6U);
}

static int wdt_ch579_install_timeout(const struct device *dev,
				    const struct wdt_timeout_cfg *cfg)
{
	const struct wdt_ch579_config *config = dev->config;
	struct wdt_ch579_data *data = dev->data;
	uint64_t cycles;
	uint32_t ticks;

	if (cfg->window.min != 0U || cfg->window.max == 0U || cfg->callback != NULL ||
	    cfg->flags != WDT_FLAG_RESET_SOC) {
		return -EINVAL;
	}

	if (data->enabled) {
		return -EBUSY;
	}

	if (data->timeout_installed) {
		/* There is only one channel */
		return -ENOMEM;
	}

	cycles = (uint64_t)cfg->window.max * USEC_PER_MSEC * config->clock_frequency;
	ticks = cycles / ((uint64_t)CH579_WDT_TICK_CYCLES * USEC_PER_SEC);
	if (ticks == 0U || ticks > CH579_WDT_COUNTER_TICKS) {
		return -EINVAL;
	}

	data->reload = (uint8_t)(0U - ticks);
	data->timeout_installed = true;

	return 0;
}

static int wdt_ch579_setup(const struct device *dev, uint8_t options)
{
	const struct wdt_ch579_config *config = dev->config;
	struct wdt_ch579_data *data = dev->data;

	if (options != 0U) {
		return -ENOTSUP;
	}

	if (!data->timeout_installed) {
		return -EINVAL;
	}

	if (data->enabled) {
		return -EBUSY;
	}

	sys_write8(data->reload, config->base + CH579_WDT_COUNT_OFFSET);
	wdt_ch579_write_ctrl(config->base + CH579_WDT_CTRL_OFFSET, CH579_WDT_RESET_ENABLE);
	data->enabled = true;

	return 0;
}

static int wdt_ch579_disable(const struct device *dev)
{
	const struct wdt_ch579_config *config = dev->config;
	struct wdt_ch579_data *data = dev->data;

	if (!data->enabled) {
		return -EALREADY;
	}

	wdt_ch579_write_ctrl(config->base + CH579_WDT_CTRL_OFFSET, 0U);
	data->enabled = false;
	/* Disabling drops the installed timeout, as the watchdog API describes */
	data->timeout_installed = false;

	return 0;
}

static int wdt_ch579_feed(const struct device *dev, int channel_id)
{
	const struct wdt_ch579_config *config = dev->config;
	struct wdt_ch579_data *data = dev->data;

	if (channel_id != 0 || !data->enabled) {
		return -EINVAL;
	}

	sys_write8(data->reload, config->base + CH579_WDT_COUNT_OFFSET);

	return 0;
}

static DEVICE_API(wdt, wdt_ch579_api) = {
	.setup = wdt_ch579_setup,
	.disable = wdt_ch579_disable,
	.install_timeout = wdt_ch579_install_timeout,
	.feed = wdt_ch579_feed,
};

#define WDT_CH579_INIT(n)                                                                          \
	static const struct wdt_ch579_config wdt_ch579_config_##n = {                              \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.clock_frequency = DT_PROP(DT_NODELABEL(cpu0), clock_frequency),                   \
	};                                                                                         \
	static struct wdt_ch579_data wdt_ch579_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &wdt_ch579_data_##n, &wdt_ch579_config_##n,           \
			      PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &wdt_ch579_api);

DT_INST_FOREACH_STATUS_OKAY(WDT_CH579_INIT)
