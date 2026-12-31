/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include "r33_station.h"

int
r33_station_program_validate(const uint8_t *bytes,size_t length,uint32_t count)
{
	uint32_t groups = 0, constants = 0;
	if (bytes == NULL || count == 0 || count > 512 || length != count*24U) return EINVAL;
	for (size_t at = 0; at < length; at += 24) {
		const uint8_t *p = bytes+at;
		unsigned op = p[0],group = p[1],width = p[2],path = p[3];
		unsigned address = r33_le16(p+4),select = r33_le16(p+6);
		uint32_t mask = r33_le32(p+8),value = r33_le32(p+12),arg = r33_le32(p+16);
		if (!(op <= 3 || (op >= 8 && op <= 12)) || group > 14 ||
		    (width != 1 && width != 2 && width != 4) || path > 1 || select > 2 ||
		    r33_le32(p+20) != 0 || (select == 0 ? arg != 0 : arg == 0)) return EINVAL;
		if (op == 9) {
			if (group != 0 || address >= 7 || mask != 0 || select != 0 ||
			    (constants & (1U << address)) != 0) return EINVAL;
			constants |= 1U << address;
			continue;
		}
		if (group == 0 || mask == 0) return EINVAL;
		if (op == 1 || op == 12) {
			if (address > 255 || width != 4 || mask > 0xfffff) return EINVAL;
		} else {
			if (address+width > 65536 || path != 0 ||
			    (width == 1 && mask > 255) || (width == 2 && mask > 65535)) return EINVAL;
			if (address <= 0x37 && address+width > 0x30) return EACCES;
		}
		if (op >= 8 && value >= R33_PARAMETERS) return EINVAL;
		if ((op == 0 || op == 1 || op == 3) &&
		    (value & ~(mask >> __builtin_ctz(mask))) != 0) return EINVAL;
		if (op == 2 || op == 3) return ENOTSUP;
		groups |= 1U << group;
	}
	return groups == 0x7ffe && constants == 127 ? 0 : EINVAL;
}

int
r33_station_constant(const struct r33_hw *h,unsigned key,int32_t *out)
{
	const struct r33_section *s = &h->tables.section[16];
	if (s->bytes == NULL || out == NULL || key >= 7) return EINVAL;
	for (size_t at = 0; at < s->length; at += 24)
		if (s->bytes[at] == 9 && r33_le16(s->bytes+at+4) == key) {
			*out = (int32_t)r33_le32(s->bytes+at+12);
			return 0;
		}
	return EINVAL;
}

int
r33_station_program(struct r33_hw *h,unsigned group,uint32_t params[R33_PARAMETERS])
{
	const struct r33_section *s = &h->tables.section[16];
	if (s->bytes == NULL || group == 0 || group > 14) return EINVAL;
	for (size_t at = 0; at < s->length && h->error == 0; at += 24) {
		const uint8_t *p = s->bytes+at;
		unsigned op = p[0],width = p[2],address = r33_le16(p+4),select = r33_le16(p+6);
		uint32_t mask = r33_le32(p+8),value = r33_le32(p+12),arg = r33_le32(p+16);
		if (p[1] != group) continue;
		if (select != 0) {
			bool match = h->rfe < 32 && (arg & (1U << h->rfe)) != 0;
			if (match != (select == 1)) continue;
		}
		if (op == 1 || op == 12) address = 0x3c00U+p[3]*0x1000U+address*4U;
		if (op >= 8 && op != 9) {
			if (params == NULL || value >= R33_PARAMETERS) return EINVAL;
			if (op == 10) { params[value] = r33_read_reg(h,(uint16_t)address,width); continue; }
			value = params[value];
		}
		if (op == 11) r33_write_reg(h,(uint16_t)address,width,value);
		else r33_change_reg(h,(uint16_t)address,width,mask,(value << __builtin_ctz(mask)) & mask);
		if ((op == 1 || op == 12) && h->error == 0) h->io.delay_us(h->io.context,1);
	}
	return h->error;
}
