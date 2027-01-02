/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <pie80211/ioctl.h>
#include "retry.h"

#define JOIN_MS		12000
#define LOST_MS		30000
#define FAST_REQUESTS	4
#define FAILED_MS	60000
#define SLOW_MS		600000

/*
 * The driver chooses a network when it has been on each channel. The start and
 * the join take up to 4 s each. The longest time of a wait counts: during a
 * join the driver names only the channels of one band.
 */
static uint64_t
join_time(const char *name, uint64_t longest, int (*command)(const char *, unsigned long, void *, size_t, int))
{
	uint32_t scan;

	if (longest < JOIN_MS)
		longest = JOIN_MS;
	if (command(name, PIE80211_CMD_SCAN_TIME, &scan, sizeof(scan), 0) != 0 || scan + 8000 < longest)
		return longest;
	return scan + 8000;
}

int
retry_watch(struct retry *r, const char *name, uint64_t now,
    int (*command)(const char *, unsigned long, void *, size_t, int))
{
	struct pie80211_watch st;
	uint64_t join;
	int error;

	if (r->unsupported)
		return 0;
	if (command(name, PIE80211_CMD_WATCH, &st, sizeof(st), 0) != 0) {
		if (errno == EOPNOTSUPP)
			r->unsupported = 1;
		else if (errno == ENETDOWN)
			memset(r, 0, sizeof(*r));
		return !r->unsupported && errno != ENETDOWN;
	}
	if (st.link_up) {
		memset(r, 0, sizeof(*r));
		r->linked = 1;
		return 0;
	}
	join = join_time(name, r->join, command);
	if (r->join_by == 0)
		r->join_by = now + (r->linked ? LOST_MS : join);
	else if (join > r->join && r->join_by < now + join)
		r->join_by = now + join;
	r->join = join;
	/* Joins that fail are the driver's to repeat. One that finds no network may be deaf. */
	if (st.state >= PIE80211_STATE_AUTH && !r->linked && !r->found) {
		r->found = 1;
		r->join_by += LOST_MS - join;
		if (r->join_by < now + join)
			r->join_by = now + join;
	}
	if (st.start_error == 0 && now >= r->join_by && !r->joining && st.state >= PIE80211_STATE_AUTH) {
		r->joining = 1;
		r->join_by = now + join;
	}
	if (st.start_error == 0 && now < r->join_by) {
		r->retry_at = 0;
		return 1;
	}
	if (r->retry_at == 0) {
		if (r->requests >= FAST_REQUESTS)
			r->retry_at = r->requested_at + SLOW_MS;
		else {
			if (r->delay == 0)
				r->delay = 1;
			r->retry_at = now + r->delay * 1000;
		}
	}
	if (st.start_error != 0 && r->requests >= FAST_REQUESTS && r->retry_at > r->requested_at + FAILED_MS)
		r->retry_at = r->requested_at + FAILED_MS;
	if (now < r->retry_at)
		return 1;
	if (!r->logged && st.start_error != 0)
		syslog(LOG_WARNING, "%s: restarting driver after start error %d", name, st.start_error);
	else if (!r->logged)
		syslog(LOG_WARNING, "%s: restarting driver after %s, state %u", name,
		    r->linked ? "link loss" : "join timeout", st.state);
	r->logged = 1;
	error = command(name, PIE80211_CMD_RECOVER, NULL, 0, 1) == 0 ? 0 : errno;
	if (error == EISCONN || error == ENETDOWN) {
		memset(r, 0, sizeof(*r));
		r->linked = error == EISCONN;
		return 0;
	}
	r->requests++;
	r->requested_at = now;
	r->delay *= 2;
	if (error != 0) {
		syslog(LOG_ERR, "%s: driver restart failed: %s", name, strerror(error));
		r->retry_at = r->requests >= FAST_REQUESTS ? now + SLOW_MS : now + r->delay * 1000;
		return 1;
	}
	r->linked = r->joining = r->found = 0;
	r->retry_at = 0;
	r->join_by = now + join;
	return 1;
}

void
wifi_wait_scan(int (*call)(unsigned long, void *, size_t, int), unsigned int (*pause)(unsigned int))
{
	uint32_t msec, longest = 0;
	unsigned int left = 0;

	for (;; left--) {
		if (call(PIE80211_CMD_SCAN_TIME, &msec, sizeof(msec), 0) != 0)
			msec = longest != 0 ? 0 : 6000;
		if (msec > longest) {
			longest = msec;
			left = (msec + 999) / 1000;
		}
		if (left == 0)
			return;
		pause(1);
	}
}

int
wifi_country_refused(int error)
{
	return error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP;
}

int
wifi_made_address(const char *name, char text[19],
    int (*call)(const char *, unsigned long, void *, size_t, int))
{
	struct pie80211_address addr;
	const uint8_t *a = addr.bytes;

	memset(&addr, 0, sizeof(addr));
	if (call(name, PIE80211_CMD_ADDRESS, &addr, sizeof(addr), 0) != 0 || (a[0] & 3) != 2)
		return -1;
	snprintf(text, 19, "%02x:%02x:%02x:%02x:%02x:%02x\n", a[0], a[1], a[2], a[3], a[4], a[5]);
	return 0;
}

int
wifi_drop_others(const struct net *nets, size_t count,
    int (*call)(unsigned long, void *, size_t, int))
{
	struct pie80211_join_list list;
	struct pie80211_join_req req;
	const struct pie80211_ssid *ssid;
	unsigned int i;
	size_t n;

	memset(&list, 0, sizeof(list));
	if (call(PIE80211_CMD_JOIN_LIST, &list, sizeof(list), 0) != 0)
		return -1;
	for (i = 0; i < list.count && i < PIE80211_JOIN_MAX; i++) {
		ssid = &list.entries[i].ssid;
		for (n = 0; n < count; n++) {
			if (nets[n].ssid_len == ssid->len && memcmp(nets[n].ssid, ssid->bytes, ssid->len) == 0)
				break;
		}
		if (n < count)
			continue;
		memset(&req, 0, sizeof(req));
		req.ssid = *ssid;
		if (call(PIE80211_CMD_JOIN_DEL, &req, sizeof(req), 1) != 0 && errno != ESRCH)
			return -1;
	}
	return 0;
}

int
wifi_give_stored(struct pie80211_join_req *req, int (*call)(unsigned long, void *, size_t, int))
{
	if (call(PIE80211_CMD_JOIN_STORED, req, sizeof(*req), 1) == 0)
		return 0;
	if (errno != EOPNOTSUPP && errno != ENOTSUP && errno != EINVAL && errno != ENOTTY)
		return -1;
	return call(PIE80211_CMD_JOIN_ADD, req, sizeof(*req), 1);
}

int
wifi_status(struct pie80211_status *status,struct pie80211_recovery_status *recovery,
    int (*call)(unsigned long,void *,size_t,int))
{
	memset(status,0,sizeof(*status));
	if (call(PIE80211_CMD_STATUS,status,sizeof(*status),0) != 0) return -1;
	if (recovery == NULL) return 0;
	memset(recovery,0,sizeof(*recovery));
	if (call(PIE80211_CMD_RECOVERY_STATUS,recovery,sizeof(*recovery),0) == 0) return 0;
	if (errno != EOPNOTSUPP && errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) return -1;
	memset(recovery,0,sizeof(*recovery));
	return 0;
}
