/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (c) 2021 Jernej Skrabec <jernej.skrabec@gmail.com>
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-03: Native USB power, firmware transport and bounded register access for PIE.
 * Modified 2026-12-04: Preserve read-only factory trim bytes for station calibration.
 * Modified 2026-12-22: Start at the first command mailbox after each firmware download.
 */
#include <errno.h>
#include <string.h>
#include "r33.h"

#define SYS_FUNCTION 0x0002
#define SECURITY_MODE 0x0014
#define EFUSE_PORT 0x0030
#define EFUSE_BANK 0x0034
#define FW_CONTROL 0x0080
#define CHIP_CONFIG 0x00f0
#define CHIP_STATUS 0x00f4
#define CHIP_ID 0x00fc
#define MAC_CONTROL 0x0100
#define QUEUE_MAP 0x010d
#define QUEUE_PAGES 0x0200
#define BEACON_HEAD 0x0209
#define BEACON_VALID 0x020a
#define DMA_STATUS 0x0210
#define FIRMWARE_TX_QUEUE 0x0422
#define BEACON_CONTROL 0x0550
#define EXT_FUNCTION 0x1000
#define EXT_CLOCK 0x1008
#define DMA_SOURCE 0x1200
#define DMA_DESTINATION 0x1204
#define DMA_CONTROL 0x1208
#define DMA_OWN R33_BIT(31)
#define DMA_CHECK_ENABLE R33_BIT(29)
#define DMA_BUS_ERROR R33_BIT(30)
#define DMA_CHECK_ERROR R33_BIT(27)
#define DMA_CHECK_RESET R33_BIT(25)
#define DMA_CHECK_CONTINUE R33_BIT(24)
#define FW_READY UINT32_C(0xc078)
#define TX_MEMORY UINT32_C(0x18780000)

void
r33_budget(struct r33_hw *h, unsigned ms)
{
	h->deadline = h->io.now_ms(h->io.context) + ms;
	h->error = 0;
	h->failed_register = 0;
}

static bool
within_budget(struct r33_hw *h)
{
	if (h->error == 0 && h->io.now_ms(h->io.context) >= h->deadline)
		h->error = ETIMEDOUT;
	return h->error == 0;
}

uint32_t
r33_read_reg(struct r33_hw *h, uint16_t address, unsigned width)
{
	uint32_t value = 0;
	if (within_budget(h)) {
		h->error = h->io.read(h->io.context, address, width, &value);
		if (h->error != 0)
			h->failed_register = address;
	}
	return value;
}

void
r33_write_reg(struct r33_hw *h, uint16_t address, unsigned width, uint32_t value)
{
	if (within_budget(h)) {
		h->error = h->io.write(h->io.context, address, width, value);
		if (h->error != 0)
			h->failed_register = address;
	}
}

void
r33_change_reg(struct r33_hw *h, uint16_t address, unsigned width, uint32_t clear, uint32_t set)
{
	uint32_t value = r33_read_reg(h, address, width);
	r33_write_reg(h, address, width, (value & ~clear) | set);
}

int
r33_wait_reg(struct r33_hw *h, uint16_t address, unsigned width, uint32_t mask,
    uint32_t expected, unsigned ms)
{
	uint64_t end = h->io.now_ms(h->io.context) + ms;
	for (unsigned tries = 0; tries < ms * 100U + 1U && within_budget(h); ++tries) {
		uint32_t value = r33_read_reg(h, address, width);
		if (h->error != 0)
			return h->error;
		if ((value & mask) == expected)
			return 0;
		if (h->io.now_ms(h->io.context) >= end)
			break;
		h->io.delay_us(h->io.context, 50);
	}
	if (h->error == 0) {
		h->error = ETIMEDOUT;
		h->failed_register = address;
	}
	return h->error;
}

