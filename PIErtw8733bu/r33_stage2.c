/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <string.h>
#include <pie80211/family.h>
#include <pie80211/ioctl.h>
#include "r33_family.h"
#include "r33_regulatory.h"
#include "r33_station.h"
#include "r33_link.h"
#include "r33_tx.h"

#define P_START 1U
#define P_STOP 2U
#define P_STATE 4U
#define P_COUNTRY 8U
#define P_KEY 16U
#define P_TX 32U
#define P_EDCA 64U
#define TX_SLOTS 32U
#define SAMPLE_FRAMES 32U
#define SAMPLES_HELD 16U
#define RETRY_DATA 7U
#define RETRY_JOIN 15U
#define LEAVE_FRAME 26U
#define FIFO_PAGES 0x204U
#define FIFO_PAGE 128U
#define FIFO_HELD 96U
#define FIFO_POLL_MS 1000U
#define FIFO_STUCK_MS 12000U
struct tx_frame {
	struct pie80211_drv_tx metadata;
	uint32_t epoch;
	uint64_t generation;
	size_t length;
	uint8_t bytes[R33_RX_FRAME];
};
struct key_slot {
	struct pie80211_drv_key key;
	bool pending,remove;
};
struct r33_family {
	struct r33_hw *hardware;
	struct r33_hooks hooks;
	struct pie80211_drv *driver;
	struct r33_rx_stats stats;
	struct r33_worker_stats debug;
	struct r33_link link;
	unsigned firmware_misses,fifo_total,fifo_free;
	uint64_t fifo_moved_ms,fifo_read_ms;
	uint16_t last_sequence;
	uint32_t pending,desired,closing,country_request,epoch,published,faulted,reset;
	uint64_t start_token,operation_token;
	struct pie80211_drv_state requested,current;
	struct pie80211_drv_edca edca[4];
	struct key_slot keys[5];
	uint64_t active_key[5];
	struct r33_reports reports;
	struct tx_frame tx[TX_SLOTS],sending;
	uint8_t leave[LEAVE_FRAME];
	unsigned tx_head,tx_tail;
	uint8_t rate;
	char country[2],factory_country[2];
	bool up,events_only,held,leaving,fresh;
	int fault_error;
};

static size_t
frame_body(const uint8_t *frame)
{
	return ((frame[0] & 0x8c) == 0x88 ? 26 : 24)+((frame[1] & 0x40) != 0 ? 8 : 0);
}

static void
wipe(void *bytes,size_t length)
{
	volatile uint8_t *p = bytes;
	while (length-- != 0) *p++ = 0;
}

static void
pending(struct r33_family *f,unsigned flag)
{
	if (__atomic_load_n(&f->closing,__ATOMIC_ACQUIRE) != 0) return;
	__atomic_fetch_or(&f->pending,flag,__ATOMIC_RELEASE);
	f->hooks.kick(f->hooks.context);
}

static uint64_t
now_ms(const struct r33_family *f)
{
	return f->hardware->io.now_ms != NULL ? f->hardware->io.now_ms(f->hardware->io.context) : 0;
}

static void
start_radio(struct r33_family *f,bool reset,bool fresh)
{
	uint64_t token = pie80211_drv_start_token(f->driver);
	f->hooks.lock(f->hooks.context);
	f->start_token = token;
	if (reset) f->reset = 1;
	if (fresh) f->fresh = true;
	f->pending &= ~(P_STATE|P_EDCA);
	memset(&f->requested,0,sizeof(f->requested));
	++f->epoch; f->desired = 1; pending(f,P_START);
	f->hooks.unlock(f->hooks.context);
}

static void
family_start(void *arg)
{
	struct r33_family *f = arg;
	start_radio(f,false,!pie80211_drv_start_is_automatic(f->driver));
}

static void family_reset_start(void *arg) { start_radio(arg,true,false); }

static void
family_stop(void *arg)
{
	struct r33_family *f = arg;
	f->hooks.lock(f->hooks.context);
	++f->epoch; f->desired = 0; pending(f,P_STOP);
	f->hooks.unlock(f->hooks.context);
}

static void
family_state(void *arg,const struct pie80211_drv_state *state)
{
	struct r33_family *f = arg;
	f->hooks.lock(f->hooks.context);
	++f->debug.state_requests;
	if (state->state == PIE80211_DRV_S_SCAN) ++f->debug.scan_requests;
	++f->epoch; f->requested = *state; pending(f,P_STATE);
	f->hooks.unlock(f->hooks.context);
}

static unsigned
key_index(const struct pie80211_drv_key *key)
{
	return (key->flags & PIE80211_DRV_KEY_GROUP) != 0 ? key->id : 4;
}

static void
key_request(struct r33_family *f,const struct pie80211_drv_key *key,bool remove)
{
	unsigned slot = key_index(key);
	if (slot > 4) return;
	f->hooks.lock(f->hooks.context);
	wipe(&f->keys[slot],sizeof(f->keys[slot]));
	if (!f->closing) {
		f->keys[slot].key = *key;
		f->keys[slot].pending = true;
		f->keys[slot].remove = remove;
		pending(f,P_KEY);
	}
	f->hooks.unlock(f->hooks.context);
}

static void family_key(void *arg,const struct pie80211_drv_key *key) { key_request(arg,key,false); }
static void family_delete_key(void *arg,const struct pie80211_drv_key *key) { key_request(arg,key,true); }

static void
family_edca(void *arg,const struct pie80211_drv_edca edca[4])
{
	struct r33_family *f = arg;
	f->hooks.lock(f->hooks.context);
	memcpy(f->edca,edca,sizeof(f->edca)); pending(f,P_EDCA);
	f->hooks.unlock(f->hooks.context);
}

