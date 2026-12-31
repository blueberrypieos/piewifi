/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_RX_H
#define PIE_R33_RX_H
#include "r33.h"
#define R33_RX_BLOCK 16384U
#define R33_RX_SLOTS 32U
#define R33_RX_FRAME 4096U
#define R33_RX_TRANSFERS 4U
#define R33_RX_PAUSED (UINT64_C(1) << 63)
#define R33_RX_SPAN_MS 1800000U
struct r33_rx_epochs {
	uint64_t current,initial;
	struct { const void *buffer; uint64_t epoch; } transfer[R33_RX_TRANSFERS];
};
struct r33_rx_stats {
	uint64_t frames, malformed, crc_errors, discarded, c2h, unknown_c2h, phy_errors;
	uint64_t buffers,bytes,descriptors,icv_errors,descriptor_drops,length_drops;
	uint64_t frequency_drops,type_drops,phy_missing,phy_invalid,delivery_drops;
	uint64_t auth,assoc,clock_drops,clock_frames;
};
struct r33_rx_frame {
	const uint8_t *data;
	size_t length;
	uint16_t frequency;
	int8_t rssi;
	uint32_t timestamp;
	bool decrypted;
};
struct r33_rx_slot {
	uint8_t bytes[R33_RX_BLOCK];
	uint64_t epoch;
	uint32_t length;
	uint16_t frequency;
	bool timed;
};
struct r33_rx_ring {
	struct r33_rx_slot slots[R33_RX_SLOTS];
	uint32_t produced, consumed;
	uint32_t dropped;
};
#ifdef __cplusplus
extern "C" {
#endif
int r33_rx_parse(const uint8_t *, size_t, uint16_t, struct r33_rx_stats *,
    int (*)(void *, const struct r33_rx_frame *), void *);
int r33_rx_parse_full(const uint8_t *,size_t,uint16_t,struct r33_rx_stats *,
    int (*)(void *,const struct r33_rx_frame *),int (*)(void *,const uint8_t *,size_t),void *);
int r33_rx_parse_since(const uint8_t *,size_t,uint16_t,uint32_t,struct r33_rx_stats *,
    int (*)(void *,const struct r33_rx_frame *),int (*)(void *,const uint8_t *,size_t),void *);
int r33_rx_push(struct r33_rx_ring *, const void *, uint32_t, uint16_t);
int r33_rx_push_epoch(struct r33_rx_ring *, const void *, uint32_t, uint16_t, uint64_t, bool);
/* usage: pass monotonic milliseconds; zero frequency pauses the current channel. */
void r33_rx_epoch_publish(struct r33_rx_epochs *, uint16_t, uint64_t);
/* usage: retain timed with the stamp and check each MPDU against the channel cutoff. */
uint64_t r33_rx_epoch_complete(struct r33_rx_epochs *, const void *, uint64_t, bool *);
/* usage: forget buffer identities only after stopBulkQueue's callback barrier. */
void r33_rx_epoch_forget(struct r33_rx_epochs *);
const struct r33_rx_slot *r33_rx_peek(struct r33_rx_ring *);
void r33_rx_pop(struct r33_rx_ring *);
void r33_rx_purge(struct r33_rx_ring *);
#ifdef __cplusplus
}
#endif
#endif
