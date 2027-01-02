/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (c) 2021 Jernej Skrabec <jernej.skrabec@gmail.com>
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-11-24: Native PIE firmware, efuse and packet format validation with receive aggregate parsing.
 * Modified 2026-12-06: Encode station rate commands, select legacy rate masks and parse rate reports for PIE.
 * Modified 2026-12-06: Support HT20 station masks and short guard interval reports for PIE.
 * Modified 2026-12-06: Encode bounded A-MPDU aggregation with software sequence numbers for PIE.
 * Modified 2026-12-06: Deliver BlockAck Request frames to the PIE reorder buffer.
 * Modified 2026-12-07: Require a Block Ack window of at least four frames for aggregation.
 * Modified 2026-12-31: Pass on that a frame has an ICV error.
 * Modified 2027-01-01: Tell a frame without a measured signal from a weak one.
 */
#include <errno.h>
#include <string.h>
#include "rtw88.h"
#include "rtw88_registers.h"

static const uint8_t legacy_rates[] = {2,4,11,22,12,18,24,36,48,72,96,108};

uint8_t
rtw88_legacy_rate(uint8_t descriptor_rate)
{
	return descriptor_rate < sizeof(legacy_rates) ? legacy_rates[descriptor_rate] : 0;
}

int
rtw88_legacy_ra(uint16_t freq, const uint8_t *rates, size_t count,
    uint8_t *rate_id, uint32_t *rate_mask)
{
	uint32_t mask = 0;
	size_t at, rate;
	if (rates == NULL || rate_id == NULL || rate_mask == NULL || count == 0 || count > 32)
		return EOPNOTSUPP;
	for (at = 0; at < count; at++)
		for (rate = freq > 5000 ? 4 : 0; rate < sizeof(legacy_rates); rate++)
			if ((rates[at] & 0x7f) == legacy_rates[rate])
				mask |= BIT(rate);
	if (mask == 0)
		return EOPNOTSUPP;
	*rate_mask = mask;
	*rate_id = (mask & 0xff0) == 0 ? RTW88_RATEID_B :
	    (mask & 0xf) == 0 ? RTW88_RATEID_G : RTW88_RATEID_BG;
	return 0;
}

void
rtw88_ht_ra(uint16_t freq, uint8_t mcs, uint8_t *rate_id, uint32_t *rate_mask)
{
	*rate_mask = (*rate_mask & (freq > 5000 ? 0x30 : 0x15)) | ((uint32_t)mcs << 12);
	*rate_id = freq > 5000 ? RTW88_RATEID_GN_1SS : RTW88_RATEID_BGN20_1SS;
}

void
rtw88_media_status_encode(uint8_t command[RTW88_H2C_COMMAND],
    uint8_t mac_id, bool connected)
{
	memset(command, 0, RTW88_H2C_COMMAND);
	command[0] = H2C_CMD_MEDIA_STATUS_RPT;
	command[1] = connected ? 1 : 0;
	command[2] = mac_id;
}

void
rtw88_ra_info_encode(uint8_t command[RTW88_H2C_COMMAND],
    uint8_t mac_id, uint8_t rate_id, uint32_t rate_mask, bool short_gi)
{
	memset(command, 0, RTW88_H2C_COMMAND);
	command[0] = H2C_CMD_RA_INFO;
	command[1] = mac_id;
	command[2] = (rate_id & 0x1f) | BIT(5) | (short_gi ? BIT(7) : 0);
	command[3] = BIT(6);
	rtw88_put32(command + 4, rate_mask);
}

int
rtw88_decode_efuse(const uint8_t *physical, size_t physical_len,
    uint8_t *logical, size_t logical_len)
{
	size_t at = 0, word, offset, block;
	uint8_t a, b, enabled;
	if (physical == NULL || logical == NULL || physical_len == 0)
		return EINVAL;
	memset(logical, 0xff, logical_len);
	while (at < physical_len) {
		a = physical[at++];
		if (a == 0xff)
			return 0;
		if ((a & 0x1f) == 0x0f) {
			if (at == physical_len)
				return EINVAL;
			b = physical[at++];
			if (b == 0xff)
				return 0;
			block = ((b & 0xf0) >> 1) | ((a >> 5) & 7);
			enabled = b & 15;
		} else {
			block = a >> 4;
			enabled = a & 15;
		}
		for (word = 0; word < 4; word++) {
			if ((enabled & (1U << word)) != 0)
				continue;
			offset = block * 8 + word * 2;
			if (physical_len - at < 2 || offset >= logical_len || logical_len - offset < 2)
				return EINVAL;
			logical[offset] = physical[at++];
			logical[offset + 1] = physical[at++];
		}
	}
	return 0;
}