static int
family_leave(struct r33_family *f,struct pie80211_mbuf *frame,const struct pie80211_drv_tx *metadata)
{
	uint8_t bytes[LEAVE_FRAME];
	int error = EINVAL;
	if (metadata->flags == (PIE80211_DRV_TX_MGMT|PIE80211_DRV_TX_LEAVE) && pie80211_m_pktlen(frame) == sizeof(bytes) &&
	    pie80211_m_tobuf(frame,bytes,sizeof(bytes)) == (int)sizeof(bytes) && bytes[0] == 0xa0 && (bytes[1] & 0x40) == 0) {
		f->hooks.lock(f->hooks.context);
		f->leaving = !f->closing && !f->faulted && f->desired && f->epoch == f->published &&
		    f->current.state == PIE80211_DRV_S_RUN && memcmp(bytes+4,f->current.bssid,6) == 0;
		if (f->leaving) memcpy(f->leave,bytes,sizeof(bytes));
		error = f->leaving ? 0 : ENETDOWN;
		f->hooks.unlock(f->hooks.context);
	}
	pie80211_m_freem(frame);
	return error;
}

static int
family_tx(void *arg,struct pie80211_mbuf *frame,const struct pie80211_drv_tx *metadata)
{
	struct r33_family *f = arg;
	if ((metadata->flags & PIE80211_DRV_TX_LEAVE) != 0) return family_leave(f,frame,metadata);
	size_t length = pie80211_m_pktlen(frame);
	int error = 0;
	bool full;
	f->hooks.lock(f->hooks.context);
	++f->debug.tx_requests;
	unsigned count = f->tx_head-f->tx_tail;
	if (f->closing || f->faulted || !f->desired) {
		error = ENETDOWN; ++f->debug.tx_reject_down;
	} else if (length < 24 || length > R33_RX_FRAME) { error = EMSGSIZE; ++f->debug.tx_reject_size; }
	else if (count >= TX_SLOTS || (count >= TX_SLOTS-8 &&
	    (metadata->flags & (PIE80211_DRV_TX_STATUS|PIE80211_DRV_TX_MGMT)) == 0)) {
		error = ENOBUFS; ++f->debug.tx_reject_full;
	}
	else {
		struct tx_frame *out = &f->tx[f->tx_head%TX_SLOTS];
		error = pie80211_m_tobuf(frame,out->bytes,sizeof(out->bytes)) == (int)length ? 0 : EIO;
		if (error != 0) ++f->debug.tx_reject_copy;
		if (error == 0) {
			out->length = length; out->metadata = *metadata; out->epoch = f->epoch;
			out->generation = f->active_key[4];
			++f->tx_head; pending(f,P_TX);
			++f->debug.tx_queued;
		}
	}
	if (error != 0) f->debug.last_tx_error = (uint32_t)error;
	full = f->tx_head-f->tx_tail >= TX_SLOTS-8;
	f->hooks.unlock(f->hooks.context);
	pie80211_m_freem(frame);
	if (error != 0 && (metadata->flags & PIE80211_DRV_TX_STATUS) != 0 && metadata->cookie != 0)
		pie80211_drv_tx_done(f->driver,metadata->cookie,0);
	if (full) pie80211_drv_tx_flow(f->driver,1);
	return error;
}

static int
family_country(void *arg,const char country[2])
{
	struct r33_family *f = arg;
	uint16_t frequencies[14]; size_t count;
	int error = r33_domain_channels(country,f->factory_country,frequencies,&count);
	if (error != 0) return error;
	uint32_t request = (unsigned char)country[0] | (uint32_t)(unsigned char)country[1] << 8;
	f->hooks.lock(f->hooks.context);
	if (f->closing || f->faulted) error = ENXIO;
	/* In force already, and no other one is on its way. */
	else if (request != f->country_request || memcmp(f->country,country,2) != 0 ||
	    (__atomic_load_n(&f->pending,__ATOMIC_ACQUIRE) & P_COUNTRY) != 0) {
		++f->epoch;
		f->country_request = request;
		pending(f,P_COUNTRY);
	}
	f->hooks.unlock(f->hooks.context);
	return error;
}

static const struct pie80211_drv_ops operations = {
	.start = family_start, .stop = family_stop, .set_state = family_state,
	.set_key = family_key, .delete_key = family_delete_key, .set_edca = family_edca,
	.tx = family_tx, .set_country = family_country, .reset_start = family_reset_start
};

static int
channels(struct r33_family *f,const char country[2],struct pie80211_drv_chan out[14],size_t *count)
{
	uint16_t frequencies[14];
	int error = r33_domain_channels(country,f->factory_country,frequencies,count);
	if (error != 0) return error;
	for (size_t i = 0; i < *count; ++i) {
		out[i].freq = frequencies[i];
		out[i].flags = PIE80211_DRV_CHAN_2GHZ | PIE80211_DRV_CHAN_PASSIVE;
	}
	return 0;
}

struct r33_family *
r33_family_new(struct r33_hw *h,const struct r33_hooks *hooks,int *error)
{
	struct pie80211_drv_desc description;
	struct pie80211_drv_chan allowed[14]; size_t count;
	*error = EINVAL;
	if (h->tables.section[18].bytes == NULL) return NULL;
	*error = ENOMEM;
	struct r33_family *f = hooks->allocate(hooks->context,sizeof(*f));
	if (f == NULL) return NULL;
	memset(f,0,sizeof(*f)); f->hardware = h; f->hooks = *hooks;
	f->country[0] = f->country[1] = '0';
	f->country_request = '0' | (uint32_t)'0' << 8;
	*error = r33_country_decode(h->logical+0xcb,f->factory_country);
	if (*error == 0) *error = channels(f,f->country,allowed,&count);
	if (*error != 0) goto fail;
	memset(&description,0,sizeof(description));
	memcpy(description.addr,h->logical+0x108,6);
	description.caps = PIE80211_DRV_CAP_GROUP_CCMP | PIE80211_DRV_CAP_SHORT_SLOT |
	    PIE80211_DRV_CAP_SHORT_PREAMBLE | PIE80211_DRV_CAP_RESET_START | PIE80211_DRV_CAP_TX_LEAVE;
	description.nchan = (uint32_t)count;
	memcpy(description.chan,allowed,count*sizeof(allowed[0]));
	f->driver = pie80211_drv_attach(&description,&operations,f,error);
	if (f->driver != NULL) return f;
fail:
	hooks->release(hooks->context,f,sizeof(*f)); return NULL;
}

