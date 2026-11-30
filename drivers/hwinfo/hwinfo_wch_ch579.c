/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/sys_io.h>

/*
 * The unique chip ID, 8 bytes that the ISP tool shows. Its first 6 bytes are what the vendor
 * GetMACAddress() reads as the MAC address.
 */
#define CH579_ROM_UID_ADDR 0x00040608UL
#define CH579_DEVICE_ID_LEN 8U

ssize_t z_impl_hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
	size_t len = MIN(length, CH579_DEVICE_ID_LEN);

	for (size_t i = 0U; i < len; i++) {
		buffer[i] = sys_read8(CH579_ROM_UID_ADDR + i);
	}

	return len;
}
