/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_TX_H
#define PIE_R33_TX_H
#include "r33.h"
#define R33_REPORT_IDS 64U
#define R33_REPORT_SAMPLE UINT32_MAX
#define R33_REPORT_QUARANTINE_MS 30000U
struct r33_tx_info {
	uint8_t queue, rate, report_id, retry;
	bool encrypted, management, report, no_ack;
};
struct r33_tx_status { uint8_t id, queue, macid, failures; bool acked, multicast; };
struct r33_report_entry { uint32_t cookie; uint64_t deadline; uint8_t queue, retry, failures; bool active, poisoned; };
struct r33_reports { struct r33_report_entry entry[R33_REPORT_IDS]; unsigned issued; };
#ifdef __cplusplus
extern "C" {
#endif
int r33_frame_packet(uint8_t *, size_t, const uint8_t *, size_t, const struct r33_tx_info *, size_t *);
int r33_ccx_status(const uint8_t *, size_t, struct r33_tx_status *);
/* usage: retry is the frame's retry limit. */
int r33_report_reserve(struct r33_reports *, uint32_t, uint8_t, uint8_t, uint64_t, uint8_t *);
/* usage: true for the report of a failed attempt that the chip repeats. The last attempt repeats the limit. */
bool r33_report_retried(struct r33_reports *, const struct r33_tx_status *);
uint32_t r33_report_take(struct r33_reports *, const struct r33_tx_status *);
void r33_reports_expire(struct r33_reports *, uint64_t, void (*)(void *,uint32_t), void *);
bool r33_reports_poisoned(const struct r33_reports *);
unsigned r33_reports_held(const struct r33_reports *, uint64_t);
/* usage: call only after stopped queues and a successful firmware restart. */
void r33_reports_reset(struct r33_reports *);
int r33_cam_words(uint32_t[8], const uint8_t[6], const uint8_t[16], unsigned, bool);
int r33_cam_set(struct r33_hw *, unsigned, const uint8_t[6], const uint8_t[16], unsigned, bool);
int r33_cam_clear(struct r33_hw *, unsigned);
#ifdef __cplusplus
}
#endif
#endif
