/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT wch_ch579_flash_controller

#include <errno.h>
#include <string.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "flash_priv.h"

#define CH579_FLASH_DATA_OFFSET     0x00U
#define CH579_FLASH_ADDR_OFFSET     0x04U
#define CH579_FLASH_COMMAND_OFFSET  0x08U
#define CH579_FLASH_PROTECT_OFFSET  0x09U
#define CH579_FLASH_STATUS_OFFSET   0x0aU

#define CH579_SYS_BASE              0x40001000U
#define CH579_SAFE_ACCESS_OFFSET    0x40U
#define CH579_BAT_DET_CTRL_OFFSET   0x24U
#define CH579_BAT_DET_CFG_OFFSET    0x25U
#define CH579_BAT_STATUS_OFFSET     0x26U

#define CH579_FLASH_PROTECT_LOCK    0x80U
#define CH579_FLASH_CODE_WRITE      BIT(3)
#define CH579_FLASH_BAT_DET_ENABLE  BIT(0)
#define CH579_FLASH_BAT_LOWER_IE    BIT(2)
#define CH579_FLASH_BAT_LOW_IE      BIT(3)
#define CH579_FLASH_BAT_STATUS_MASK 0x03U
#define CH579_FLASH_ERASE_COMMAND   0xa6U
#define CH579_FLASH_WRITE_COMMAND   0x9aU
#define CH579_FLASH_STATUS_ERROR    0x03U
#define CH579_FLASH_STATUS_ADDR_OK  BIT(6)

struct flash_wch_ch579_config {
	uintptr_t controller_base;
	uintptr_t base;
	size_t size;
	size_t erase_block_size;
	struct flash_parameters params;
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	struct flash_pages_layout layout;
#endif
};

struct flash_wch_ch579_data {
	struct k_mutex lock;
};

static void flash_wch_ch579_safe_write8(uintptr_t addr, uint8_t value)
{
	uintptr_t safe_access = CH579_SYS_BASE + CH579_SAFE_ACCESS_OFFSET;

	sys_write8(0x57U, safe_access);
	sys_write8(0xa8U, safe_access);
	sys_write8(value, addr);
	sys_write8(0U, safe_access);
}

static int flash_wch_ch579_prepare(const struct flash_wch_ch579_config *config)
{
	uintptr_t battery_control = CH579_SYS_BASE + CH579_BAT_DET_CTRL_OFFSET;
	uint8_t battery_status;

	if ((sys_read8(battery_control) & 0x0fU) !=
	    (CH579_FLASH_BAT_DET_ENABLE | CH579_FLASH_BAT_LOWER_IE | CH579_FLASH_BAT_LOW_IE)) {
		flash_wch_ch579_safe_write8(CH579_SYS_BASE + CH579_BAT_DET_CFG_OFFSET, 1U);
		flash_wch_ch579_safe_write8(battery_control, CH579_FLASH_BAT_DET_ENABLE);
		k_busy_wait(1U);
		flash_wch_ch579_safe_write8(battery_control,
					    CH579_FLASH_BAT_DET_ENABLE |
						    CH579_FLASH_BAT_LOWER_IE |
						    CH579_FLASH_BAT_LOW_IE);
	}

	battery_status = sys_read8(CH579_SYS_BASE + CH579_BAT_STATUS_OFFSET);
	if ((battery_status & CH579_FLASH_BAT_STATUS_MASK) != 0U) {
		return -EIO;
	}

	sys_write8(CH579_FLASH_PROTECT_LOCK,
		   config->controller_base + CH579_FLASH_PROTECT_OFFSET);
	sys_write8(CH579_FLASH_PROTECT_LOCK | CH579_FLASH_CODE_WRITE,
		   config->controller_base + CH579_FLASH_PROTECT_OFFSET);

	return 0;
}

static void flash_wch_ch579_lock(const struct flash_wch_ch579_config *config)
{
	sys_write8(CH579_FLASH_PROTECT_LOCK,
		   config->controller_base + CH579_FLASH_PROTECT_OFFSET);
}

static int flash_wch_ch579_check_status(const struct flash_wch_ch579_config *config)
{
	uint8_t status = sys_read8(config->controller_base + CH579_FLASH_STATUS_OFFSET);

	return ((status & CH579_FLASH_STATUS_ERROR) != 0U ||
		(status & CH579_FLASH_STATUS_ADDR_OK) == 0U) ? -EIO : 0;
}

static bool flash_wch_ch579_range_valid(const struct flash_wch_ch579_config *config,
					off_t offset, size_t len)
{
	return offset >= 0 && (size_t)offset <= config->size &&
	       len <= config->size - (size_t)offset;
}

static int flash_wch_ch579_read(const struct device *dev, off_t offset, void *data, size_t len)
{
	const struct flash_wch_ch579_config *config = dev->config;
	struct flash_wch_ch579_data *driver_data = dev->data;

	if (len == 0U) {
		return 0;
	}

	if (data == NULL || !flash_wch_ch579_range_valid(config, offset, len)) {
		return -EINVAL;
	}

	k_mutex_lock(&driver_data->lock, K_FOREVER);
	memcpy(data, (const void *)(config->base + (uintptr_t)offset), len);
	k_mutex_unlock(&driver_data->lock);

	return 0;
}

