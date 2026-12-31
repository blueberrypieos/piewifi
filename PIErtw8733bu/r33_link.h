/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_LINK_H
#define PIE_R33_LINK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define R33_LINK_BEACON_MS 8000U
#define R33_LINK_PROBE_MS 8000U
#define R33_LINK_ANSWER_MS 20000U
#define R33_LINK_FRAMES 16U
#define R33_LINK_UNHEARD_MS 20000U
#define R33_LINK_HEALTHY_MS 60000U
#define R33_LINK_HOLD_MAX_MS 600000U
#define R33_LINK_REQUESTS 5U
#define R33_LINK_SILENT_MS 15000U
#define R33_LINK_LAST_MS 3000U
#define R33_LINK_SILENT_JOINS 2U
enum r33_link_action { R33_LINK_NONE, R33_LINK_PROBE, R33_LINK_REJOIN, R33_LINK_RESTART };
struct r33_link {
	uint64_t since,alive_ms,probed_ms,unanswered_ms,unheard_ms,hold_ms,acted_ms,good_ms;
	uint64_t asked[R33_LINK_REQUESTS],silent_due;
	uint32_t unanswered,unheard;
	unsigned step,requests,silent_joins;
	uint8_t bssid[6];
	bool run,served,overdue,rejoined;
};
#ifdef __cplusplus
extern "C" {
#endif
/* usage: call at each state change; run is true once the station is associated. */
void r33_link_state(struct r33_link *,bool run,uint64_t now);
/* usage: call before r33_link_state(run) with the access point of a new association. */
void r33_link_join(struct r33_link *,const uint8_t bssid[6]);
/* usage: call when the first pairwise key of an association is in place. Earlier frames are then no answers. */
void r33_link_secured(struct r33_link *);
/* usage: call when the user starts the interface. */
void r33_link_fresh(struct r33_link *);
/* usage: any frame from the joined access point. */
void r33_link_beacon(struct r33_link *,uint64_t now);
/* usage: a unicast answer addressed to the station. */
void r33_link_answer(struct r33_link *,uint64_t now);
/* usage: a unicast data frame sent to the access point. */
void r33_link_sent(struct r33_link *,uint64_t now);
/* usage: whether the access point acknowledged a sampled frame. */
void r33_link_report(struct r33_link *,bool acked,uint64_t now);
/* usage: true when every frame should be sampled. */
bool r33_link_doubtful(const struct r33_link *);
/* usage: true for a frame another station sent to this one, from its LLC header on. */
bool r33_link_is_answer(const uint8_t *,size_t);
/* usage: a request of this station that went out. */
void r33_link_asked(struct r33_link *,uint64_t now);
/* usage: a frame that shows that the network answers this station. */
void r33_link_served(struct r33_link *);
/* usage: true for an ARP, neighbour or DHCP request of the station with this address, from its LLC header on. */
bool r33_link_is_request(const uint8_t *,size_t,const uint8_t address[6]);
/* usage: true for a received data frame that r33_link_served takes, from its LLC header on; group is true for a group destination. */
bool r33_link_is_service(const uint8_t *,size_t,bool group,const uint8_t address[6]);
/* usage: input is the time of the last completed USB receive transfer. */
enum r33_link_action r33_link_check(struct r33_link *,uint64_t now,uint64_t input,uint32_t *reason);
#ifdef __cplusplus
}
#endif
#endif
