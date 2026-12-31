/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2021 Realtek Corporation
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-22: Native register, RF and channel programs with bounded waits for PIE.
 */
#include <errno.h>
#include <string.h>
#include "r33.h"
#include "r33_station.h"

#define CHANNEL_TRIES 4U

static unsigned
lowest_bit(uint32_t mask)
{
	return mask != 0 ? (unsigned)__builtin_ctz(mask) : 0;
}

int
r33_condition(uint32_t condition, uint8_t cut, uint8_t package, uint8_t rfe)
{
	unsigned want_cut = (condition >> 24) & 15;
	unsigned want_package = (condition >> 12) & 15;
	unsigned want_usb = (condition >> 8) & 15;
	if (cut > 6 || package > 15)
		return -EINVAL;
	if (want_package != 0 && package == 0)
		return -ENOTSUP;
	if (want_cut != 0 && want_cut != (cut == 0 ? 15U : cut))
		return 0;
	if (want_package != 0 && want_package != package)
		return 0;
	return (want_usb == 0 || want_usb == 2) && (condition & 255) == rfe;
}

int
r33_stream_validate(unsigned type, const uint8_t *p, size_t length)
{
	bool branch = false, pending = false, otherwise = false;
	if (p == NULL || length == 0 || length % 8 != 0 ||
	    !((type >= 3 && type <= 7) || type == 15))
		return EINVAL;
	for (size_t at = 0; at < length; at += 8) {
		uint32_t address = r33_le32(p+at), value = r33_le32(p+at+4);
		if (type != 15 && (address & R33_BIT(31)) != 0) {
			unsigned operation = (address >> 28) & 3;
			if (pending)
				return EINVAL;
			switch (operation) {
			case 0:
				if (branch) return EINVAL;
				branch = pending = true;
				otherwise = false;
				break;
			case 1:
				if (!branch || otherwise) return EINVAL;
				pending = true;
				break;
			case 2:
				if (!branch || otherwise) return EINVAL;
				otherwise = true;
				break;
			case 3:
				if (!branch) return EINVAL;
				branch = false;
				otherwise = false;
				break;
			}
		} else if (type != 15 && (address & R33_BIT(30)) != 0) {
			if (!pending) return EINVAL;
			pending = false;
		} else {
			if (pending || address > 65535)
				return EINVAL;
			if (type == 6 || type == 7) {
				if (address > 255 && address != 0xffe && address != 0xffff)
					return EINVAL;
				if (value > 0xfffff)
					return EINVAL;
			}
			unsigned width = type == 3 ? 1 : 4;
			if (type != 6 && type != 7 && address + width > 65536)
				return EINVAL;
			if (type != 6 && type != 7 && address <= 0x37 && address+width > 0x30)
				return EACCES;
		}
	}
	return branch || pending ? EINVAL : 0;
}

static uint16_t
rf_address(unsigned path, unsigned address)
{
	return (uint16_t)(0x3c00U + path * 0x1000U + address * 4U);
}

static uint32_t
rf_read(struct r33_hw *h, unsigned path, unsigned address)
{
	return r33_read_reg(h, rf_address(path,address), 4) & 0xfffffU;
}

static void
masked(struct r33_hw *h, uint16_t address, unsigned width, uint32_t mask, uint32_t value)
{
	r33_change_reg(h, address, width, mask, (value << lowest_bit(mask)) & mask);
}

static void
rf_masked(struct r33_hw *h, unsigned path, unsigned address, uint32_t mask, uint32_t value)
{
	masked(h, rf_address(path,address), 4, mask, value);
	if (h->error == 0)
		h->io.delay_us(h->io.context, 1);
}

static unsigned
delay_token(unsigned type, uint32_t address)
{
	if (type == 6 || type == 7) {
		if (address == 0xffe) return 50000;
		if (address == 0xfe) return 100;
		if (address == 0xffff) return 1;
	} else if (type == 4 || type == 15) {
		switch (address) {
		case 0xfe: return 50000;
		case 0xfd: return 5000;
		case 0xfc: return 1000;
		case 0xfb: return 50;
		case 0xfa: return 5;
		case 0xf9: return 1;
		}
	}
	return 0;
}