struct pie80211_drv *r33_family_driver(struct r33_family *f) { return f->driver; }

static void
report_failed(void *arg,uint32_t cookie)
{
	struct r33_family *f = arg;
	if (cookie == R33_REPORT_SAMPLE) ++f->debug.data_unreported;
	else pie80211_drv_tx_done(f->driver,cookie,0);
}

static void
report_expired(void *arg,uint32_t cookie)
{
	struct r33_family *f = arg;
	r33_link_report(&f->link,false,now_ms(f));
	report_failed(f,cookie);
}

static void
purge_tx(struct r33_family *f)
{
	for (unsigned n = 0; n < TX_SLOTS; ++n) {
		f->hooks.lock(f->hooks.context);
		if (f->tx_head == f->tx_tail) { f->hooks.unlock(f->hooks.context); break; }
		struct tx_frame *p = &f->tx[f->tx_tail++%TX_SLOTS];
		uint32_t cookie = (p->metadata.flags & PIE80211_DRV_TX_STATUS) != 0 ? p->metadata.cookie : 0;
		++f->debug.tx_purged;
		wipe(p,sizeof(*p));
		f->hooks.unlock(f->hooks.context);
		if (cookie != 0) report_failed(f,cookie);
	}
	pie80211_drv_tx_flow(f->driver,0);
}

void
r33_family_quiesce(struct r33_family *f)
{
	purge_tx(f);
	r33_reports_expire(&f->reports,UINT64_MAX,report_failed,f);
	for (unsigned i = 0; i < 5; ++i) {
		f->hooks.lock(f->hooks.context);
		struct key_slot key = f->keys[i]; wipe(&f->keys[i],sizeof(f->keys[i])); f->active_key[i] = 0;
		f->hooks.unlock(f->hooks.context);
		if (key.pending && !key.remove) pie80211_drv_key_done_generation(f->driver,key.key.generation,ENXIO);
		wipe(&key,sizeof(key));
	}
}

static void
recovery(struct r33_family *f,uint32_t reason,bool rejoin)
{
	f->hooks.lock(f->hooks.context);
	f->debug.recovery_reason = reason;
	if (rejoin) ++f->debug.link_rejoins;
	else ++f->debug.link_restarts;
	f->hooks.unlock(f->hooks.context);
	pie80211_drv_recovery(f->driver,reason,rejoin);
}

static void
fault(struct r33_family *f,int error,uint32_t reason)
{
	bool first = __atomic_exchange_n(&f->faulted,1,__ATOMIC_ACQ_REL) == 0;
	if (!first) return;
	f->fault_error = error;
	f->hooks.lock(f->hooks.context);
	++f->debug.faults; f->debug.last_fault_error = (uint32_t)error; f->debug.last_fault_ms = now_ms(f);
	uint64_t token = f->operation_token;
	if (token == f->start_token) { ++f->epoch; f->desired = 0; }
	f->hooks.unlock(f->hooks.context);
	f->hooks.failure(f->hooks.context,"station worker",error);
	r33_link_state(&f->link,false,now_ms(f));
	recovery(f,reason,false);
	f->up = false;
	r33_budget(f->hardware,1000); (void)r33_station_transmit(f->hardware,false);
	int cleanup = f->hardware->error;
	int rx_error = f->hooks.receive(f->hooks.context,R33_RECEIVE_STOP);
	if (cleanup == 0) cleanup = rx_error;
	r33_family_quiesce(f);
	{
		r33_budget(f->hardware,1500);
		for (unsigned i = 0; i < 5; ++i) {
			int key_error = r33_cam_clear(f->hardware,i);
			if (cleanup == 0) cleanup = key_error;
		}
	}
	if (cleanup != 0) f->hooks.failure(f->hooks.context,"worker cleanup",cleanup);
	f->hooks.lock(f->hooks.context);
	if (!f->closing && token == f->start_token) pie80211_drv_failed_token(f->driver,token,error);
	f->hooks.unlock(f->hooks.context);
}

void
r33_family_fault(struct r33_family *f,int error)
{
	fault(f,error,PIE80211_RECOVERY_DRIVER);
}

void
r33_family_health(struct r33_family *f,const struct r33_health *health)
{
	if (!f->up || __atomic_load_n(&f->faulted,__ATOMIC_ACQUIRE) || __atomic_load_n(&f->closing,__ATOMIC_ACQUIRE)) return;
	if (health->error != 0) { fault(f,health->error,PIE80211_RECOVERY_DRIVER); return; }
	bool ready = (health->values[0] & R33_FIRMWARE_READY) == R33_FIRMWARE_READY;
	f->firmware_misses = ready ? 0 : f->firmware_misses+1;
	if (f->firmware_misses < 2) return;
	f->firmware_misses = 0;
	fault(f,EIO,PIE80211_RECOVERY_FIRMWARE);
}

static void
watch_link(struct r33_family *f)
{
	uint32_t reason = PIE80211_RECOVERY_NONE;
	if (f->hooks.input_ms == NULL || !f->up) return;
	switch (r33_link_check(&f->link,now_ms(f),f->hooks.input_ms(f->hooks.context),&reason)) {
	case R33_LINK_PROBE:
		++f->debug.link_probes;
		pie80211_drv_lost(f->driver);
		break;
	case R33_LINK_REJOIN:
		recovery(f,reason,true);
		break;
	case R33_LINK_RESTART:
		fault(f,ETIMEDOUT,reason);
		break;
	case R33_LINK_NONE:
		break;
	}
}

