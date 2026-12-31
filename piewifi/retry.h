/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_WIFI_RETRY_H
#define PIE_WIFI_RETRY_H

#include <stddef.h>
#include <stdint.h>
#include <pie80211/ioctl.h>

struct retry {
	uint64_t join_by;
	uint64_t retry_at;
	uint64_t requested_at;
	unsigned int delay;
	unsigned int requests;
	int linked;
	int joining;
	int logged;
	int unsupported;
};

/* usage: returns 1 while the link is down or the check failed, so the next check comes in 1 s. */
int retry_watch(struct retry *, const char *, uint64_t,
    int (*)(const char *, unsigned long, void *, size_t, int));

int wifi_country_refused(int);
/* usage: 0 and the text for the address file, if the driver made up its address. */
int wifi_made_address(const char *, char [19],
    int (*)(const char *, unsigned long, void *, size_t, int));
int wifi_status(struct pie80211_status *,struct pie80211_recovery_status *,
    int (*)(unsigned long,void *,size_t,int));

#endif