int
r33_stream(struct r33_hw *h, unsigned type)
{
	const struct r33_section *section;
	uint32_t condition = 0;
	bool execute = true, matched = false;
	int error;
	if (!((type >= 3 && type <= 7) || type == 15))
		return EINVAL;
	section = &h->tables.section[type-1];
	error = r33_stream_validate(type, section->bytes, section->length);
	if (error != 0)
		return error;
	for (size_t at = 0; at < section->length && h->error == 0; at += 8) {
		uint32_t address = r33_le32(section->bytes+at);
		uint32_t value = r33_le32(section->bytes+at+4);
		if (type != 15 && (address & R33_BIT(31)) != 0) {
			unsigned operation = (address >> 28) & 3;
			if (operation == 3) {
				execute = true;
				matched = false;
			} else if (operation == 2) {
				execute = !matched;
				matched = true;
			} else {
				if (operation == 0) matched = false;
				condition = address;
				execute = false;
			}
			continue;
		}
		if (type != 15 && (address & R33_BIT(30)) != 0) {
			int match = r33_condition(condition, h->cut, h->package, h->rfe);
			if (match < 0) return -match;
			execute = !matched && match != 0;
			matched |= execute;
			continue;
		}
		if (!execute) continue;
		unsigned delay = delay_token(type, address);
		if (delay != 0) {
			h->io.delay_us(h->io.context, delay);
		} else if (type == 6 || type == 7) {
			rf_masked(h, type-6, address, 0xfffff, value);
			if (type == 6 && address == 0xa0 && h->error == 0) {
				h->rf_a0_expected = value;
				h->rf_a0_present = true;
			}
			if (type == 6 && address == 0xb1 && h->error == 0) {
				h->rf_b1_expected = value;
				h->rf_b1_present = true;
			}
		} else {
			r33_write_reg(h, (uint16_t)address, type == 3 ? 1 : 4, type == 3 ? value & 255U : value);
		}
	}
	return h->error;
}

int
r33_program_validate(const uint8_t *p, size_t length, uint32_t count)
{
	uint32_t groups = 0;
	if (p == NULL || count != 126 || length != count*24U)
		return EINVAL;
	for (size_t at = 0; at < length; at += 24) {
		unsigned op = p[at], group = p[at+1], width = p[at+2], path = p[at+3];
		unsigned address = r33_le16(p+at+4), select = r33_le16(p+at+6);
		uint32_t mask = r33_le32(p+at+8), value = r33_le32(p+at+12), arg = r33_le32(p+at+16);
		if (op > 7 || op == 4 || group < 1 || group > 15 || (width != 1 && width != 2 && width != 4) ||
		    path > 1 || r33_le32(p+at+20) != 0)
			return EINVAL;
		if (select != 0 && select != 7 && select != 8 && select != 34 && select != 35 && select != 36 &&
		    !(select >= 257 && select <= 270))
			return EINVAL;
		if (op != 2 && mask == 0)
			return EINVAL;
		if (op != 1 && op != 2 && address <= 0x37 && address+width > 0x30)
			return EACCES;
		if (op == 1 && (address > 255 || mask > 0xfffff || width != 4))
			return EINVAL;
		if (op == 2 && (value == 0 || value > 1000000 || address != 0 || mask != 0))
			return EINVAL;
		if (op != 1 && op != 2 && (address + width > 65536 ||
		    (width == 1 && mask > 255) || (width == 2 && mask > 65535)))
			return EINVAL;
		if (op == 3 && (arg == 0 || arg > 1000))
			return EINVAL;
		if ((op == 0 || op == 1 || op == 3) && (value & ~(mask >> lowest_bit(mask))) != 0)
			return EINVAL;
		if ((op == 5 && value > 127) || (op == 6 && value != 0) || (op == 7 && (value == 0 || value > 127)))
			return EINVAL;
		if (op != 1 && path != 0)
			return EINVAL;
		if (op != 3 && select != 7 && select != 8 && arg != 0)
			return EINVAL;
		groups |= 1U << group;
	}
	return groups == 0xfffe ? 0 : EINVAL;
}

