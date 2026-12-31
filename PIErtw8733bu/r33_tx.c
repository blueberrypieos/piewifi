/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (c) 2021 Jernej Skrabec <jernej.skrabec@gmail.com>
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-04: Native USB station descriptors and bounded report correlation for PIE.
 * Modified 2026-12-06: Reset report correlation after a firmware restart barrier.
 * Modified 2026-12-22: Tell the report of a repeated attempt from a frame's last report.
 */
#include <errno.h>
#include <string.h>
#include "r33_tx.h"

int
r33_frame_packet(uint8_t *out, size_t capacity, const uint8_t *frame, size_t length,
    const struct r33_tx_info *tx, size_t *written)
{
	if (out == NULL || frame == NULL || tx == NULL || written == NULL || length < 24 ||
	    length > 4096 || tx->rate > 11 || tx->queue > 31 || tx->retry > 63 ||
	    tx->report_id >= R33_REPORT_IDS || (tx->report && tx->no_ack))
		return EINVAL;
	size_t padding = (length+R33_TXDESC)%512 == 0 ? 8 : 0;
	size_t total = R33_TXDESC+padding+length;
	if (capacity < total) return EMSGSIZE;
	memset(out,0,R33_TXDESC+padding);
	memcpy(out+R33_TXDESC+padding,frame,length);
	uint32_t word = (uint32_t)length | (R33_TXDESC << 16) | R33_BIT(26) | R33_BIT(27);
	if ((frame[4] & 1) != 0) word |= R33_BIT(24);
	r33_store32(out,word);
	word = (uint32_t)tx->queue << 8;
	if (padding != 0) word |= R33_BIT(24);
	if (tx->encrypted) word |= 3U << 22;
	r33_store32(out+4,word);
	if (tx->report) r33_store32(out+8,R33_BIT(19));
	r33_store32(out+12,R33_BIT(8) | R33_BIT(9) | R33_BIT(10));
	r33_store32(out+16,tx->rate | R33_BIT(17) | (uint32_t)tx->retry << 18);
	r33_store32(out+24,((uint32_t)tx->report_id << 2) | 1U);
	bool qos = (frame[0] & 0x8c) == 0x88;
	if (!qos) r33_store32(out+32,R33_BIT(15));
	else r33_store32(out+36,(uint32_t)(r33_le16(frame+22) >> 4) << 12);
	int error = r33_tx_checksum(out,R33_TXDESC);
	if (error == 0) *written = total;
	return error;
}

int
r33_ccx_status(const uint8_t *bytes, size_t length, struct r33_tx_status *out)
{
	if (bytes == NULL || out == NULL) return EINVAL;
	if (length < 4) return EINVAL;
	if (bytes[0] != 255 || bytes[2] != 15) return ENOENT;
	if (length < 16 || (bytes[3] != 0 && (size_t)bytes[3]+4 > length)) return EINVAL;
	out->id = bytes[10] >> 2;
	out->queue = bytes[5] & 31;
	out->macid = bytes[6] & 127;
	out->failures = bytes[12] & 63;
	out->multicast = (bytes[11] & 32) != 0;
	out->acked = (bytes[11] >> 6) == 0;
	return 0;
}

int
r33_report_reserve(struct r33_reports *reports, uint32_t cookie, uint8_t queue,
    uint8_t retry, uint64_t now, uint8_t *id)
{
	if (reports == NULL || id == NULL || cookie == 0 || queue > 31) return EINVAL;
	for (unsigned n = 0; n < R33_REPORT_IDS; ++n) {
		unsigned at = (reports->issued+n)%R33_REPORT_IDS;
		struct r33_report_entry *entry = &reports->entry[at];
		if (entry->poisoned && now >= entry->deadline && now-entry->deadline >= R33_REPORT_QUARANTINE_MS) entry->poisoned = false;
		if (entry->active || entry->poisoned || (entry->cookie != 0 && now < entry->deadline)) continue;
		*id = (uint8_t)at;
		reports->issued = at+1;
		*entry = (struct r33_report_entry){cookie,now+3000,queue,retry,0,true,false};
		return 0;
	}
	return ENOSPC;
}

bool
r33_report_retried(struct r33_reports *reports, const struct r33_tx_status *status)
{
	if (reports == NULL || status == NULL || status->id >= R33_REPORT_IDS || status->acked ||
	    status->macid != 0 || status->multicast) return false;
	struct r33_report_entry *entry = &reports->entry[status->id];
	if (!entry->active || entry->queue != status->queue || status->failures == 0 || status->failures > entry->retry) return false;
	bool last = status->failures == entry->retry && entry->failures == status->failures;
	entry->failures = status->failures;
	return !last;
}

uint32_t
r33_report_take(struct r33_reports *reports, const struct r33_tx_status *status)
{
	if (reports == NULL || status == NULL || status->id >= R33_REPORT_IDS ||
	    status->macid != 0 || status->multicast) return 0;
	struct r33_report_entry *entry = &reports->entry[status->id];
	if (!entry->active || entry->queue != status->queue) return 0;
	entry->active = false;
	return entry->cookie;
}

void
r33_reports_expire(struct r33_reports *reports, uint64_t now,
    void (*failed)(void *,uint32_t), void *context)
{
	for (unsigned i = 0; i < R33_REPORT_IDS; ++i) {
		struct r33_report_entry *entry = &reports->entry[i];
		if (entry->active && now >= entry->deadline) {
			entry->active = false;
			entry->poisoned = true;
			failed(context,entry->cookie);
		}
	}
}

bool
r33_reports_poisoned(const struct r33_reports *reports)
{
	for (unsigned i = 0; i < R33_REPORT_IDS; ++i)
		if (reports->entry[i].poisoned) return true;
	return false;
}

unsigned
r33_reports_held(const struct r33_reports *reports, uint64_t now)
{
	unsigned held = 0;
	for (unsigned i = 0; i < R33_REPORT_IDS; ++i) {
		const struct r33_report_entry *entry = &reports->entry[i];
		if (entry->active || (entry->poisoned &&
		    (now < entry->deadline || now-entry->deadline < R33_REPORT_QUARANTINE_MS))) ++held;
	}
	return held;
}

void
r33_reports_reset(struct r33_reports *reports)
{
	memset(reports,0,sizeof(*reports));
}