int
rtw88_parse_firmware(const uint8_t *buf, size_t len, struct rtw88_firmware *fw)
{
	struct rtw88_firmware parsed;
	uint32_t sizes[3], addresses[3];
	size_t offset = FW_HDR_SIZE, i;
	if (buf == NULL || fw == NULL || len < FW_HDR_SIZE)
		return EINVAL;
	memset(&parsed, 0, sizeof(parsed));
	sizes[0] = rtw88_get32(buf + 0x24);
	sizes[1] = rtw88_get32(buf + 0x30);
	sizes[2] = (buf[0x18] & BIT(4)) != 0 ? rtw88_get32(buf + 0x34) : 0;
	addresses[0] = rtw88_get32(buf + 0x20) & ~BIT(31);
	addresses[1] = rtw88_get32(buf + 0x3c) & ~BIT(31);
	addresses[2] = rtw88_get32(buf + 0x38) & ~BIT(31);
	for (i = 0; i < 3; i++) {
		size_t size;
		if (i == 2 && sizes[i] == 0)
			continue;
		size = (size_t)sizes[i] + FW_HDR_CHKSUM_SIZE;
		if (size < sizes[i] || size > len - offset || addresses[i] > UINT32_MAX - size)
			return EINVAL;
		parsed.segment[parsed.count].data = buf + offset;
		parsed.segment[parsed.count].destination = addresses[i];
		parsed.segment[parsed.count].size = size;
		parsed.count++;
		offset += size;
	}
	if (offset != len || parsed.count < 2)
		return EINVAL;
	parsed.version = rtw88_get16(buf + 4);
	parsed.subversion = buf[6];
	*fw = parsed;
	return 0;
}

int
rtw88_tx_descriptor(uint8_t *dst, size_t capacity, const uint8_t *frame,
    size_t len, const struct rtw88_tx_packet *tx)
{
	uint16_t check = 0;
	uint32_t word, max_agg;
	size_t i;
	if (dst == NULL || tx == NULL || len == 0 || len > UINT16_MAX ||
	    capacity < RTW88_TXDESC || (!tx->raw && (frame == NULL || len < 24)))
		return EINVAL;
	if (tx->ampdu && (tx->raw || tx->h2c || tx->report || !tx->rate_adapt ||
	    tx->no_ack || tx->ampdu_window < 4 || tx->ampdu_window > 64 ||
	    (tx->ampdu_params & ~0x1f) != 0 || len < 26 || frame[0] != 0x88 ||
	    (frame[4] & 1) != 0))
		return EINVAL;
	memset(dst, 0, RTW88_TXDESC);
	word = (uint32_t)len;
	if (!tx->h2c)
		word |= (RTW88_TXDESC << 16) | BIT(26);
	if (!tx->raw && (frame[4] & 1) != 0)
		word |= BIT(24);
	rtw88_put32(dst, word);
	word = (uint32_t)tx->qsel << 8 |
	    rtw88_field(tx->rate_id, RTW_TX_DESC_W1_RATE_ID);
	if (tx->hardware_key)
		word |= 3 << 22;
	rtw88_put32(dst + 4, word);
	word = tx->report ? BIT(19) : 0;
	if (tx->ampdu)
		word |= RTW_TX_DESC_W2_AGG_EN |
		    rtw88_field((tx->ampdu_params >> 2) & 7, RTW_TX_DESC_W2_AMPDU_DEN);
	rtw88_put32(dst + 8, word);
	word = tx->h2c || tx->rate_adapt ? 0 : BIT(8) | BIT(10);
	if (tx->ampdu) {
		max_agg = (4U << (tx->ampdu_params & 3)) - 1;
		if (max_agg > tx->ampdu_window / 2U - 1)
			max_agg = tx->ampdu_window / 2U - 1;
		word |= rtw88_field(max_agg, RTW_TX_DESC_W3_MAX_AGG_NUM);
	}
	if (!tx->h2c && tx->protection)
		word |= BIT(12);
	rtw88_put32(dst + 12, word);
	rtw88_put32(dst + 16, tx->rate | (tx->protection ? (uint32_t)tx->rts_rate << 24 : 0));
	rtw88_put32(dst + 24, tx->report_id);
	if (!tx->raw)
		rtw88_put32(dst + 36, (uint32_t)(rtw88_get16(frame + 22) >> 4) << 12);
	for (i = 0; i < 32; i += 2)
		check ^= rtw88_get16(dst + i);
	rtw88_put16(dst + 28, check);
	return 0;
}

