/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_FAMILY_H
#define PIE_R33_FAMILY_H
#include "r33_rx.h"
#include <pie80211/driver.h>
struct r33_family;
enum r33_receive_action { R33_RECEIVE_STOP, R33_RECEIVE_START, R33_RECEIVE_PAUSE };
struct r33_worker_stats {
	uint64_t tx_requests,tx_queued,tx_reject_down,tx_reject_size,tx_reject_full,tx_reject_copy;
	uint64_t tx_purged,tx_stale,tx_key,tx_disabled,tx_packet_error,tx_bad_pipe,tx_no_tag;
	uint64_t tx_sent,tx_send_error,tx_reports,tx_unmatched,tx_report_failed;
	uint64_t state_requests,scan_requests,state_done,scan_done;
	uint64_t rx_state,rx_key,rx_alloc,rx_epoch,rx_to_family,rx_beacons;
	uint64_t rx_auth,rx_assoc,rx_bss_beacons,rx_unicast,rx_group;
	uint64_t keys_pairwise,keys_group,keys_removed,keys_failed;
	uint64_t last_beacon_ms,last_unicast_ms,last_group_ms,last_sent_ms,last_key_ms;
	uint64_t faults,last_fault_ms,recoveries,recoveries_failed,last_recovery_ms;
	uint64_t rx_retried,rx_repeated;
	uint64_t data_sent,data_reports,data_unacked,data_unreported,tx_retried,report_raw[2];
	uint64_t link_probes,link_rejoins,link_restarts;
	uint32_t state,frequency,last_tx_error,last_fault_error,reports_poisoned,recovery_reason;
};
struct r33_hooks {
	void *context;
	void (*kick)(void *);
	int (*channel)(void *,uint16_t);
	int (*receive)(void *,enum r33_receive_action);
	int (*send)(void *,unsigned,const uint8_t *,size_t);
	void *(*allocate)(void *,size_t);
	void (*release)(void *,void *,size_t);
	void (*failure)(void *,const char *,int);
	void (*lock)(void *);
	void (*unlock)(void *);
	int (*recover)(void *);
	uint64_t (*input_ms)(void *);
};
#ifdef __cplusplus
extern "C" {
#endif
struct r33_family *r33_family_new(struct r33_hw *, const struct r33_hooks *, int *);
struct pie80211_drv *r33_family_driver(struct r33_family *);
void r33_family_work(struct r33_family *);
void r33_family_input(struct r33_family *, const struct r33_rx_slot *);
void r33_family_input_since(struct r33_family *, const struct r33_rx_slot *, uint32_t);
void r33_family_events(struct r33_family *,const struct r33_rx_slot *);
void r33_family_quiesce(struct r33_family *);
void r33_family_fault(struct r33_family *,int);
/* usage: call after each health read while the radio runs. */
void r33_family_health(struct r33_family *,const struct r33_health *);
void r33_family_close(struct r33_family *);
void r33_family_delete(struct r33_family *);
/* usage: true while frames wait for room in the chip's queue. */
bool r33_family_held(const struct r33_family *);
const struct r33_rx_stats *r33_family_stats(struct r33_family *);
void r33_family_snapshot(struct r33_family *,struct r33_worker_stats *,struct r33_rx_stats *);
#ifdef __cplusplus
}
#endif
#endif
