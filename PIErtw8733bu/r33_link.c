/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <string.h>
#include <pie80211/ioctl.h>
#include "r33_link.h"

static const uint8_t snap[6] = {0xaa,0xaa,3,0,0,0};

static bool
elapsed(uint64_t now,uint64_t from,uint64_t span)
{
	return now >= from && now-from >= span;
}

void
r33_link_state(struct r33_link *l,bool run,uint64_t now)
{
	if (run && !l->run) {
		l->since = l->alive_ms = now;
		l->probed_ms = l->unanswered_ms = l->good_ms = 0;
		l->unanswered = l->unheard = 0;
		l->unheard_ms = l->silent_due = 0;
		l->requests = 0;
		l->served = l->overdue = false;
	}
	l->run = run;
}

void
r33_link_join(struct r33_link *l,const uint8_t bssid[6])
{
	if (l->run) return;
	if (l->served || (!l->rejoined && memcmp(l->bssid,bssid,sizeof(l->bssid)) != 0)) l->silent_joins = 0;
	memcpy(l->bssid,bssid,sizeof(l->bssid));
	l->rejoined = false;
}

void
r33_link_secured(struct r33_link *l)
{
	l->served = false;
}

void
r33_link_fresh(struct r33_link *l)
{
	l->silent_joins = 0;
}

void
r33_link_beacon(struct r33_link *l,uint64_t now)
{
	l->alive_ms = now;
	l->probed_ms = 0;
}

void
r33_link_answer(struct r33_link *l,uint64_t now)
{
	l->unanswered = l->unheard = 0;
	l->unanswered_ms = l->unheard_ms = 0;
	if (l->good_ms == 0) l->good_ms = now;
	if (l->step != 0 && elapsed(now,l->good_ms,R33_LINK_HEALTHY_MS)) {
		l->step = 0;
		l->hold_ms = 0;
	}
}

void
r33_link_sent(struct r33_link *l,uint64_t now)
{
	if (l->unanswered == 0) l->unanswered_ms = now;
	if (l->unanswered != UINT32_MAX) ++l->unanswered;
}

void
r33_link_report(struct r33_link *l,bool acked,uint64_t now)
{
	if (acked) { r33_link_answer(l,now); return; }
	if (l->unheard == 0) l->unheard_ms = now;
	if (l->unheard != UINT32_MAX) ++l->unheard;
}

void
r33_link_asked(struct r33_link *l,uint64_t now)
{
	if (!l->run || l->served || l->silent_due != 0) return;
	l->asked[l->requests++%R33_LINK_REQUESTS] = now;
	if (l->requests < R33_LINK_REQUESTS) return;
	uint64_t first = l->asked[l->requests%R33_LINK_REQUESTS];
	if (now-first > R33_LINK_SILENT_MS) return;
	l->silent_due = first+R33_LINK_SILENT_MS;
	if (l->silent_due < now+R33_LINK_LAST_MS) l->silent_due = now+R33_LINK_LAST_MS;
}

void
r33_link_served(struct r33_link *l)
{
	if (!l->run) return;
	l->served = true;
	l->overdue = false;
	l->silent_due = 0;
}

bool
r33_link_doubtful(const struct r33_link *l)
{
	return l->unheard != 0 || l->unanswered >= R33_LINK_FRAMES/2;
}

bool
r33_link_is_answer(const uint8_t *llc,size_t length)
{
	if (length < 8 || memcmp(llc,snap,sizeof(snap)) != 0) return true;
	unsigned type = (unsigned)llc[6] << 8 | llc[7];
	if (type == 0x0800) return length >= 28 && llc[24] < 224 && llc[27] != 255;
	if (type == 0x0806) return length >= 16 && llc[15] == 2;
	if (type == 0x86dd) return length >= 48 && llc[32] != 255;
	return true;
}

static bool
is_dhcp(const uint8_t *ip,size_t length,bool reply,const uint8_t address[6])
{
	static const uint8_t cookie[4] = {0x63,0x82,0x53,0x63};
	size_t header = length >= 20 ? (size_t)(ip[0] & 15)*4 : 0;
	if (header < 20 || (ip[0] >> 4) != 4 || ip[9] != 17 || (ip[6] & 0x3f) != 0 || ip[7] != 0) return false;
	size_t total = (size_t)ip[2] << 8 | ip[3];
	if (total > length || total < header+248) return false;
	const uint8_t *udp = ip+header,*message = udp+8;
	size_t size = (size_t)udp[4] << 8 | udp[5];
	return size >= 248 && size <= total-header && udp[0] == 0 && udp[2] == 0 &&
	    udp[1] == (reply ? 67 : 68) && udp[3] == (reply ? 68 : 67) && message[0] == (reply ? 2 : 1) &&
	    message[1] == 1 && message[2] == 6 && memcmp(message+28,address,6) == 0 && memcmp(message+236,cookie,4) == 0;
}

