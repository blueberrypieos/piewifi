/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (c) 2021 Jernej Skrabec <jernej.skrabec@gmail.com>
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-22: Native table, firmware and transmit packet validation for PIE.
 */
#include <errno.h>
#include <string.h>
#include "r33.h"
#include "r33_station.h"

static bool
all_zero(const uint8_t *p, size_t n)
{
	while (n != 0)
		if (p[--n] != 0)
			return false;
	return true;
}

static int
payload_valid(unsigned kind, const uint8_t *p, size_t size, uint32_t count)
{
	if (kind <= 2) {
		for (size_t at = 0; at < size; at += 8) {
			unsigned addr = r33_le16(p + at), op = p[at + 3];
			if (p[at+2] == 0 || op > 3 || p[at+6] != 0 || p[at+7] != 0)
				return EINVAL;
			if (op == 3 && (p[at+5] > 1 || addr > 1000))
				return EINVAL;
			if (op != 3 && addr >= 0x30 && addr <= 0x37)
				return EACCES;
			if ((op == 1 || op == 2) && p[at+4] == 0)
				return EINVAL;
		}
	} else if (kind == 10 || kind == 11) {
		for (size_t at = 0; at < size; at += 6)
			if (p[at] >= 10 || p[at+1] >= 2 || p[at+2] >= 2 || p[at+3] >= 3 ||
			    p[at+4] == 0 || p[at+4] > 196)
				return EINVAL;
	} else if (kind >= 12 && kind <= 14) {
		size_t at = 0;
		for (unsigned i = 0; i < count; ++i) {
			unsigned rows = kind != 14 && i < 4 ? 3 : 1;
			if (size - at < 4 || r33_le16(p+at) != i || p[at+2] != rows || p[at+3] != 30)
				return EINVAL;
			if (size - at - 4 < rows * 30)
				return EINVAL;
			at += 4 + rows * 30;
		}
		if (at != size)
			return EINVAL;
	}
	return 0;
}

int
r33_tables_parse(const uint8_t *bytes, size_t size, struct r33_tables *out)
{
	static const uint16_t counts[15] =
	    {25,29,18,1040,1724,85,42,14,14,1180,1180,12,12,2,1149};
	static const uint8_t stride[15] = {8,8,8,8,8,8,8,24,24,6,6,0,0,0,8};
	struct r33_tables parsed;
	uint8_t digest[32];
	size_t at = 64;
	unsigned sections, version;
	if (out == NULL)
		return EINVAL;
	memset(out, 0, sizeof(*out));
	if (bytes == NULL || size < 64 || size > R33_TABLE_MAX)
		return EINVAL;
	version = r33_le16(bytes+8);
	sections = version == 3 ? 19 : version == 2 ? 16 : 15;
	if (memcmp(bytes, "R33BTBL\0", 8) != 0 || version < 1 || version > 3 ||
	    r33_le16(bytes+10) != 64 || r33_le32(bytes+12) != size ||
	    r33_le32(bytes+16) != sections || !all_zero(bytes+20,4) || !all_zero(bytes+56,8))
		return EINVAL;
	r33_sha256(bytes, size, 24, 32, digest);
	if (memcmp(digest, bytes+24, sizeof(digest)) != 0)
		return EACCES;
	memset(&parsed, 0, sizeof(parsed));
	for (unsigned i = 0; i < sections; ++i) {
		const uint8_t *header;
		uint32_t length;
		int error;
		if (size - at < 32)
			return EINVAL;
		header = bytes + at;
		length = r33_le32(header+8);
		unsigned count = r33_le32(header+4);
		unsigned unit = i >= 15 ? (i == 17 || i == 18 ? 4 : 24) : stride[i];
		unsigned expected = i < 15 ? counts[i] : i == 15 ? 126 : i == 17 ? 2032 : count;
		if (r33_le16(header) != i+1 || r33_le16(header+2) != (i == 16 ? 4 : i == 15 ? 3 : 1) ||
		    count != expected || count == 0 || (i >= 15 && i != 17 && count > 512) ||
		    r33_le32(header+12) != unit || !all_zero(header+20,12)) return EINVAL;
		at += 32;
		if (length > size-at || (unit != 0 && length != count*unit)) return EINVAL;
		if (r33_crc32(bytes+at,length) != r33_le32(header+16)) return EACCES;
		if (i == 15) error = r33_program_validate(bytes+at,length,count);
		else if (i == 16) error = r33_station_program_validate(bytes+at,length,count);
		else if (i == 17 || i == 18) {
			error = 0;
			unsigned prior = 0;
			for (size_t offset = 0; offset < length; offset += 4) {
				const uint8_t *row = bytes+at+offset;
				unsigned address = r33_le16(row+2), code = (unsigned)row[0]*256+row[1];
				if (i == 17) {
					if (row[0] > 15 || (row[1] != 1 && row[1] != 2 && row[1] != 4) ||
					    (row[0] >= 14 ? (address > 255 || row[1] != 4) :
					    (address+row[1] > 65536 || address == 0x670 || address == 0x674 || address == 0x678))) error = EINVAL;
				} else if ((offset != 0 && code <= prior) || (row[2] > 9 && row[2] != 255) || row[3] != 0 ||
				    (row[0] != 0 && (row[0] < 'A' || row[0] > 'Z' || row[1] < 'A' || row[1] > 'Z'))) error = EINVAL;
				prior = code;
			}
		} else error = payload_valid(i+1,bytes+at,length,count);
		if (error == 0 && ((i >= 2 && i <= 6) || i == 14))
			error = r33_stream_validate(i+1, bytes+at, length);
		if (error != 0)
			return error;
		parsed.section[i].bytes = bytes + at;
		parsed.section[i].length = length;
		parsed.section[i].count = count;
		at += length;
	}
	if (at != size)
		return EINVAL;
	*out = parsed;
	return 0;
}