static int8_t
rx_signal(const uint8_t *phy, size_t len, uint8_t rfe)
{
	static const int8_t gain0[] = {22, 8, -6, -22, -31, -40, -46, -52};
	static const int8_t gain1[] = {10, 6, 2, -2, -6, -10, -14, -17, -20, -24, -28, -31, -34, -37, -40, -44};
	int strength;
	if (len < 16)
		return 0;
	if ((phy[0] & 15) == 0) {
		unsigned int lna = ((phy[13] >> 5) & 7) | ((phy[14] >> 4) & 8);
		if (rfe == 0 && lna >= sizeof(gain0))
			return 0;
		strength = (rfe == 0 ? gain0[lna] : gain1[lna]) - 2 * (phy[13] & 31);
	} else if ((phy[0] & 15) == 1) {
		strength = (phy[1] & 0x7f) - 110;
	} else {
		return 0;
	}
	if (strength < -127)
		strength = -127;
	if (strength > -1)
		strength = -1;
	return (int8_t)strength;
}

int
rtw88_rx_parse(const uint8_t *buf, size_t len, uint16_t freq, uint8_t rfe,
    int (*input)(void *, const struct rtw88_rx_packet *), void *arg)
{
	size_t at = 0;
	if (buf == NULL || input == NULL)
		return EINVAL;
	while (at < len) {
		struct rtw88_rx_packet packet;
		uint32_t w0, w2;
		size_t payload, info, shift, size, rounded;
		int error;
		if (len - at < RTW88_RXDESC)
			return EINVAL;
		w0 = rtw88_get32(buf + at);
		w2 = rtw88_get32(buf + at + 8);
		payload = w0 & 0x3fff;
		info = ((w0 >> 16) & 15) * 8;
		shift = (w0 >> 24) & 3;
		size = RTW88_RXDESC + info + shift;
		if (payload == 0 || payload > len - at || size > len - at - payload)
			return EINVAL;
		memset(&packet, 0, sizeof(packet));
		packet.c2h = (w2 & BIT(28)) != 0;
		packet.len = payload;
		packet.data = buf + at + size;
		packet.freq = freq;
		packet.timestamp = rtw88_get32(buf + at + 20);
		packet.rssi = (w0 & BIT(26)) != 0 ? rx_signal(buf + at + RTW88_RXDESC + shift, info, rfe) : 0;
		packet.decrypted = (w0 & BIT(27)) == 0 && ((w0 >> 20) & 7) == 4;
		packet.icv_error = (w0 & BIT(15)) != 0;
		if (packet.c2h || ((w0 & BIT(14)) == 0 && payload <= RTW88_MAX_FRAME &&
		    (payload >= 24 || (payload >= 20 && packet.data[0] == 0x84)))) {
			error = input(arg, &packet);
			if (error != 0)
				return error;
		}
		size += payload;
		rounded = (size + 7) & ~(size_t)7;
		if (rounded >= len - at)
			return 0;
		at += rounded;
	}
	return 0;
}

int
rtw88_tx_report(const uint8_t *data, size_t len, uint8_t *sequence, bool *acked)
{
	if (data == NULL || sequence == NULL || acked == NULL)
		return EINVAL;
	if (len >= 2 && data[0] == 0xff) {
		if (len < 12 || data[2] != 0x0f)
			return ENOENT;
		*sequence = data[10] & 0xfc;
		*acked = (data[11] & 0xc0) == 0;
		return 0;
	}
	if (len < 9 || data[0] != 0x03)
		return ENOENT;
	*sequence = data[8] & 0xfc;
	*acked = (data[2] & 0xc0) == 0;
	return 0;
}

int
rtw88_ra_report(const uint8_t *data, size_t len, uint8_t *mac_id,
    uint8_t *descriptor_rate, bool *short_gi)
{
	uint8_t rate;
	if (data == NULL || mac_id == NULL || descriptor_rate == NULL || short_gi == NULL)
		return EINVAL;
	if (len == 0 || data[0] != 0x0c)
		return ENOENT;
	if (len < 9)
		return EINVAL;
	rate = data[2] & 0x7f;
	if (rate > RTW88_RATE_MCS7)
		return EOPNOTSUPP;
	*mac_id = data[3];
	*descriptor_rate = rate;
	*short_gi = (data[2] & BIT(7)) != 0;
	return 0;
}
