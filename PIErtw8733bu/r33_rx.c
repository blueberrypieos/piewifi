/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (c) 2021 Jernej Skrabec <jernej.skrabec@gmail.com>
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-22: Native USB receive aggregates, signal readings and channel epochs for PIE.
 */
#include <errno.h>
#include <string.h>
#include "r33_rx.h"

static int
signal_dbm(const uint8_t *phy, size_t length, unsigned rate, int8_t *out)
{
	int value;
	if (length < 28)
		return EINVAL;
	if (rate <= 3) {
		unsigned fixed = (((unsigned)phy[3] >> 3) & 7) * 32 + (phy[11] >> 3);
		value = fixed >= 128 ? (int)fixed-256 : (int)fixed;
	} else {
		unsigned page = phy[0] & 15;
		if (page < 1 || page > 5 || phy[1] > 127)
			return EINVAL;
		value = (int)phy[1] - 110;
	}
	if (value > 0) value = 0;
	if (value < -127) value = -127;
	*out = (int8_t)value;
	return 0;
}

static bool
frequency_valid(uint16_t freq)
{
	return freq == 2484 || (freq >= 2412 && freq <= 2472 && (freq-2412)%5 == 0);
}

static int
parse(const uint8_t *bytes,size_t length,uint16_t freq,struct r33_rx_stats *stats,
    int (*deliver)(void *,const struct r33_rx_frame *),
    int (*event_input)(void *,const uint8_t *,size_t),void *context,bool station,bool timed,uint32_t since)
{
	size_t at = 0;
	if (stats == NULL)
		return EINVAL;
	++stats->buffers; stats->bytes += length;
	if (bytes == NULL || deliver == NULL || (!frequency_valid(freq) && !(station && freq == 0)) || length == 0 || length > R33_RX_BLOCK)
		goto malformed;
	while (at < length) {
		if (length-at < 24)
			goto malformed;
		uint32_t w0 = r33_le32(bytes+at), w2 = r33_le32(bytes+at+8);
		++stats->descriptors;
		size_t payload = w0 & 0x3fff;
		size_t info = ((w0 >> 16) & 15) * 8;
		size_t shift = (w0 >> 24) & 3;
		size_t prefix = 24 + info + shift;
		if (payload == 0 || prefix > length-at || payload > length-at-prefix)
			goto malformed;
		size_t total = prefix + payload;
		bool event = (w2 & R33_BIT(28)) != 0;
		if (!event && payload >= 24 && payload <= R33_RX_FRAME && (w0 & (R33_BIT(14)|R33_BIT(15))) == 0) {
			uint8_t subtype = bytes[at+prefix];
			if (subtype == 0xb0) ++stats->auth;
			if (subtype == 0x10 || subtype == 0x30) ++stats->assoc;
		}
		if (event) {
			++stats->c2h;
			if (event_input == NULL || event_input(context,bytes+at+prefix,payload) != 0) ++stats->unknown_c2h;
		} else if ((w0 & (R33_BIT(14) | R33_BIT(15))) != 0) {
			++stats->crc_errors;
			if ((w0 & R33_BIT(15)) != 0) ++stats->icv_errors;
		} else if ((w0 & (R33_BIT(28) | R33_BIT(30))) != 0) {
			++stats->discarded; ++stats->descriptor_drops;
		} else if (payload < (station ? 24U : 36U) || payload > R33_RX_FRAME) {
			++stats->discarded; ++stats->length_drops;
		} else if (freq == 0 || (timed && (uint32_t)(r33_le32(bytes+at+20)-since) >= UINT32_C(0x80000000))) {
			++stats->discarded;
			++stats->frequency_drops;
			if (freq != 0) ++stats->clock_drops;
		} else {
			const uint8_t *frame = bytes + at + prefix;
			if ((!station && ((frame[0] != 0x80 && frame[0] != 0x50) || (frame[1] & 0x40) != 0)) ||
			    (station && ((frame[0] & 3) != 0 || ((frame[0] & 12) != 0 && (frame[0] & 12) != 8)))) {
				++stats->discarded;
				++stats->type_drops;
			} else {
				struct r33_rx_frame packet;
				unsigned rate = r33_le32(bytes+at+12) & 127;
				packet.data = frame;
				packet.length = payload;
				packet.frequency = freq;
				packet.timestamp = r33_le32(bytes+at+20);
				packet.decrypted = ((w0 >> 20)&7) == 4 && (w0 & R33_BIT(27)) == 0;
				if ((w0 & R33_BIT(26)) == 0) {
					++stats->phy_errors; ++stats->phy_missing;
				} else if (signal_dbm(bytes+at+24,info,rate,&packet.rssi) != 0 ||
				    (freq == 2484 && rate > 3)) {
					++stats->phy_errors;
					++stats->phy_invalid;
				} else if (deliver(context,&packet) == 0) {
					++stats->frames;
					if (timed) ++stats->clock_frames;
				} else {
					++stats->discarded;
					++stats->delivery_drops;
				}
			}
		}
		if (total == length-at)
			return 0;
		size_t aligned = (total+7) & ~(size_t)7;
		if (aligned > length-at)
			goto malformed;
		at += aligned;
	}
	return 0;
malformed:
	++stats->malformed;
	return EINVAL;
}