int
r33_program(struct r33_hw *h, unsigned group, unsigned channel)
{
	const struct r33_section *section = &h->tables.section[15];
	if (section->bytes == NULL || group < 1 || group > 15)
		return EINVAL;
	for (size_t at = 0; at < section->length && h->error == 0; at += 24) {
		const uint8_t *p = section->bytes+at;
		unsigned select = r33_le16(p+6), op = p[0], width = p[2];
		uint16_t address = r33_le16(p+4);
		uint32_t mask = r33_le32(p+8), value = r33_le32(p+12), arg = r33_le32(p+16);
		if (p[1] != group) continue;
		if (select >= 257 && select <= 270 && select != channel+256) continue;
		if (select >= 34 && select <= 36 && select != h->bulk_outs+32U) continue;
		if (select == 7 || select == 8) {
			bool matches = h->rfe < 32 && (arg & (1U << h->rfe)) != 0;
			if (matches != (select == 7)) continue;
		}
		switch (op) {
		case 0:
			masked(h,address,width,mask,value);
			break;
		case 1:
			rf_masked(h,p[3],address,mask,value);
			break;
		case 2:
			h->io.delay_us(h->io.context,value);
			break;
		case 3:
			(void)r33_wait_reg(h,address,width,mask,value << lowest_bit(mask),arg);
			break;
		case 5: {
			unsigned cap = h->logical[0xb9] == 255 ? value : h->logical[0xb9];
			cap &= 127;
			masked(h,address,width,mask,cap | (cap << 7));
			break;
		}
		case 6:
			if (h->antenna_known)
				masked(h,address,width,mask,h->antenna);
			break;
		case 7: {
			uint32_t original = r33_read_reg(h,address,width);
			unsigned gain = (original & mask) >> lowest_bit(mask);
			if (gain > value)
				masked(h,address,width,mask,gain-value);
			r33_write_reg(h,address,width,original);
			break;
		}
		default:
			return ENOTSUP;
		}
	}
	return h->error;
}

int
r33_radio_setup(struct r33_hw *h)
{
	int error;
	h->radio_ready = false;
	h->rf_a0_present = false;
	h->rf_b1_present = false;
	h->rf_a0_expected = h->rf_a0_loaded = h->rf_a0_ready = h->rf_wire = 0;
	h->rf_b1_expected = h->rf_b1_loaded = 0;
	if (!h->firmware_ready || !h->powered || h->bulk_outs < 2 || h->bulk_outs > 4)
		return ENODEV;
	error = r33_program_validate(h->tables.section[15].bytes, h->tables.section[15].length,
	    h->tables.section[15].count);
	if (error != 0) return error;
	h->rfe = h->logical[0xca];
	h->package = 0;
	if (h->rfe == 255) return ENOTSUP;
	h->antenna_known = h->logical[0xc9] == 0x11 || h->logical[0xc9] == 0x22;
	h->antenna = h->logical[0xc9] == 0x22 ? 1 : 0;
	if (h->logical[0xc9] != 255 && !h->antenna_known) return ENOTSUP;
	if (h->tables.section[16].bytes != NULL && (error = r33_station_program(h,14,NULL)) != 0)
		return error;
	if ((error = r33_stream(h,3)) != 0 || (error = r33_program(h,4,0)) != 0 ||
	    (error = r33_program(h,14,0)) != 0 || (error = r33_program(h,1,0)) != 0 ||
	    (error = r33_program(h,3,0)) != 0 || (error = r33_stream(h,4)) != 0 ||
	    (error = r33_stream(h,5)) != 0 || (error = r33_program(h,10,0)) != 0 ||
	    (error = r33_stream(h,15)) != 0 || (error = r33_stream(h,6)) != 0 ||
	    (error = r33_stream(h,7)) != 0)
		return error;
	h->rf_a0_loaded = rf_read(h,0,0xa0);
	h->rf_b1_loaded = rf_read(h,0,0xb1);
	h->rf_wire = r33_read_reg(h,0x180c,4);
	if (h->error != 0) return h->error;
	if ((error = r33_program(h,2,0)) != 0 ||
	    (error = r33_program(h,3,0)) != 0 || (error = r33_program(h,15,0)) != 0 ||
	    (error = r33_program(h,4,0)) != 0)
		return error;
	for (unsigned i = 0; i < 6; ++i)
		r33_write_reg(h,(uint16_t)(0x610+i),1,h->logical[0x108+i]);
	h->rf_a0_ready = rf_read(h,0,0xa0);
	h->radio_ready = h->error == 0;
	return h->error;
}