static int
read_fifo(struct r33_family *f)
{
	r33_budget(f->hardware,500);
	uint32_t value = r33_read_reg(f->hardware,FIFO_PAGES,4);
	if (f->hardware->error != 0) return f->hardware->error;
	unsigned pages = (value & 255)+(value >> 8 & 255)+(value >> 16 & 0xfff);
	if (pages > f->fifo_total) f->fifo_total = pages;
	f->fifo_read_ms = now_ms(f);
	if (pages > f->fifo_free || pages == f->fifo_total) f->fifo_moved_ms = f->fifo_read_ms;
	f->fifo_free = pages;
	return 0;
}

static unsigned
fifo_need(size_t length)
{
	return (unsigned)((length+R33_TXDESC+8+FIFO_PAGE-1)/FIFO_PAGE);
}

static void
transmit(struct r33_family *f,unsigned maximum,bool all)
{
	f->held = false;
	f->hooks.lock(f->hooks.context);
	bool any = f->tx_head != f->tx_tail;
	f->hooks.unlock(f->hooks.context);
	if (any && f->hardware->tx_enabled) {
		int read_error = read_fifo(f);
		if (read_error != 0) { r33_family_fault(f,read_error); return; }
	}
	for (unsigned n = 0; n < maximum; ++n) {
		f->hooks.lock(f->hooks.context);
		if (f->tx_head == f->tx_tail || (f->pending & (P_STOP|P_STATE|P_COUNTRY)) != 0) {
			f->hooks.unlock(f->hooks.context); break;
		}
		struct tx_frame *queued = &f->tx[f->tx_tail%TX_SLOTS];
		unsigned need = fifo_need(queued->length),used = f->fifo_total-f->fifo_free;
		if (!all && f->hardware->tx_enabled && used != 0 && used+need > FIFO_HELD) {
			f->held = true; f->hooks.unlock(f->hooks.context); break;
		}
		++f->tx_tail;
		f->sending = *queued; wipe(queued,sizeof(*queued));
		bool valid = f->desired && !f->closing && f->epoch == f->published && f->sending.epoch == f->epoch;
		if (!valid) ++f->debug.tx_stale;
		else if (!f->hardware->tx_enabled) { valid = false; ++f->debug.tx_disabled; }
		if (valid && (f->sending.metadata.flags & PIE80211_DRV_TX_HW_KEY) != 0 &&
		    (f->sending.generation == 0 || f->sending.generation != f->active_key[4] || f->keys[4].pending)) {
			valid = false; ++f->debug.tx_key;
		}
		f->hooks.unlock(f->hooks.context);
		struct pie80211_drv_tx *metadata = &f->sending.metadata;
		bool report = (metadata->flags & PIE80211_DRV_TX_STATUS) != 0 && metadata->cookie != 0;
		struct r33_tx_info info = {0};
		info.queue = (metadata->flags & PIE80211_DRV_TX_MGMT) != 0 ? 18 :
		    (f->sending.bytes[0] & 0x8c) == 0x88 ? metadata->tid & 7 : 0;
		info.rate = f->rate;
		info.management = (metadata->flags & PIE80211_DRV_TX_MGMT) != 0;
		info.retry = info.management || report ? RETRY_JOIN : RETRY_DATA;
		info.encrypted = (metadata->flags & PIE80211_DRV_TX_HW_KEY) != 0;
		info.no_ack = (metadata->flags & PIE80211_DRV_TX_NO_ACK) != 0;
		int error = valid ? 0 : ENETDOWN;
		bool reserved = false;
		bool data = !info.management && !info.no_ack && (f->sending.bytes[0] & 12) == 8 &&
		    (f->sending.bytes[1] & 3) == 1 && (f->sending.bytes[4] & 1) == 0 && (f->sending.bytes[16] & 1) == 0;
		if (error == 0 && data && !report && (f->debug.data_sent%SAMPLE_FRAMES == 0 || r33_link_doubtful(&f->link)) &&
		    r33_reports_held(&f->reports,now_ms(f)) < SAMPLES_HELD)
			info.report = r33_report_reserve(&f->reports,R33_REPORT_SAMPLE,info.queue,info.retry,now_ms(f),&info.report_id) == 0;
		if (error == 0 && report) {
			error = r33_report_reserve(&f->reports,metadata->cookie,info.queue,info.retry,
			    f->hardware->io.now_ms(f->hardware->io.context),&info.report_id);
			info.report = reserved = error == 0;
			if (error != 0) ++f->debug.tx_no_tag;
		}
		size_t length;
		if (error == 0) {
			error = r33_frame_packet(f->hardware->packet,sizeof(f->hardware->packet),
			    f->sending.bytes,f->sending.length,&info,&length);
			if (error != 0) ++f->debug.tx_packet_error;
		}
		unsigned pipe = r33_station_pipe(f->hardware,info.queue);
		if (error == 0 && pipe >= f->hardware->bulk_outs) { error = EINVAL; ++f->debug.tx_bad_pipe; }
		if (error == 0) {
			r33_budget(f->hardware,2500);
			error = f->hooks.send(f->hooks.context,pipe,f->hardware->packet,length);
			if (error == 0) {
				++f->debug.tx_sent; f->debug.last_sent_ms = now_ms(f);
				f->fifo_free -= need < f->fifo_free ? need : f->fifo_free;
				if (data) { ++f->debug.data_sent; r33_link_sent(&f->link,now_ms(f)); }
				size_t body = frame_body(f->sending.bytes);
				if (!info.management && (f->sending.bytes[0] & 12) == 8 && (f->sending.bytes[1] & 3) == 1 && f->sending.length > body &&
				    r33_link_is_request(f->sending.bytes+body,f->sending.length-body,f->hardware->logical+0x108))
					r33_link_asked(&f->link,now_ms(f));
			}
			else ++f->debug.tx_send_error;
		}
		if (error != 0) {
			f->hooks.lock(f->hooks.context); f->debug.last_tx_error = (uint32_t)error; f->hooks.unlock(f->hooks.context);
		}
		if (error != 0 && report) {
			if (reserved) { f->reports.entry[info.report_id].active = false; f->reports.entry[info.report_id].poisoned = true; }
			report_failed(f,metadata->cookie);
		}
		wipe(&f->sending,sizeof(f->sending));
		if (error == EIO || error == ETIMEDOUT || error == ENXIO ||
		    (error == ENOSPC && r33_reports_poisoned(&f->reports))) { r33_family_fault(f,error); return; }
	}
	f->hooks.lock(f->hooks.context);
	bool remaining = f->tx_head != f->tx_tail;
	bool full = f->tx_head-f->tx_tail >= TX_SLOTS-8;
	if (remaining && !f->held) pending(f,P_TX);
	f->hooks.unlock(f->hooks.context);
	if (!full) pie80211_drv_tx_flow(f->driver,0);
}