static int flash_wch_ch579_write(const struct device *dev, off_t offset,
				 const void *data, size_t len)
{
	const struct flash_wch_ch579_config *config = dev->config;
	struct flash_wch_ch579_data *driver_data = dev->data;
	const uint8_t *src = data;
	uintptr_t address;
	int ret;

	if (len == 0U) {
		return 0;
	}

	if (data == NULL || !flash_wch_ch579_range_valid(config, offset, len) ||
	    ((size_t)offset % config->params.write_block_size) != 0U ||
	    (len % config->params.write_block_size) != 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&driver_data->lock, K_FOREVER);
	ret = flash_wch_ch579_prepare(config);
	if (ret != 0) {
		goto out;
	}

	address = config->base + (uintptr_t)offset;
	for (size_t pos = 0U; pos < len; pos += config->params.write_block_size) {
		uint32_t word;

		memcpy(&word, src + pos, sizeof(word));
		sys_write32((uint32_t)address + (uint32_t)pos,
			   config->controller_base + CH579_FLASH_ADDR_OFFSET);
		sys_write32(word, config->controller_base + CH579_FLASH_DATA_OFFSET);
		sys_write8(CH579_FLASH_WRITE_COMMAND,
			   config->controller_base + CH579_FLASH_COMMAND_OFFSET);
		ret = flash_wch_ch579_check_status(config);
		if (ret != 0) {
			goto out;
		}
	}

out:
	flash_wch_ch579_lock(config);
	k_mutex_unlock(&driver_data->lock);

	return ret;
}

static int flash_wch_ch579_erase(const struct device *dev, off_t offset, size_t size)
{
	const struct flash_wch_ch579_config *config = dev->config;
	struct flash_wch_ch579_data *driver_data = dev->data;
	uintptr_t address;
	int ret;

	if (size == 0U) {
		return 0;
	}

	if (!flash_wch_ch579_range_valid(config, offset, size) ||
	    ((size_t)offset % config->erase_block_size) != 0U ||
	    (size % config->erase_block_size) != 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&driver_data->lock, K_FOREVER);
	ret = flash_wch_ch579_prepare(config);
	if (ret != 0) {
		goto out;
	}

	address = config->base + (uintptr_t)offset;
	for (size_t pos = 0U; pos < size; pos += config->erase_block_size) {
		sys_write32((uint32_t)address + (uint32_t)pos,
			   config->controller_base + CH579_FLASH_ADDR_OFFSET);
		sys_write8(CH579_FLASH_ERASE_COMMAND,
			   config->controller_base + CH579_FLASH_COMMAND_OFFSET);
		ret = flash_wch_ch579_check_status(config);
		if (ret != 0) {
			goto out;
		}
	}

out:
	flash_wch_ch579_lock(config);
	k_mutex_unlock(&driver_data->lock);

	return ret;
}

static const struct flash_parameters *flash_wch_ch579_get_parameters(const struct device *dev)
{
	const struct flash_wch_ch579_config *config = dev->config;

	return &config->params;
}

static int flash_wch_ch579_get_size(const struct device *dev, uint64_t *size)
{
	const struct flash_wch_ch579_config *config = dev->config;

	*size = config->size;

	return 0;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void flash_wch_ch579_page_layout(const struct device *dev,
					const struct flash_pages_layout **layout,
					size_t *layout_size)
{
	const struct flash_wch_ch579_config *config = dev->config;

	*layout = &config->layout;
	*layout_size = 1U;
}
#endif

static DEVICE_API(flash, flash_wch_ch579_api) = {
	.read = flash_wch_ch579_read,
	.write = flash_wch_ch579_write,
	.erase = flash_wch_ch579_erase,
	.get_parameters = flash_wch_ch579_get_parameters,
	.get_size = flash_wch_ch579_get_size,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = flash_wch_ch579_page_layout,
#endif
};

static int flash_wch_ch579_init(const struct device *dev)
{
	struct flash_wch_ch579_data *data = dev->data;

	k_mutex_init(&data->lock);
	flash_wch_ch579_lock(dev->config);

	return 0;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
#define FLASH_WCH_CH579_LAYOUT(n)                                                                  \
	.layout = {                                                                                \
		.pages_count = DT_REG_SIZE(SOC_NV_FLASH_CHILD_NODE(n)) /                           \
			       DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), erase_block_size),              \
		.pages_size = DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), erase_block_size),               \
	},
#else
#define FLASH_WCH_CH579_LAYOUT(n)
#endif

#define FLASH_WCH_CH579_INIT(n)                                                                    \
	BUILD_ASSERT(DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), write_block_size) == sizeof(uint32_t),    \
		     "CH579 flash write block size must be four bytes");                           \
	static const struct flash_wch_ch579_config flash_wch_ch579_config_##n = {                  \
		.controller_base = DT_INST_REG_ADDR(n),                                            \
		.base = DT_REG_ADDR(SOC_NV_FLASH_CHILD_NODE(n)),                                   \
		.size = DT_REG_SIZE(SOC_NV_FLASH_CHILD_NODE(n)),                                   \
		.erase_block_size = DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), erase_block_size),         \
		.params = {                                                                        \
			.write_block_size = DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), write_block_size), \
			.erase_value = DT_PROP(SOC_NV_FLASH_CHILD_NODE(n), erase_value),           \
		},                                                                                 \
		FLASH_WCH_CH579_LAYOUT(n)                                                          \
	};                                                                                         \
	static struct flash_wch_ch579_data flash_wch_ch579_data_##n;                               \
	DEVICE_DT_INST_DEFINE(n, flash_wch_ch579_init, NULL, &flash_wch_ch579_data_##n,            \
			      &flash_wch_ch579_config_##n, POST_KERNEL,                            \
			      CONFIG_FLASH_INIT_PRIORITY, &flash_wch_ch579_api);

DT_INST_FOREACH_STATUS_OKAY(FLASH_WCH_CH579_INIT)
