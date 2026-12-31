/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <string.h>
#include "r33_stats.h"

int
r33_stats_format(const struct r33_stats_snapshot *s,char *out,size_t capacity,size_t *length)
{
	if (s == NULL || out == NULL || length == NULL) return EINVAL;
	size_t used = 0;
	int error = 0;
#define APPEND(name,value,hex) do { if (error == 0) error = r33_stats_append(out,capacity,&used,name,value,hex); } while (0)
#define USB(name) APPEND("usb_" #name,s->usb.name,false)
#define WORK(name) APPEND("worker_" #name,s->worker.name,false)
#define RX(name) APPEND("rx_" #name,s->rx.name,false)
	APPEND("sample_ms",s->sample_ms,false);
	APPEND("debug_sampling",s->debug_sampling,false);
	APPEND("in_endpoint",s->in_endpoint,true); APPEND("in_queue_active",s->rx_queue,false);
	APPEND("receive_frequency",s->receive_frequency,false);
	APPEND("receive_clock",s->receive_clock,false); APPEND("receive_clock_epoch",s->receive_clock_epoch,false);
	USB(in_starts); USB(in_armed); USB(in_stops); USB(in_completed); USB(in_success); USB(in_failed);
	USB(in_empty); USB(in_bytes); USB(in_last_length); USB(in_ring_queued); USB(in_ring_dropped);
	APPEND("usb_in_last_status",s->usb.in_last_status,true);
	USB(in_pauses); USB(in_start_failed); USB(in_stop_failed); USB(in_last_callback_ms);
	APPEND("usb_in_clear_status",s->usb.in_clear_status,true);
	APPEND("usb_in_start_status",s->usb.in_start_status,true);
	APPEND("usb_in_stop_status",s->usb.in_stop_status,true);
	uint64_t last_callback = s->usb.in_last_callback_ms,now = s->sample_ms;
	uint64_t origin = last_callback > s->input_started ? last_callback : s->input_started;
	APPEND("in_max_packet",s->in_max_packet,false); APPEND("in_buffer_bytes",R33_RX_BLOCK,false);
	APPEND("in_queue_buffers",s->rx_queue ? 4 : 0,false);
	APPEND("in_queue_age_ms",s->rx_queue && now >= s->input_started ? now-s->input_started : 0,false);
	APPEND("in_silent_ms",s->rx_queue && now >= origin ? now-origin : 0,false);
	APPEND("in_stop_ms",s->input_stop_time,false); APPEND("in_stop_frequency",s->input_stop_frequency,false);
	APPEND("in_stop_age_ms",s->input_stop_age,false); APPEND("in_stop_callbacks",s->input_stop_callbacks,false);
	APPEND("in_stop_before_error",s->input_stop_errors[0],false); APPEND("in_stop_after_error",s->input_stop_errors[1],false);
	APPEND("in_stop_before_rxpkt",s->input_stop_values[0],true); APPEND("in_stop_before_fifo",s->input_stop_values[1],true);
	APPEND("in_stop_after_rxpkt",s->input_stop_values[2],true); APPEND("in_stop_after_fifo",s->input_stop_values[3],true);
	USB(out_submits); USB(out_queued); USB(out_busy); USB(out_submit_error); USB(out_completed);
	USB(out_success); USB(out_failed); USB(out_bytes); USB(out_short); USB(out_timeout); USB(out_last_length); USB(out_last_requested);
	APPEND("usb_out_last_status",s->usb.out_last_status,true);
	APPEND("usb_out_last_endpoint",s->usb.out_last_endpoint,true);
	USB(firmware_out); USB(station_out); USB(station_completed); USB(stack_output); USB(stack_dropped); USB(stack_stalled);
	WORK(tx_requests); WORK(tx_queued); WORK(tx_reject_down); WORK(tx_reject_size); WORK(tx_reject_full);
	WORK(tx_reject_copy); WORK(tx_purged); WORK(tx_stale); WORK(tx_disabled); WORK(tx_key);
	WORK(tx_packet_error); WORK(tx_bad_pipe); WORK(tx_no_tag); WORK(tx_sent); WORK(tx_send_error);
	WORK(tx_reports); WORK(tx_unmatched); WORK(tx_report_failed); WORK(last_tx_error);
	WORK(state_requests); WORK(state_done); WORK(scan_requests); WORK(scan_done); WORK(state); WORK(frequency);
	WORK(rx_state); WORK(rx_key); WORK(rx_alloc); WORK(rx_epoch); WORK(rx_to_family); WORK(rx_beacons);
	WORK(rx_auth); WORK(rx_assoc); WORK(rx_bss_beacons); WORK(rx_unicast); WORK(rx_group);
	WORK(keys_pairwise); WORK(keys_group); WORK(keys_removed); WORK(keys_failed);
	WORK(last_beacon_ms); WORK(last_unicast_ms); WORK(last_group_ms); WORK(last_sent_ms); WORK(last_key_ms);
	WORK(faults); WORK(last_fault_ms); WORK(last_fault_error); WORK(recoveries); WORK(recoveries_failed);
	WORK(last_recovery_ms); WORK(reports_poisoned); WORK(recovery_reason);
	WORK(rx_retried); WORK(rx_repeated); WORK(data_sent); WORK(data_reports); WORK(data_unacked); WORK(data_unreported); WORK(tx_retried);
	APPEND("worker_report_raw0",s->worker.report_raw[0],true); APPEND("worker_report_raw1",s->worker.report_raw[1],true);
	WORK(link_probes); WORK(link_rejoins); WORK(link_restarts);
	APPEND("health_ms",s->health.taken_ms,false); APPEND("health_error",s->health.error,false);
	APPEND("health_failed_reg",s->health.failed_register,true);
	for (unsigned i = 0; i < R33_HEALTH_REGS && error == 0; ++i) {
		char key[32] = "health_";
		size_t size = strlen(r33_health_registers[i].name);
		if (size >= sizeof(key)-7) return ENOSPC;
		memcpy(key+7,r33_health_registers[i].name,size+1);
		error = r33_stats_append(out,capacity,&used,key,s->health.values[i],true);
	}
	RX(buffers); RX(bytes); RX(descriptors); RX(frames); RX(malformed); RX(crc_errors); RX(icv_errors);
	RX(discarded); RX(descriptor_drops); RX(length_drops); RX(frequency_drops); RX(type_drops);
	RX(phy_errors); RX(phy_missing); RX(phy_invalid); RX(delivery_drops); RX(c2h); RX(unknown_c2h);
	RX(auth); RX(assoc); RX(clock_drops); RX(clock_frames);
	APPEND("register_sample_ms",s->register_time,false); APPEND("register_frequency",s->register_sample.frequency,false);
	APPEND("register_error",s->register_sample.error,false); APPEND("register_failed_reg",s->register_sample.failed_register,true);
	if (error == 0) error = r33_receive_stats(out,capacity,&used,"reg_",&s->register_sample,false);
	APPEND("dwell_sample_ms",s->dwell_time,false); APPEND("dwell_frequency",s->dwell_sample.frequency,false);
	APPEND("dwell_error",s->dwell_sample.error,false); APPEND("dwell_failed_reg",s->dwell_sample.failed_register,true);
	APPEND("dwell_samples",s->dwell_samples,false); APPEND("dwell_crc_samples",s->dwell_crc,false);
	if (error == 0) error = r33_receive_stats(out,capacity,&used,"dwell_reg_",&s->dwell_sample,false);
	APPEND("dwell_begin_ms",s->dwell_begin_time,false); APPEND("dwell_begin_frequency",s->dwell_begin.frequency,false);
	APPEND("dwell_begin_error",s->dwell_begin.error,false); APPEND("dwell_begin_failed_reg",s->dwell_begin.failed_register,true);
	if (error == 0) error = r33_receive_stats(out,capacity,&used,"dwell_begin_reg_",&s->dwell_begin,true);
	APPEND("rx_fifo_changed_samples",s->fifo_changes,false);
	APPEND("ring_dropped",s->ring_dropped,false);
#undef RX
#undef WORK
#undef USB
#undef APPEND
	*length = error == 0 ? used+1 : 0;
	return error;
}