static int
send_leave(struct r33_family *f)
{
	uint8_t bytes[LEAVE_FRAME];
	struct r33_tx_info info = {.queue = 18,.rate = f->rate,.management = true,.retry = RETRY_JOIN};
	size_t length;
	f->hooks.lock(f->hooks.context);
	bool ready = f->leaving; f->leaving = false;
	memcpy(bytes,f->leave,sizeof(bytes));
	f->hooks.unlock(f->hooks.context);
	if (!ready || !f->up || !f->hardware->tx_enabled) return 0;
	unsigned pipe = r33_station_pipe(f->hardware,info.queue);
	if (pipe >= f->hardware->bulk_outs ||
	    r33_frame_packet(f->hardware->packet,sizeof(f->hardware->packet),bytes,sizeof(bytes),&info,&length) != 0) {
		++f->debug.tx_packet_error; return 0;
	}
	r33_budget(f->hardware,500);
	int error = f->hooks.send(f->hooks.context,pipe,f->hardware->packet,length);
	if (error == 0) { ++f->debug.tx_sent; f->debug.last_sent_ms = now_ms(f); }
	else ++f->debug.tx_send_error;
	return error == EIO || error == ETIMEDOUT || error == ENXIO ? error : 0;
}

static int
install_keys(struct r33_family *f,bool allowed)
{
	r33_budget(f->hardware,8000);
	int error = r33_station_quiet(f->hardware);
	if (error == 0) error = f->hooks.receive(f->hooks.context,R33_RECEIVE_STOP);
	for (unsigned i = 0; i < 5; ++i) {
		f->hooks.lock(f->hooks.context);
		struct key_slot key = f->keys[i]; wipe(&f->keys[i],sizeof(f->keys[i]));
		f->hooks.unlock(f->hooks.context);
		if (!key.pending) continue;
		if (error == 0) {
			if (key.remove || !allowed) error = r33_cam_clear(f->hardware,i);
			else if (key.key.len != 16 || key.key.id > 3) error = EINVAL;
			else error = r33_cam_set(f->hardware,i,key.key.addr,key.key.key,key.key.id,i<4);
		}
		f->hooks.lock(f->hooks.context);
		if (error != 0) ++f->debug.keys_failed;
		else if (key.remove || !allowed) ++f->debug.keys_removed;
		else if (i < 4) ++f->debug.keys_group;
		else ++f->debug.keys_pairwise;
		f->debug.last_key_ms = now_ms(f);
		if (i == 4 && !key.remove && allowed && error == 0 && f->active_key[4] == 0) r33_link_secured(&f->link);
		f->active_key[i] = !key.remove && allowed && error == 0 ? key.key.generation : 0;
		f->hooks.unlock(f->hooks.context);
		if (!key.remove) pie80211_drv_key_done_generation(f->driver,key.key.generation,
		    error != 0 ? error : allowed ? 0 : ENETDOWN);
		wipe(&key,sizeof(key));
	}
	f->hooks.lock(f->hooks.context);
	bool resume = !f->closing && f->desired && f->epoch == f->published;
	f->hooks.unlock(f->hooks.context);
	if (error == 0 && resume && f->current.state != PIE80211_DRV_S_INIT)
		error = f->hooks.receive(f->hooks.context,R33_RECEIVE_START);
	if (error == 0 && resume && f->current.state >= PIE80211_DRV_S_AUTH)
		error = r33_station_transmit(f->hardware,true);
	return error;
}

