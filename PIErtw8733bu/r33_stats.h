/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_STATS_H
#define PIE_R33_STATS_H
#include "r33_family.h"
#define R33_USB_FIELDS(X) \
	X(in_starts) \
	X(in_armed) \
	X(in_stops) \
	X(in_completed) \
	X(in_success) \
	X(in_failed) \
	X(in_empty) \
	X(in_bytes) \
	X(in_last_length) \
	X(in_last_status) \
	X(in_ring_queued) \
	X(in_ring_dropped) \
	X(in_pauses) \
	X(in_start_failed) \
	X(in_stop_failed) \
	X(in_clear_status) \
	X(in_start_status) \
	X(in_stop_status) \
	X(in_last_callback_ms) \
	X(out_submits) \
	X(out_queued) \
	X(out_busy) \
	X(out_submit_error) \
	X(out_completed) \
	X(out_success) \
	X(out_failed) \
	X(out_bytes) \
	X(out_short) \
	X(out_timeout) \
	X(out_last_status) \
	X(out_last_length) \
	X(out_last_requested) \
	X(out_last_endpoint) \
	X(firmware_out) \
	X(station_out) \
	X(station_completed) \
	X(stack_output) \
	X(stack_dropped) \
	X(stack_stalled)
struct r33_transport_stats {
#define R33_USB_FIELD(name) uint64_t name;
	R33_USB_FIELDS(R33_USB_FIELD)
#undef R33_USB_FIELD
};
struct r33_stats_snapshot {
	struct r33_transport_stats usb;
	struct r33_worker_stats worker;
	struct r33_rx_stats rx;
	uint64_t sample_ms,receive_clock_epoch,input_started,input_stop_time,input_stop_age,input_stop_callbacks;
	uint64_t register_time,dwell_time,receive_begin_time,dwell_begin_time,dwell_samples,dwell_crc,fifo_changes;
	uint32_t receive_frequency,receive_clock,input_stop_values[4],input_stop_errors[2],ring_dropped;
	uint16_t in_endpoint,in_max_packet,input_stop_frequency;
	bool rx_queue,debug_sampling;
	struct r33_health health;
	struct r33_receive_snapshot register_sample,dwell_sample,receive_begin,dwell_begin;
};
#ifdef __cplusplus
extern "C" {
#endif
int r33_stats_format(const struct r33_stats_snapshot *,char *,size_t,size_t *);
#ifdef __cplusplus
}
#endif
#endif