int
r33_identity(struct r33_hw *h)
{
	uint32_t config, status, security;
	h->chip = (uint8_t)r33_read_reg(h, CHIP_ID, 1);
	config = r33_read_reg(h, CHIP_CONFIG, 4);
	status = r33_read_reg(h, CHIP_STATUS, 4);
	security = r33_read_reg(h, SECURITY_MODE, 1);
	if (h->error != 0)
		return h->error;
	h->cut = (uint8_t)((config >> 12) & 15);
	h->rom = (uint8_t)(status >> 28);
	h->rf_type = (uint8_t)((config >> 27) & 1);
	h->test_chip = (config & R33_BIT(23)) != 0;
	h->secure = (security & 3) == 0;
	if (h->chip != 0x16 || h->cut > 6 || h->test_chip)
		return ENODEV;
	return h->secure ? ENOTSUP : 0;
}

static int
power_stream(struct r33_hw *h, const struct r33_section *section)
{
	uint8_t selected = (uint8_t)(1U << (h->cut + 1));
	if (section->bytes == NULL || section->length != section->count * 8U)
		return EINVAL;
	for (uint32_t at = 0; at < section->length && within_budget(h); at += 8) {
		const uint8_t *p = section->bytes + at;
		uint16_t address = r33_le16(p);
		unsigned opcode = p[3];
		uint8_t mask = p[4], value = p[5];
		if ((p[2] & selected) == 0)
			continue;
		switch (opcode) {
		case 0:
			(void)r33_read_reg(h, address, 1);
			break;
		case 1:
			r33_change_reg(h, address, 1, mask, value & mask);
			break;
		case 2:
			(void)r33_wait_reg(h, address, 1, mask, value & mask, 1000);
			break;
		case 3:
			h->io.delay_us(h->io.context, address * (value == 0 ? 1U : 1000U));
			break;
		default:
			return EINVAL;
		}
	}
	(void)within_budget(h);
	return h->error;
}

int
r33_power(struct r33_hw *h, bool on)
{
	int error;
	if (h->cut > 6 || h->tables.section[0].bytes == NULL || h->tables.section[1].bytes == NULL)
		return EINVAL;
	if (!on) {
		error = power_stream(h, &h->tables.section[1]);
		h->powered = h->firmware_ready = false;
		if (error == 0)
			h->power_touched = false;
		return error;
	}
	if (h->secure || h->test_chip)
		return ENOTSUP;
	h->power_touched = true;
	if (r33_read_reg(h, FW_CONTROL, 2) == FW_READY) {
		uint32_t rpwm = r33_read_reg(h, 0xfe58, 1);
		r33_write_reg(h, 0xfe58, 1, (rpwm ^ 128U) & 128U);
	}
	if (h->error != 0)
		return h->error;
	if (r33_read_reg(h, MAC_CONTROL, 1) != 0xea && (r33_read_reg(h, CHIP_STATUS+1, 1) & 1) == 0) {
		error = power_stream(h, &h->tables.section[1]);
		if (error != 0)
			return error;
	}
	error = power_stream(h, &h->tables.section[0]);
	if (error != 0)
		return error;
	r33_change_reg(h, CHIP_STATUS+1, 1, 1, 0);
	r33_change_reg(h, EXT_FUNCTION, 4, 0, R33_BIT(16) | R33_BIT(17));
	r33_change_reg(h, SYS_FUNCTION+1, 1, 0, R33_BIT(3) | R33_BIT(4) | R33_BIT(6) | R33_BIT(7));
	if (h->error == 0)
		h->powered = true;
	return h->error;
}

struct saved_register {
	uint16_t address;
	unsigned width;
	uint32_t value;
};

static int
restore(struct r33_hw *h, struct saved_register *registers, unsigned count)
{
	int original = h->error, first = 0;
	uint16_t failed = h->failed_register;
	uint64_t saved_deadline = h->deadline;
	uint64_t cleanup_deadline = h->io.now_ms(h->io.context) + 3000;
	h->deadline = cleanup_deadline;
	for (unsigned i = 0; i < count; ++i) {
		h->error = 0;
		r33_write_reg(h, registers[i].address, registers[i].width, registers[i].value);
		if (first == 0 && h->error != 0)
			first = h->error;
		if (h->io.now_ms(h->io.context) >= cleanup_deadline)
			break;
	}
	h->deadline = saved_deadline;
	h->error = original != 0 ? original : first;
	if (original != 0)
		h->failed_register = failed;
	return h->error;
}