void
r33_family_work(struct r33_family *f)
{
	if (__atomic_load_n(&f->closing,__ATOMIC_ACQUIRE)) return;
	f->hooks.lock(f->hooks.context);
	unsigned flags = __atomic_exchange_n(&f->pending,0,__ATOMIC_ACQ_REL);
	bool desired = f->desired != 0;
	struct pie80211_drv_state state = f->requested;
	unsigned requested = f->country_request,epoch = f->epoch;
	f->operation_token = f->start_token;
	uint64_t token = f->operation_token;
	bool reset = f->reset != 0 && (flags & P_START) != 0;
	if (reset) f->reset = 0;
	if (f->fresh) { f->fresh = false; r33_link_fresh(&f->link); }
	struct pie80211_drv_edca edca[4]; memcpy(edca,f->edca,sizeof(edca));
	f->hooks.unlock(f->hooks.context);
	int error = 0;
	r33_reports_expire(&f->reports,now_ms(f),report_expired,f);
	if ((flags & P_START) != 0 && desired) {
		purge_tx(f);
		r33_reports_expire(&f->reports,UINT64_MAX,report_failed,f);
	}
	bool faulted = __atomic_load_n(&f->faulted,__ATOMIC_ACQUIRE) != 0;
	if (!faulted && (flags & P_STOP) != 0 && (error = send_leave(f)) != 0) { r33_family_fault(f,error); return; }
	if (faulted || ((flags & P_START) != 0 && desired && (reset || r33_reports_poisoned(&f->reports)))) {
		if ((flags & P_START) == 0 || !desired) return;
		if (f->hooks.recover == NULL) {
			if (!faulted) r33_family_fault(f,ENOSPC);
			else pie80211_drv_failed_token(f->driver,token,f->fault_error);
			return;
		}
		if (!faulted) {
			f->up = false;
			r33_family_quiesce(f);
		}
		error = f->hooks.recover(f->hooks.context);
		f->hooks.lock(f->hooks.context);
		f->leaving = false;
		if (error == 0) ++f->debug.recoveries;
		else ++f->debug.recoveries_failed;
		f->debug.last_recovery_ms = now_ms(f);
		f->hooks.unlock(f->hooks.context);
		if (error != 0) {
			__atomic_store_n(&f->faulted,0,__ATOMIC_RELEASE);
			r33_family_fault(f,error);
			return;
		}
		r33_reports_reset(&f->reports);
		f->firmware_misses = f->fifo_total = f->fifo_free = 0;
		f->hooks.lock(f->hooks.context);
		if (f->closing || !f->desired) {
			f->hooks.unlock(f->hooks.context);
			return;
		}
		memset(&f->current,0,sizeof(f->current));
		if (epoch == f->epoch) memset(&f->requested,0,sizeof(f->requested));
		f->fault_error = 0;
		__atomic_store_n(&f->faulted,0,__ATOMIC_RELEASE);
		f->hooks.unlock(f->hooks.context);
		flags &= P_START|P_STOP|P_COUNTRY;
		if (f->country[0] != (char)requested || f->country[1] != (char)(requested>>8)) flags |= P_COUNTRY;
	}
	uint8_t rate;
	bool joining = desired && f->up && f->hardware->tx_enabled &&
	    (flags & (P_STOP|P_COUNTRY|P_STATE|P_START)) == P_STATE && f->current.state >= PIE80211_DRV_S_AUTH &&
	    state.state > f->current.state && state.freq == f->hardware->frequency && memcmp(state.bssid,f->current.bssid,6) == 0 &&
	    r33_station_rate(&state,&rate) == 0 && (rate <= 3) == (f->hardware->tx_rate <= 3);
	if (!joining && ((flags & (P_STOP|P_COUNTRY|P_STATE|P_START)) != 0 || (!desired && f->up))) {
		purge_tx(f);
		r33_reports_expire(&f->reports,UINT64_MAX,report_failed,f);
		r33_budget(f->hardware,5000); error = r33_station_quiet(f->hardware);
		enum r33_receive_action action = R33_RECEIVE_STOP;
		if (desired && f->up && (flags & (P_STOP|P_COUNTRY|P_START)) == 0 &&
		    (flags & P_STATE) != 0 && state.state != PIE80211_DRV_S_INIT)
			action = R33_RECEIVE_PAUSE;
		if (error == 0) error = f->hooks.receive(f->hooks.context,action);
	}
	if ((flags & (P_STOP|P_COUNTRY)) != 0 || (!desired && f->up)) {
		f->up = false;
		if (error == 0) {
			for (unsigned i = 0; i < 5 && error == 0; ++i) error = r33_cam_clear(f->hardware,i);
		}
		r33_family_quiesce(f);
	}
	if ((flags & P_COUNTRY) != 0 && error == 0) {
		struct pie80211_drv_chan allowed[14]; size_t count;
		char country[2] = {(char)requested,(char)(requested >> 8)};
		error = channels(f,country,allowed,&count);
		if (error == 0) error = pie80211_drv_channels(f->driver,allowed,count);
		if (error == 0) {
			f->hooks.lock(f->hooks.context);
			memcpy(f->country,country,2);
			f->hooks.unlock(f->hooks.context);
		}
		if (error != 0) r33_family_fault(f,error);
		return;
	}
	if ((flags & P_START) != 0 && desired && error == 0) {
		struct pie80211_drv_chan allowed[14]; size_t count;
		error = channels(f,f->country,allowed,&count);
		if (error == 0) error = f->hooks.channel(f->hooks.context,allowed[0].freq);
		if (error == 0) error = f->hooks.receive(f->hooks.context,R33_RECEIVE_START);
		f->up = error == 0;
		f->hooks.lock(f->hooks.context);
		memset(&f->current,0,sizeof(f->current));
		r33_link_state(&f->link,false,now_ms(f));
		if (error == 0 && epoch == f->epoch && !f->closing && f->desired) { f->published = epoch; pie80211_drv_started_token(f->driver,token,0); }
		f->hooks.unlock(f->hooks.context);
		flags &= ~P_STATE;
	}
	if ((flags & P_STATE) != 0 && error == 0 && desired && f->up) {
		uint32_t refused = PIE80211_PROBLEM_NONE;
		error = r33_domain_permits(f->country,f->factory_country,state.freq);
		if (state.state == PIE80211_DRV_S_INIT) error = 0;
		if (error != 0) refused = PIE80211_PROBLEM_CHANNEL;
		if (joining) r33_budget(f->hardware,2000);
		else if (error == 0 && state.state != PIE80211_DRV_S_INIT) error = f->hooks.channel(f->hooks.context,state.freq);
		bool active = state.state >= PIE80211_DRV_S_AUTH;
		if (!joining && active && error == 0) {
			int ceiling;
			error = r33_domain_transmit(f->country,f->factory_country,state.freq,&ceiling);
			if (error != 0) refused = PIE80211_PROBLEM_CHANNEL;
			if (error == 0) error = r33_station_rate(&state,&f->rate);
			if (refused == PIE80211_PROBLEM_NONE && error != 0) refused = PIE80211_PROBLEM_ASSOCIATION;
			if (error == 0) f->hardware->tx_rate = f->rate;
			if (error == 0) error = r33_station_power(f->hardware,f->country,f->factory_country,ceiling);
		}
		if (error == 0) {
			error = r33_station_state(f->hardware,&state,&f->rate);
			if (error == EINVAL || error == ENOTSUP) refused = PIE80211_PROBLEM_ASSOCIATION;
		}
		if (joining && refused != PIE80211_PROBLEM_NONE) {
			r33_budget(f->hardware,5000);
			int quiet = r33_station_quiet(f->hardware);
			if (quiet != 0) { r33_family_fault(f,quiet); return; }
		}
		if (refused != PIE80211_PROBLEM_NONE) {
			f->hooks.lock(f->hooks.context);
			if (epoch == f->epoch && !f->closing && f->desired) {
				r33_link_state(&f->link,false,now_ms(f));
				memset(&f->current,0,sizeof(f->current));
				pie80211_drv_state_failed(f->driver,refused);
			}
			f->hooks.unlock(f->hooks.context);
			return;
		}
		if (!joining && error == 0 && state.state != PIE80211_DRV_S_INIT) error = f->hooks.receive(f->hooks.context,R33_RECEIVE_START);
		if (!joining && active && error == 0) error = r33_station_transmit(f->hardware,true);
		f->hooks.lock(f->hooks.context);
		if (error == 0 && epoch == f->epoch && !f->closing && f->desired) {
			if (state.state == PIE80211_DRV_S_RUN) r33_link_join(&f->link,state.bssid);
			r33_link_state(&f->link,state.state == PIE80211_DRV_S_RUN,now_ms(f));
			f->current = state; f->published = epoch; pie80211_drv_state_done(f->driver);
			++f->debug.state_done;
			if (state.state == PIE80211_DRV_S_SCAN) ++f->debug.scan_done;
		}
		f->hooks.unlock(f->hooks.context);
	}
	if ((flags & P_EDCA) != 0 && error == 0) {
		uint32_t values[4];
		bool valid = true;
		for (unsigned ac = 0; ac < 4; ++ac) {
			if (edca[ac].aifsn > 15 || edca[ac].ecwmin > edca[ac].ecwmax || edca[ac].ecwmax > 15) { valid = false; break; }
			unsigned slot_us = (f->current.erp & PIE80211_DRV_ERP_SHORT_SLOT) != 0 ? 9 : 20;
			unsigned aifs = 10U+slot_us*edca[ac].aifsn;
			if (aifs > 255) { valid = false; break; }
			values[ac] = (uint32_t)edca[ac].txop << 16 | (uint32_t)edca[ac].ecwmax << 12 |
			    (uint32_t)edca[ac].ecwmin << 8 | aifs;
		}
		if (valid) {
			r33_budget(f->hardware,2000);
			for (unsigned ac = 0; ac < 4; ++ac) {
				unsigned slot = ac == 0 ? 2 : ac == 1 ? 3 : ac == 2 ? 1 : 0;
				r33_write_reg(f->hardware,(uint16_t)(0x500+slot*4),4,values[ac]);
			}
			error = f->hardware->error;
		}
	}
	if (error == 0 && f->hardware->tx_enabled && f->fifo_free != f->fifo_total &&
	    now_ms(f)-f->fifo_read_ms >= FIFO_POLL_MS) error = read_fifo(f);
	if (error == 0 && f->hardware->tx_enabled && f->fifo_free != f->fifo_total &&
	    now_ms(f)-f->fifo_moved_ms >= FIFO_STUCK_MS) {
		r33_budget(f->hardware,500);
		uint32_t empty = r33_read_reg(f->hardware,0x41a,2);
		error = f->hardware->error;
		if (error == 0 && (empty & 0x7ff) != 0x7ff) { fault(f,ETIMEDOUT,PIE80211_RECOVERY_FIRMWARE); return; }
		f->fifo_total = f->fifo_free; f->fifo_moved_ms = now_ms(f);
	}
	if (error != 0) { r33_family_fault(f,error); return; }
	f->hooks.lock(f->hooks.context);
	bool all = (flags & P_KEY) != 0 && f->keys[4].pending;
	f->hooks.unlock(f->hooks.context);
	transmit(f,all ? TX_SLOTS : 8,all);
	if (__atomic_load_n(&f->faulted,__ATOMIC_ACQUIRE)) return;
	if ((flags & P_KEY) != 0) {
		error = install_keys(f,desired && f->current.state == PIE80211_DRV_S_RUN);
	}
	if (error != 0) r33_family_fault(f,error);
	else watch_link(f);
}