int
r33_firmware_parse(const uint8_t *bytes, size_t size, struct r33_firmware *out)
{
	struct r33_firmware parsed;
	uint32_t dmem, imem;
	if (out == NULL)
		return EINVAL;
	memset(out, 0, sizeof(*out));
	if (bytes == NULL || size < 80 || size > R33_FW_MAX)
		return EINVAL;
	if (r33_le16(bytes) != 0x8723 || bytes[2] != 0 || bytes[3] != 0 ||
	    bytes[0x18] != 8 || r33_le16(bytes+0x1c) != 15 || r33_le32(bytes+0x34) != 0)
		return EINVAL;
	dmem = r33_le32(bytes+0x24);
	imem = r33_le32(bytes+0x30);
	if (dmem == 0 || imem == 0 || (dmem & 1) != 0 || (imem & 1) != 0 ||
	    dmem > size - 80 || imem != size - 80 - dmem)
		return EINVAL;
	if (r33_le32(bytes+0x20) != UINT32_C(0x14200000) ||
	    r33_le32(bytes+0x3c) != UINT32_C(0x14040000) ||
	    r33_le32(bytes+0x38) != UINT32_C(0x14100000))
		return EINVAL;
	memset(&parsed, 0, sizeof(parsed));
	parsed.version = r33_le16(bytes+4);
	parsed.subversion = bytes[6];
	parsed.subindex = bytes[7];
	parsed.segment[0].bytes = bytes + 64;
	parsed.segment[0].address = r33_le32(bytes+0x20);
	parsed.segment[0].length = dmem + 8;
	parsed.segment[1].bytes = bytes + 72 + dmem;
	parsed.segment[1].address = r33_le32(bytes+0x3c);
	parsed.segment[1].length = imem + 8;
	*out = parsed;
	return 0;
}

int
r33_firmware_validate(const uint8_t *bytes, size_t size, uint8_t cut, struct r33_firmware *out)
{
	static const char normal[] = "36dd8c9f2e14e8daf0b75b95b442fc1e4c7e9833f6a2a3a7bf2cb6d46576af0c";
	static const char ccut[] = "baa79502019b0839e90b68a1674065a71268d6ea68fdb858940a437d913c59cc";
	static const char hex[] = "0123456789abcdef";
	uint8_t digest[32];
	const char *expected = cut == 2 ? ccut : normal;
	int error = r33_firmware_parse(bytes, size, out);
	if (error != 0)
		return error;
	if (cut > 6 || size != (cut == 2 ? 127064U : 126664U))
		goto bad;
	r33_sha256(bytes, size, 0, 0, digest);
	for (unsigned i = 0; i < 32; ++i)
		if (hex[digest[i] >> 4] != expected[2*i] || hex[digest[i] & 15] != expected[2*i+1])
			goto bad;
	return 0;
bad:
	memset(out, 0, sizeof(*out));
	return EACCES;
}

int
r33_tx_checksum(uint8_t *descriptor, size_t size)
{
	uint16_t value = UINT16_MAX;
	if (descriptor == NULL || size != R33_TXDESC)
		return EINVAL;
	r33_store16(descriptor+28, 0);
	for (size_t at = 0; at < 32; at += 2)
		value ^= r33_le16(descriptor+at);
	r33_store16(descriptor+28, value);
	return 0;
}

int
r33_tx_packet(uint8_t *packet, size_t capacity, const uint8_t *payload, size_t len, size_t *sent)
{
	size_t wire_payload = len;
	if (packet == NULL || payload == NULL || sent == NULL || len == 0 || len > R33_CHUNK)
		return EINVAL;
	if ((wire_payload + R33_TXDESC) % 512 == 0)
		++wire_payload;
	if (capacity < R33_TXDESC + wire_payload)
		return EMSGSIZE;
	memset(packet, 0, R33_TXDESC + wire_payload);
	r33_store32(packet, (uint32_t)wire_payload | (R33_TXDESC << 16) | R33_BIT(26) | R33_BIT(27));
	r33_store32(packet+4, 16U << 8);
	memcpy(packet+R33_TXDESC, payload, len);
	*sent = R33_TXDESC + wire_payload;
	return r33_tx_checksum(packet, R33_TXDESC);
}

int
r33_mac_valid(const uint8_t *mac)
{
	unsigned combined = 0;
	if (mac == NULL || (mac[0] & 1) != 0)
		return 0;
	for (unsigned i = 0; i < 6; ++i)
		combined |= mac[i];
	return combined != 0;
}