static int
stage_packet(struct r33_hw *h, const uint8_t *bytes, size_t length)
{
	struct saved_register temporary[] = {
		{BEACON_HEAD,1,0}, {MAC_CONTROL+1,1,0}, {FIRMWARE_TX_QUEUE,1,0},
		{BEACON_VALID,1,1}
	};
	size_t sent;
	int error;
	for (unsigned i = 0; i < 3; ++i)
		temporary[i].value = r33_read_reg(h, temporary[i].address, temporary[i].width);
	if (h->error != 0)
		return h->error;
	error = r33_tx_packet(h->packet, sizeof(h->packet), bytes, length, &sent);
	if (error != 0)
		return error;
	r33_write_reg(h, BEACON_HEAD, 1, 0);
	r33_change_reg(h, BEACON_VALID, 1, 0, 1);
	r33_change_reg(h, MAC_CONTROL+1, 1, 0, 1);
	r33_change_reg(h, FIRMWARE_TX_QUEUE, 1, R33_BIT(6), 0);
	if (within_budget(h))
		h->error = h->io.send(h->io.context, h->packet, sent);
	if (h->error == 0)
		(void)r33_wait_reg(h, BEACON_VALID, 1, 1, 1, 1000);
	return restore(h, temporary, 4);
}

static int
segment_download(struct r33_hw *h, const struct r33_segment *segment, unsigned index)
{
	r33_change_reg(h, DMA_CONTROL, 4, 0, DMA_CHECK_RESET);
	for (uint32_t at = 0; at < segment->length;) {
		uint32_t amount = segment->length - at;
		uint32_t command;
		int error;
		if (amount > R33_CHUNK)
			amount = R33_CHUNK;
		error = stage_packet(h, segment->bytes + at, amount);
		if (error != 0)
			return error;
		if (r33_wait_reg(h, DMA_CONTROL, 4, DMA_OWN, 0, 1000) != 0)
			return h->error;
		command = DMA_OWN | DMA_CHECK_ENABLE | amount;
		if (at > 0)
			command |= DMA_CHECK_CONTINUE;
		r33_write_reg(h, DMA_SOURCE, 4, TX_MEMORY + R33_TXDESC);
		r33_write_reg(h, DMA_DESTINATION, 4, segment->address + at);
		r33_write_reg(h, DMA_CONTROL, 4, command);
		if (r33_wait_reg(h, DMA_CONTROL, 4, DMA_OWN, 0, 1000) != 0)
			return h->error;
		if ((r33_read_reg(h, DMA_CONTROL, 4) & DMA_BUS_ERROR) != 0) {
			h->failed_register = DMA_CONTROL;
			return EIO;
		}
		at += amount;
	}
	if ((r33_read_reg(h, DMA_CONTROL, 4) & DMA_CHECK_ERROR) != 0) {
		h->failed_register = DMA_CONTROL;
		return EILSEQ;
	}
	r33_change_reg(h, FW_CONTROL, 1, 0, index == 0 ? R33_BIT(5) | R33_BIT(6) : R33_BIT(3) | R33_BIT(4));
	return h->error;
}