static int
family_event(void *arg,const uint8_t *bytes,size_t length)
{
	struct r33_family *f = arg;
	struct r33_tx_status status;
	int error = r33_ccx_status(bytes,length,&status);
	if (error != 0) return error;
	++f->debug.tx_reports;
	if (r33_report_retried(&f->reports,&status)) { ++f->debug.tx_retried; return 0; }
	uint32_t cookie = r33_report_take(&f->reports,&status);
	if (cookie == R33_REPORT_SAMPLE) {
		++f->debug.data_reports;
		if (!status.acked) ++f->debug.data_unacked;
		r33_link_report(&f->link,status.acked,now_ms(f));
		f->debug.report_raw[0] = r33_le32(bytes) | (uint64_t)r33_le32(bytes+4) << 32;
		f->debug.report_raw[1] = r33_le32(bytes+8) | (uint64_t)r33_le32(bytes+12) << 32;
		return 0;
	}
	if (cookie == 0) ++f->debug.tx_unmatched;
	else if (!status.acked) ++f->debug.tx_report_failed;
	if (cookie != 0) pie80211_drv_tx_done(f->driver,cookie,status.acked);
	return 0;
}

static int
family_input(void *arg,const struct r33_rx_frame *packet)
{
	struct r33_family *f = arg;
	struct pie80211_drv_rx metadata = {0};
	if (f->events_only || !f->up || __atomic_load_n(&f->closing,__ATOMIC_ACQUIRE) ||
	    r33_domain_permits(f->country,f->factory_country,packet->frequency) != 0) {
		++f->debug.rx_state; return ENETDOWN;
	}
	const uint8_t *frame = packet->data;
	if ((frame[0] & 12) == 8 && f->current.state < PIE80211_DRV_S_AUTH) {
		++f->debug.rx_state; return ENETDOWN;
	}
	if ((frame[1] & 0x40) != 0) {
		unsigned header = (frame[0] & 0x8c) == 0x88 ? 26 : 24;
		if (!packet->decrypted || (frame[0] & 12) != 8 || packet->length < header+16) { ++f->debug.rx_key; return EACCES; }
		bool group = (frame[4] & 1) != 0;
		if ((frame[header+3] & 0x20) == 0 || (!group && (frame[header+3] >> 6) != 0)) { ++f->debug.rx_key; return EACCES; }
		unsigned slot = group ? frame[header+3] >> 6 : 4;
		f->hooks.lock(f->hooks.context); metadata.key_generation = f->active_key[slot]; f->hooks.unlock(f->hooks.context);
		if (metadata.key_generation == 0) { ++f->debug.rx_key; return EACCES; }
		metadata.flags = PIE80211_DRV_RX_DECRYPTED | PIE80211_DRV_RX_KEY_GENERATION;
		if (group) metadata.flags |= PIE80211_DRV_RX_GROUP_KEY;
	}
	struct pie80211_mbuf *m = pie80211_m_frombuf(packet->data,packet->length,0);
	if (m == NULL) { ++f->debug.rx_alloc; return ENOMEM; }
	metadata.freq = packet->frequency; metadata.rssi = packet->rssi; metadata.tstamp = packet->timestamp;
	f->hooks.lock(f->hooks.context);
	bool deliver = !f->closing && f->desired && f->epoch == f->published;
	if (deliver) pie80211_drv_input(f->driver,m,&metadata);
	if (deliver) {
		++f->debug.rx_to_family;
		if (frame[0] == 0x80 || frame[0] == 0x50) ++f->debug.rx_beacons;
		uint64_t now = now_ms(f);
		bool joined = f->current.state == PIE80211_DRV_S_RUN && memcmp(frame+10,f->current.bssid,6) == 0;
		if (joined) r33_link_beacon(&f->link,now);
		size_t body = frame_body(frame);
		if (joined && (frame[0] & 12) == 8 && (frame[1] & 3) == 2 && packet->length > body &&
		    (f->active_key[4] == 0 || (frame[1] & 0x40) != 0) &&
		    r33_link_is_service(frame+body,packet->length-body,(frame[4] & 1) != 0,f->hardware->logical+0x108))
			r33_link_served(&f->link);
		if ((frame[0] == 0x80 || frame[0] == 0x50) && f->current.state == PIE80211_DRV_S_RUN &&
		    memcmp(frame+16,f->current.bssid,6) == 0) {
			++f->debug.rx_bss_beacons; f->debug.last_beacon_ms = now;
		} else if ((frame[0] & 12) == 8 && (frame[4] & 1) == 0) {
			if (packet->length > body && r33_link_is_answer(frame+body,packet->length-body)) r33_link_answer(&f->link,now);
			++f->debug.rx_unicast; f->debug.last_unicast_ms = now;
			uint16_t sequence = r33_le16(frame+22);
			if ((frame[1] & 8) != 0) {
				++f->debug.rx_retried;
				if (sequence == f->last_sequence) ++f->debug.rx_repeated;
			}
			f->last_sequence = sequence;
		} else if ((frame[0] & 12) == 8) {
			++f->debug.rx_group; f->debug.last_group_ms = now;
		}
		if (frame[0] == 0xb0) ++f->debug.rx_auth;
		if (frame[0] == 0x10 || frame[0] == 0x30) ++f->debug.rx_assoc;
	} else ++f->debug.rx_epoch;
	f->hooks.unlock(f->hooks.context);
	if (!deliver) pie80211_m_freem(m);
	return deliver ? 0 : ENETDOWN;
}

