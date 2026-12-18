/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include <pie80211/ioctl.h>
#include "retry.h"

#define JOIN_MS		12000
#define FAST_REQUESTS	4
#define SLOW_MS		600000

int
retry_watch(struct retry *r, const char *name, uint64_t now,
    int (*command)(const char *, unsigned long, void *, size_t, int))
{
	struct pie80211_watch st;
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
	if (r->join_by == 0)
		r->join_by = now + JOIN_MS;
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
	r->linked = 0;
	r->retry_at = 0;
	r->join_by = now + JOIN_MS;
	return 1;
}