int
r33_download(struct r33_hw *h, const struct r33_firmware *fw)
{
	struct saved_register saved[] = {
		{QUEUE_MAP,1,0}, {MAC_CONTROL,1,0}, {QUEUE_PAGES,1,0},
		{QUEUE_PAGES+1,1,0}, {QUEUE_PAGES+2,1,0}, {BEACON_CONTROL,1,0},
		{QUEUE_PAGES+3,1,R33_BIT(7)}
	};
	unsigned total_pages = 32768U / 128U, reserved_pages = 16, public_pages = 32;
	int error = 0;
	uint16_t failed;
	if (!h->powered || h->secure || fw == NULL)
		return ENOTSUP;
	h->firmware_ready = false;
	for (unsigned i = 0; i < 6; ++i)
		saved[i].value = r33_read_reg(h, saved[i].address, saved[i].width);
	if (h->error != 0)
		return h->error;
	r33_change_reg(h, EXT_CLOCK, 1, 0, R33_BIT(1));
	r33_change_reg(h, EXT_FUNCTION, 4, R33_BIT(6) | R33_BIT(7), R33_BIT(12) | R33_BIT(13));
	r33_change_reg(h, SYS_FUNCTION+1, 1, R33_BIT(2), 0);
	r33_write_reg(h, QUEUE_MAP, 1, 3U << 6);
	r33_write_reg(h, MAC_CONTROL, 1, R33_BIT(0) | R33_BIT(2));
	r33_write_reg(h, QUEUE_PAGES, 1, total_pages - reserved_pages - public_pages);
	r33_write_reg(h, QUEUE_PAGES+1, 1, 0);
	r33_write_reg(h, QUEUE_PAGES+2, 1, public_pages);
	r33_write_reg(h, QUEUE_PAGES+3, 1, R33_BIT(7));
	r33_change_reg(h, BEACON_CONTROL, 1, R33_BIT(3), R33_BIT(4));
	r33_change_reg(h, EXT_FUNCTION+2, 1, 1, 0);
	r33_change_reg(h, EXT_FUNCTION+2, 1, 0, 1);
	r33_write_reg(h, FW_CONTROL, 2, (r33_read_reg(h, FW_CONTROL, 2) & 0x3800) | 1);
	for (unsigned i = 0; i < 2 && h->error == 0; ++i) {
		error = segment_download(h, &fw->segment[i], i);
		if (error != 0)
			h->error = error;
	}
	(void)restore(h, saved, 7);
	if (h->error == 0) {
		r33_write_reg(h, DMA_STATUS, 4, R33_BIT(2));
		if ((r33_read_reg(h, FW_CONTROL, 2) & 0x50) != 0x50)
			h->error = EILSEQ;
		r33_change_reg(h, FW_CONTROL, 2, 1, R33_BIT(14));
		r33_change_reg(h, SYS_FUNCTION+1, 1, 0, R33_BIT(2));
		(void)r33_wait_reg(h, FW_CONTROL, 2, FW_READY, FW_READY, 1000);
	}
	if (h->error == 0) {
		h->mailbox = 0;
		h->firmware_ready = true;
		return 0;
	}
	error = h->error;
	failed = h->failed_register;
	struct saved_register disable_download = {FW_CONTROL,2,0};
	r33_budget(h, 3000);
	disable_download.value = r33_read_reg(h, FW_CONTROL, 2) & ~1U;
	if (h->error == 0)
		(void)restore(h, &disable_download, 1);
	h->error = error;
	h->failed_register = failed;
	return error;
}

int
r33_efuse_read(struct r33_hw *h)
{
	uint32_t bank = r33_read_reg(h, EFUSE_BANK, 4);
	int error;
	if (!h->powered)
		return ENODEV;
	r33_change_reg(h, EFUSE_BANK, 4, 3U << 8, 0);
	memset(h->physical, 0xff, sizeof(h->physical));
	for (unsigned at = 0; at < R33_PHYSICAL && h->error == 0; ++at) {
		uint32_t command = r33_read_reg(h, EFUSE_PORT, 4);
		command &= ~(UINT32_C(0x3ffff) | R33_BIT(31));
		command |= at << 8;
		r33_write_reg(h, EFUSE_PORT, 4, command);
		if (r33_wait_reg(h, EFUSE_PORT, 4, R33_BIT(31), R33_BIT(31), 100) != 0)
			break;
		h->physical[at] = (uint8_t)r33_read_reg(h, EFUSE_PORT, 1);
	}
	struct saved_register saved_bank = {EFUSE_BANK,4,bank};
	(void)restore(h, &saved_bank, 1);
	if (h->error != 0)
		return h->error;
	error = r33_efuse_decode(h->physical, R33_EFUSE_USABLE, h->logical, sizeof(h->logical));
	if (error == 0 && !r33_mac_valid(h->logical + 0x108))
		error = ENODEV;
	return error;
}