void
r33_family_input(struct r33_family *f,const struct r33_rx_slot *slot)
{
	if (__atomic_load_n(&f->faulted,__ATOMIC_ACQUIRE) || __atomic_load_n(&f->closing,__ATOMIC_ACQUIRE)) return;
	(void)r33_rx_parse_full(slot->bytes,slot->length,slot->frequency,&f->stats,family_input,family_event,f);
}

void
r33_family_input_since(struct r33_family *f,const struct r33_rx_slot *slot,uint32_t since)
{
	if (!slot->timed) { r33_family_input(f,slot); return; }
	if (__atomic_load_n(&f->faulted,__ATOMIC_ACQUIRE) || __atomic_load_n(&f->closing,__ATOMIC_ACQUIRE)) return;
	(void)r33_rx_parse_since(slot->bytes,slot->length,slot->frequency,since,&f->stats,family_input,family_event,f);
}

void
r33_family_events(struct r33_family *f,const struct r33_rx_slot *slot)
{
	f->events_only = true;
	r33_family_input(f,slot);
	f->events_only = false;
}

bool r33_family_held(const struct r33_family *f) { return f->held; }
const struct r33_rx_stats *r33_family_stats(struct r33_family *f) { return &f->stats; }

void
r33_family_snapshot(struct r33_family *f,struct r33_worker_stats *worker,struct r33_rx_stats *rx)
{
	f->hooks.lock(f->hooks.context);
	*worker = f->debug; *rx = f->stats;
	worker->state = (uint32_t)f->current.state; worker->frequency = f->hardware->frequency;
	worker->reports_poisoned = 0;
	for (unsigned i = 0; i < R33_REPORT_IDS; ++i) worker->reports_poisoned += f->reports.entry[i].poisoned ? 1 : 0;
	f->hooks.unlock(f->hooks.context);
}

void
r33_family_close(struct r33_family *f)
{
	f->hooks.lock(f->hooks.context);
	++f->epoch; __atomic_store_n(&f->closing,1,__ATOMIC_RELEASE); f->desired = 0;
	f->hooks.unlock(f->hooks.context);
}

void
r33_family_delete(struct r33_family *f)
{
	if (f == NULL) return;
	r33_family_close(f);
	r33_family_quiesce(f);
	pie80211_drv_detach(f->driver);
	struct r33_hooks hooks = f->hooks;
	wipe(f,sizeof(*f));
	hooks.release(hooks.context,f,sizeof(*f));
}