bool
r33_link_is_request(const uint8_t *llc,size_t length,const uint8_t address[6])
{
	static const uint8_t none[16] = {0};
	if (length < 8 || memcmp(llc,snap,sizeof(snap)) != 0) return false;
	unsigned type = (unsigned)llc[6] << 8 | llc[7];
	if (type == 0x0806)
		return length >= 36 && llc[14] == 0 && llc[15] == 1 &&
		    memcmp(llc+22,none,4) != 0 && memcmp(llc+22,llc+32,4) != 0;
	if (type == 0x86dd)
		return length >= 49 && llc[14] == 58 && llc[48] == 135 && memcmp(llc+16,none,16) != 0;
	return type == 0x0800 && is_dhcp(llc+8,length-8,false,address);
}

bool
r33_link_is_service(const uint8_t *llc,size_t length,bool group,const uint8_t address[6])
{
	if (length < 8 || memcmp(llc,snap,sizeof(snap)) != 0) return false;
	unsigned type = (unsigned)llc[6] << 8 | llc[7];
	if (!group) return type != 0x888e && r33_link_is_answer(llc,length);
	return type == 0x0800 && is_dhcp(llc+8,length-8,true,address);
}

static enum r33_link_action
act(struct r33_link *l,uint64_t now,enum r33_link_action action)
{
	if (l->good_ms != 0 && l->hold_ms > R33_LINK_HEALTHY_MS) l->hold_ms = R33_LINK_HEALTHY_MS;
	if (l->step != 0 && !elapsed(now,l->acted_ms,l->hold_ms)) return R33_LINK_NONE;
	if (l->step != 0 && l->good_ms == 0) action = R33_LINK_RESTART;
	if (l->step >= 2) {
		l->hold_ms = l->hold_ms < R33_LINK_HEALTHY_MS ? R33_LINK_HEALTHY_MS : l->hold_ms*2;
		if (l->hold_ms > R33_LINK_HOLD_MAX_MS) l->hold_ms = R33_LINK_HOLD_MAX_MS;
		if (l->good_ms != 0 && l->hold_ms > R33_LINK_HEALTHY_MS) l->hold_ms = R33_LINK_HEALTHY_MS;
	}
	++l->step;
	l->acted_ms = now;
	l->unanswered = l->unheard = 0;
	l->unheard_ms = 0;
	l->unanswered_ms = 0;
	l->good_ms = 0;
	l->since = l->alive_ms = now;
	l->probed_ms = 0;
	l->silent_due = 0;
	l->requests = 0;
	l->overdue = false;
	return action;
}

enum r33_link_action
r33_link_check(struct r33_link *l,uint64_t now,uint64_t input,uint32_t *reason)
{
	if (!l->run) return R33_LINK_NONE;
	if (elapsed(now,l->alive_ms,R33_LINK_BEACON_MS)) {
		uint64_t heard = input > l->since ? input : l->since;
		*reason = PIE80211_RECOVERY_BEACONS;
		if (l->probed_ms == 0) {
			l->probed_ms = now;
			return R33_LINK_PROBE;
		}
		if (!elapsed(now,l->probed_ms,R33_LINK_PROBE_MS)) return R33_LINK_NONE;
		if (elapsed(now,heard,R33_LINK_PROBE_MS)) *reason = PIE80211_RECOVERY_RECEIVE;
		return act(l,now,R33_LINK_REJOIN);
	}
	if (l->unheard >= R33_LINK_FRAMES && elapsed(now,l->unheard_ms,R33_LINK_UNHEARD_MS)) {
		*reason = PIE80211_RECOVERY_TRANSMIT;
		return act(l,now,R33_LINK_REJOIN);
	}
	if (l->unanswered >= R33_LINK_FRAMES && elapsed(now,l->unanswered_ms,R33_LINK_ANSWER_MS)) {
		*reason = PIE80211_RECOVERY_ANSWERS;
		return act(l,now,R33_LINK_REJOIN);
	}
	if (l->silent_due != 0 && l->silent_joins < R33_LINK_SILENT_JOINS && l->unheard == 0 &&
	    l->unanswered < R33_LINK_FRAMES && now >= l->silent_due) {
		if (!l->overdue) { l->overdue = true; return R33_LINK_NONE; }
		*reason = PIE80211_RECOVERY_ANSWERS;
		++l->silent_joins;
		l->rejoined = true;
		l->overdue = false;
		l->silent_due = 0;
		l->requests = 0;
		return R33_LINK_REJOIN;
	}
	return R33_LINK_NONE;
}