int
r33_rx_parse(const uint8_t *bytes,size_t length,uint16_t freq,struct r33_rx_stats *stats,
    int (*deliver)(void *,const struct r33_rx_frame *),void *context)
{
	return parse(bytes,length,freq,stats,deliver,NULL,context,false,false,0);
}

int
r33_rx_parse_full(const uint8_t *bytes,size_t length,uint16_t freq,struct r33_rx_stats *stats,
    int (*deliver)(void *,const struct r33_rx_frame *),
    int (*event_input)(void *,const uint8_t *,size_t),void *context)
{
	return parse(bytes,length,freq,stats,deliver,event_input,context,true,false,0);
}

int
r33_rx_parse_since(const uint8_t *bytes,size_t length,uint16_t freq,uint32_t since,struct r33_rx_stats *stats,
    int (*deliver)(void *,const struct r33_rx_frame *),
    int (*event_input)(void *,const uint8_t *,size_t),void *context)
{
	return parse(bytes,length,freq,stats,deliver,event_input,context,true,true,since);
}

int
r33_rx_push(struct r33_rx_ring *ring, const void *data, uint32_t length, uint16_t freq)
{
	return r33_rx_push_epoch(ring,data,length,freq,0,false);
}

void
r33_rx_epoch_publish(struct r33_rx_epochs *epochs,uint16_t frequency,uint64_t now)
{
	uint64_t epoch = __atomic_load_n(&epochs->current,__ATOMIC_ACQUIRE) & ~R33_RX_PAUSED;
	if (frequency == 0) {
		__atomic_store_n(&epochs->current,epoch | R33_RX_PAUSED,__ATOMIC_RELEASE);
		return;
	}
	if ((uint16_t)epoch != frequency) {
		uint64_t serial = epoch >> 16;
		serial = now > serial ? now : serial+1;
		epoch = (serial << 16) & ~R33_RX_PAUSED;
		if (epoch == 0) epoch = UINT64_C(65536);
		epoch |= frequency;
	}
	__atomic_store_n(&epochs->current,epoch,__ATOMIC_RELEASE);
}

uint64_t
r33_rx_epoch_complete(struct r33_rx_epochs *epochs,const void *buffer,uint64_t now,bool *timed)
{
	if (timed == NULL) return 0;
	*timed = false;
	if (buffer == NULL) return 0;
	uint64_t current = __atomic_load_n(&epochs->current,__ATOMIC_ACQUIRE);
	uint64_t channel = current & ~R33_RX_PAUSED;
	for (unsigned i = 0; i < R33_RX_TRANSFERS; ++i) {
		if (epochs->transfer[i].buffer != buffer && epochs->transfer[i].buffer != NULL) continue;
		uint64_t previous = epochs->transfer[i].buffer != NULL ? epochs->transfer[i].epoch : epochs->initial;
		uint64_t started = channel >> 16;
		epochs->transfer[i].buffer = buffer;
		epochs->transfer[i].epoch = channel;
		*timed = previous != channel;
		if ((current & R33_RX_PAUSED) != 0 || (uint16_t)channel == 0) return 0;
		if (*timed && now > started && now-started > R33_RX_SPAN_MS) *timed = false;
		return channel;
	}
	return 0;
}

void
r33_rx_epoch_forget(struct r33_rx_epochs *epochs)
{
	memset(epochs->transfer,0,sizeof(epochs->transfer));
	epochs->initial = __atomic_load_n(&epochs->current,__ATOMIC_ACQUIRE) & ~R33_RX_PAUSED;
}

int
r33_rx_push_epoch(struct r33_rx_ring *ring, const void *data, uint32_t length, uint16_t freq,uint64_t epoch,bool timed)
{
	uint32_t head = __atomic_load_n(&ring->produced,__ATOMIC_RELAXED);
	uint32_t tail = __atomic_load_n(&ring->consumed,__ATOMIC_ACQUIRE);
	if (length == 0 || length > R33_RX_BLOCK || data == NULL || (freq != 0 && !frequency_valid(freq)) ||
	    head-tail >= R33_RX_SLOTS) {
		__atomic_add_fetch(&ring->dropped,1,__ATOMIC_RELAXED);
		return ENOBUFS;
	}
	struct r33_rx_slot *slot = &ring->slots[head % R33_RX_SLOTS];
	memcpy(slot->bytes,data,length);
	slot->length = length;
	slot->frequency = freq;
	slot->epoch = epoch;
	slot->timed = timed;
	__atomic_store_n(&ring->produced,head+1,__ATOMIC_RELEASE);
	return 0;
}

const struct r33_rx_slot *
r33_rx_peek(struct r33_rx_ring *ring)
{
	uint32_t tail = __atomic_load_n(&ring->consumed,__ATOMIC_RELAXED);
	if (tail == __atomic_load_n(&ring->produced,__ATOMIC_ACQUIRE))
		return NULL;
	return &ring->slots[tail % R33_RX_SLOTS];
}

void
r33_rx_pop(struct r33_rx_ring *ring)
{
	uint32_t tail = __atomic_load_n(&ring->consumed,__ATOMIC_RELAXED);
	__atomic_store_n(&ring->consumed,tail+1,__ATOMIC_RELEASE);
}

void
r33_rx_purge(struct r33_rx_ring *ring)
{
	__atomic_store_n(&ring->consumed,__atomic_load_n(&ring->produced,__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
}