int
r33_radio_channel(struct r33_hw *h, uint16_t frequency, unsigned width)
{
	unsigned channel;
	int error;
	struct r33_channel_diagnostic *d = &h->channel;
	memset(d,0,sizeof(*d));
	d->frequency = frequency;
	if (!h->radio_ready || width != 20)
		return ENOTSUP;
	if (frequency == 2484) channel = 14;
	else if (frequency >= 2412 && frequency <= 2472 && (frequency-2412)%5 == 0)
		channel = 1 + (frequency-2412)/5;
	else return ENOTSUP;
	d->phase = 1;
	d->initial_mode = r33_read_reg(h,0x1800,4);
	d->initial_c5 = rf_read(h,0,0xc5);
	d->initial_a0 = rf_read(h,0,0xa0);
	error = r33_program(h,9,channel);
	if (error == 0) error = r33_program(h,3,channel);
	if (error == 0) error = r33_program(h,13,channel);
	if (error == 0) error = r33_program(h,5,channel);
	if (error == 0) error = r33_program(h,6,channel);
	if (error != 0) { d->error = error; return error; }
	d->prepared_mode = r33_read_reg(h,0x1800,4);
	d->prepared_a0 = rf_read(h,0,0xa0);
	d->original18 = rf_read(h,0,0x18);
	uint32_t final = (d->original18 & ~UINT32_C(0x30fff)) | channel | R33_BIT(11) | R33_BIT(10);
	d->expected18 = final;
	d->phase = 2;
	bool ready = false;
	for (unsigned retry = 0; retry < CHANNEL_TRIES && h->error == 0; ++retry) {
		d->attempts = (uint8_t)(retry+1);
		rf_masked(h,0,0x18,0xfffff,final);
		rf_masked(h,1,0x18,0xfffff,final);
		error = r33_program(h,8,channel);
		if (error != 0) { d->error = error; return error; }
		d->last_c5 = rf_read(h,0,0xc5);
		if (h->error == 0 && (d->last_c5 & R33_BIT(15)) != 0) { ready = true; break; }
	}
	if (h->error != 0) { d->error = h->error; return h->error; }
	if (!ready) { h->failed_register = rf_address(0,0xc5); d->error = ETIMEDOUT; return ETIMEDOUT; }
	d->phase = 3;
	uint32_t rf19 = rf_read(h,0,0x19);
	rf_masked(h,1,0x19,0xfffff,rf19);
	if ((error = r33_program(h,7,channel)) != 0) { d->error = error; return error; }
	if (h->tables.section[16].bytes != NULL && (error = r33_station_program(h,2,NULL)) != 0)
		{ d->error = error; return error; }
	if ((error = r33_program(h,3,channel)) != 0 || (error = r33_program(h,13,channel)) != 0)
		{ d->error = error; return error; }
	h->frequency = frequency;
	d->phase = 4;
	return h->error;
}

void
r33_radio_snapshot(struct r33_hw *h)
{
	int error = h->error;
	uint16_t reg = h->failed_register;
	uint64_t deadline = h->deadline;
	r33_budget(h,100);
	h->channel.a18 = rf_read(h,0,0x18);
	h->channel.b18 = rf_read(h,1,0x18);
	h->channel.rf0 = rf_read(h,0,0);
	h->channel.rf5 = rf_read(h,0,5);
	h->channel.a0 = rf_read(h,0,0xa0);
	h->channel.dd = rf_read(h,0,0xdd);
	h->channel.mode = r33_read_reg(h,0x1800,4);
	h->channel.wire = r33_read_reg(h,0x180c,4);
	h->channel.enable = r33_read_reg(h,0x1c3c,4);
	h->channel.clock = r33_read_reg(h,0x1c24,4);
	h->channel.reset = r33_read_reg(h,0x1c64,4);
	h->channel.sys = r33_read_reg(h,2,1);
	h->channel.rf_control_a = r33_read_reg(h,0x1f,1);
	h->channel.rf_control_b = r33_read_reg(h,0x77,1);
	h->channel.read_error = h->error;
	h->error = error;
	h->failed_register = reg;
	h->deadline = deadline;
}

int
r33_radio_rx(struct r33_hw *h, bool on)
{
	if (!h->radio_ready) return ENODEV;
	return r33_program(h,on ? 12 : 11,0);
}
