/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <pie/sdio.h>
#include <pie80211/driver.h>
#include <pie80211/family.h>
#include <pie80211/ioctl.h>
#include "regulatory/rtw88_regulatory.h"
#include "rtw88.h"
#include "rtw88_os.h"

#define P_START 0x01
#define P_STOP 0x02
#define P_STATE 0x04
#define P_KEY 0x08
#define P_DELETE_KEY 0x10
#define P_COUNTRY 0x20
#define P_EDCA 0x40
#define P_RESET 0x80
#define P_HOST_RESET 0x100
#define P_DISCONNECT 0x200
#define P_BA 0x400
#define P_BA_STOP 0x800
#define RESET_WAIT_US 2000000
#define TX_QUEUE_SIZE 64
#define TX_QUEUE_HIGH 48
#define TX_QUEUE_LOW 16
#define TX_REPORT_SIZE 63
#define LEAVE_REPORT_ID 0xfc
#define LEAVE_FRAME_SIZE 26
#define LEAVE_TIMEOUT_NS UINT64_C(100000000)
#define LEAVE_POLLS 20
#define REPORT_TIMEOUT_NS UINT64_C(1000000000)
#define RECOVERY_WINDOW_NS UINT64_C(60000000000)
#define TX_STALL_NS UINT64_C(2000000000)
#define TX_DRAIN_NS (2 * TX_STALL_NS)
#define BEACON_WAIT_NS UINT64_C(8000000000)
#define LISTEN_WAIT_NS UINT64_C(1000000000)
#define RETRY_STEPS 13

struct rtw88_queued {
	struct pie80211_mbuf *m;
	struct pie80211_drv_tx tx;
	uint64_t key_epoch;
};
struct rtw88_report {
	uint32_t cookie;
	uint64_t deadline;
};
/* Whether frames are sent. Only open_transmit() opens the chip's queues, and only when this is open. */
enum sending {
	SEND_CLOSED,	/* the access point announced another channel: not before the next authentication */
	SEND_LISTEN,	/* not before the access point is heard */
	SEND_OPEN
};
struct rtw88_pie {
	struct rtw88_hw hw;
	struct pie_sdio_func *function;
	struct rtw88_os *os;
	struct pie80211_drv *driver;
	int (*attach_done)(void *, struct pie80211_drv *, int);
	void *attach_owner;
	uint8_t *firmware;
	size_t firmware_size;
	unsigned int generation;
	unsigned int pending;
	unsigned int epoch;
	uint64_t key_epoch;
	uint64_t hardware_key_epoch;
	uint64_t hardware_key_generation;
	unsigned int tx_head;
	unsigned int tx_count;
	unsigned int report_next;
	unsigned int retries;
	unsigned int retry_step;
	uint64_t last_failure;
	uint64_t retry_at;
	uint64_t tx_drain_deadline;	/* by open_clock(), as tx_since */
	uint64_t tx_since[5];
	uint64_t clocked;
	uint64_t waited;	/* the time in which sending waited for the access point */
	uint32_t tx_idle[3];
	uint32_t tx_last[3];
	unsigned int host_generation;
	bool ready;
	bool attach_pending;
	bool closing;
	bool desired_up;
	bool up;
	bool paused;
	bool function_enabled;
	bool interrupt_registered;
	bool reset_registered;
	bool faulted;
	bool fault_recovery;
	bool retrying;
	bool quiet;
	bool reset_on_start;
	bool tx_draining;
	bool media_connected;
	bool joined;	/* peer is the access point */
	uint8_t peer[6];
	int8_t signal;
	uint64_t heard;
	uint64_t heard_at;	/* the same, by the clock that goes on in a sleep */
	enum sending send;
	bool listen;	/* the channel is one to listen on before sending */
	bool answered;	/* the access point was heard */
	bool calibrate;	/* once the access point is heard */
	bool switching;	/* the access point announces another channel */
	bool discard;	/* the next reset only empties the chip's queues */
	bool leave_ready;
	bool leave_waiting;
	bool leave_done;
	bool leave_acked;
	unsigned int leave_generation;
	uint8_t leave_frame[LEAVE_FRAME_SIZE];
	uint8_t data_rate;
	uint8_t basic_rate;
	uint8_t rate_id;
	uint32_t rate_mask;
	bool short_gi;
	uint32_t ba_generation[16];
	char country[2];
	char hardware_country[2];
	char pending_country[2];
	uint32_t icv_errors;
	struct pie80211_drv_state state;
	struct pie80211_drv_key key;
	struct pie80211_drv_edca edca[4];
	struct rtw88_queued queue[TX_QUEUE_SIZE];
	struct rtw88_report reports[TX_REPORT_SIZE];
	uint8_t frame[RTW88_MAX_FRAME];
};

static void worker(void *arg);

static void
wipe(void *buf, size_t len)
{
	volatile uint8_t *p = buf;
	while (len-- != 0)
		*p++ = 0;
}

static int
read_byte(void *arg, uint32_t addr, uint8_t *value)
{
	struct rtw88_pie *pie = arg;
	int error = pie_sdio_read1(pie->function, 1, addr, value);
	if (error != 0 && !pie->quiet)
		rtw88_os_failure("CMD52 read", addr, error);
	return error;
}

static int
write_byte(void *arg, uint32_t addr, uint8_t value)
{
	struct rtw88_pie *pie = arg;
	int error = pie_sdio_write1(pie->function, 1, addr, value);
	if (error != 0 && !pie->quiet)
		rtw88_os_failure("CMD52 write", addr, error);
	return error;
}

static int
read_bytes(void *arg, uint32_t addr, void *buf, size_t len, bool incr)
{
	struct rtw88_pie *pie = arg;
	int error = pie_sdio_read(pie->function, addr, buf, len, incr);
	if (error != 0 && !pie->quiet)
		rtw88_os_failure("CMD53 read", addr, error);
	return error;
}

static int
write_bytes(void *arg, uint32_t addr, const void *buf, size_t len, bool incr)
{
	struct rtw88_pie *pie = arg;
	int error = pie_sdio_write(pie->function, addr, buf, len, incr);
	if (error != 0 && !pie->quiet)
		rtw88_os_failure("CMD53 write", addr, error);
	return error;
}

static void
delay(void *arg, unsigned int usec)
{
	(void)arg;
	rtw88_os_delay(usec);
}

static void
interrupt(void *arg)
{
	struct rtw88_pie *pie = arg;
	if (pie_sdio_generation(pie->function) == pie->generation)
		(void)rtw88_irq_mask(&pie->hw, 0);
	rtw88_os_kick(pie->os);
}

static void
reset(void *arg)
{
	struct rtw88_pie *pie = arg;
	rtw88_os_lock(pie->os);
	if (!pie->closing) {
		pie->pending |= P_HOST_RESET;
		pie->host_generation = pie_sdio_generation(pie->function);
		memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	}
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
pause_transmit(struct rtw88_pie *pie)
{
	rtw88_write8(&pie->hw, 0x0522, 0xff);
	pie->hw.tx_paused = true;
}

static bool
heard_lately(const struct rtw88_pie *pie)
{
	return rtw88_os_continuous() - pie->heard_at < LISTEN_WAIT_NS;
}

/* A clock that stands still while sending waits for the access point. */
static uint64_t
open_clock(struct rtw88_pie *pie)
{
	uint64_t now = rtw88_os_now();
	if (pie->send == SEND_LISTEN)
		pie->waited += now - pie->clocked;
	pie->clocked = now;
	return now - pie->waited;
}

static void
wait_transmit(struct rtw88_pie *pie)
{
	(void)open_clock(pie);
	pie->answered = false;
	pie->send = SEND_LISTEN;
	pause_transmit(pie);
}

static void
open_transmit(struct rtw88_pie *pie)
{
	if (pie->send != SEND_OPEN || pie->switching)
		return;
	if (pie->listen && !heard_lately(pie)) {
		wait_transmit(pie);
		return;
	}
	rtw88_write8(&pie->hw, 0x0522, 0);
	pie->hw.tx_paused = false;
}

static int
initialize(struct rtw88_pie *pie)
{
	struct pie_rtw_reg_channel channels[PIE80211_DRV_MAXCHAN];
	char hardware_country[2];
	size_t count;
	int error;
	pie->hw.error = 0;
	pie->hw.failed_register = 0;
	pie->hw.powered = false;
	pie->hw.firmware_ready = false;
	pie->hw.key_valid = false;
	pie->hw.tx_free_valid = false;
	memset(pie->tx_since, 0, sizeof(pie->tx_since));
	pie->tx_drain_deadline = 0;
	pie->waited = 0;
	pie->clocked = rtw88_os_now();
	pie->media_connected = false;
	pie->send = SEND_OPEN;
	pie->joined = pie->switching = pie->discard = false;
	pie->listen = pie->answered = pie->calibrate = false;
	pie->rate_mask = 0;
	rtw88_os_lock(pie->os);
	pie->tx_draining = false;
	pie->hardware_key_epoch = 0;
	pie->hardware_key_generation = 0;
	memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	pie->leave_ready = false;
	rtw88_os_unlock(pie->os);
	pie->leave_waiting = pie->leave_done = false;
	pie->hw.rx_addr = 0;
	pie->hw.rx_stopped = false;
	pie->hw.rx_was_enabled = false;
	pie->report_next = 0;
	memcpy(pie->hw.country, pie->country, sizeof(pie->country));
	pie->hw.io.max_request = pie_sdio_max_request(pie->function);
	pie->hw.io.block_size = pie_sdio_block_size(pie->function);
	pie->hw.uhs = pie_sdio_is_uhs(pie->function);
	pie->generation = pie_sdio_generation(pie->function);
	if (pie->generation == 0 || pie->hw.io.max_request < 512)
		return ENXIO;
	error = rtw88_power(&pie->hw, true);
	if (error != 0 && !pie->quiet)
		rtw88_os_failure("power", pie->hw.failed_register, error);
	if (error == 0) {
		error = rtw88_download_firmware(&pie->hw, pie->firmware, pie->firmware_size);
		if (error != 0 && !pie->quiet)
			rtw88_os_failure("firmware", pie->hw.failed_register, error);
	}
	if (error == 0) {
		error = rtw88_read_efuse(&pie->hw);
		if (error != 0 && !pie->quiet)
			rtw88_os_failure("efuse", pie->hw.failed_register, error);
	}
	if (error == 0) {
		error = rtw88_country_decode(pie->hw.efuse + 0xcb, hardware_country);
		if (error != 0)
			return error;
		if (hardware_country[0] != 0) {
			error = pie_rtw_reg_lookup(hardware_country, channels, PIE80211_DRV_MAXCHAN, &count);
			if (error != 0 || count == 0)
				return EOPNOTSUPP;
		}
		if (pie->ready && memcmp(hardware_country,pie->hardware_country,2) != 0)
			return EIO;
		if (!pie->ready)
			memcpy(pie->hardware_country,hardware_country,2);
	}
	if (error == 0)
		error = rtw88_mac_init(&pie->hw);
	if (error == 0)
		error = rtw88_phy_init(&pie->hw);
	if (error == 0)
		error = rtw88_key_clear(&pie->hw);
	if (error == 0)
		error = rtw88_tx_free(&pie->hw, pie->tx_idle);
	memcpy(pie->tx_last, pie->tx_idle, sizeof(pie->tx_last));
	memset(pie->hw.tx_used, 0, sizeof(pie->hw.tx_used));
	pause_transmit(pie);
	return error != 0 ? error : pie->hw.error;
}

static void
start_card(struct rtw88_pie *pie, bool reset_start)
{
	rtw88_os_lock(pie->os);
	if (pie->faulted) {
		if (pie80211_drv_start_is_automatic(pie->driver)) {
			pie80211_drv_fault(pie->driver, 1);
			rtw88_os_unlock(pie->os);
			return;
		}
		pie80211_drv_fault(pie->driver, 0);
		pie->fault_recovery = true;
	}
	if (reset_start || pie->faulted) {
		pie->paused = true;
		pie->reset_on_start = true;
		pie->epoch++;
		pie->leave_ready = false;
		pie->leave_generation = 0;
		memset(pie->leave_frame, 0, sizeof(pie->leave_frame));
		pie->pending &= P_COUNTRY;
		wipe(&pie->key, sizeof(pie->key));
	}
	pie->desired_up = true;
	pie->pending |= P_START;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
start(void *arg)
{
	start_card(arg, false);
}

static void
reset_start(void *arg)
{
	start_card(arg, true);
}

static void
stop(void *arg)
{
	struct rtw88_pie *pie = arg;
	rtw88_os_lock(pie->os);
	pie->desired_up = false;
	pie->fault_recovery = false;
	if (pie->faulted)
		pie->reset_on_start = true;
	memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	pie->pending |= P_STOP;
	pie->paused = true;
	pie->epoch++;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
set_state(void *arg, const struct pie80211_drv_state *state)
{
	struct rtw88_pie *pie = arg;
	rtw88_os_lock(pie->os);
	if (pie->state.state == PIE80211_DRV_S_RUN && state->state != PIE80211_DRV_S_RUN) {
		pie->pending |= P_DISCONNECT;
		memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	}
	pie->state = *state;
	pie->epoch++;
	pie->pending |= P_STATE;
	pie->paused = true;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
set_key(void *arg, const struct pie80211_drv_key *key)
{
	struct rtw88_pie *pie = arg;
	rtw88_os_lock(pie->os);
	pie->key = *key;
	pie->key_epoch++;
	pie->pending |= P_KEY;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
delete_key(void *arg, const struct pie80211_drv_key *key)
{
	struct rtw88_pie *pie = arg;
	(void)key;
	rtw88_os_lock(pie->os);
	wipe(&pie->key, sizeof(pie->key));
	pie->key_epoch++;
	pie->pending &= ~P_KEY;
	pie->pending |= P_DELETE_KEY;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
set_edca(void *arg, const struct pie80211_drv_edca edca[4])
{
	struct rtw88_pie *pie = arg;
	rtw88_os_lock(pie->os);
	memcpy(pie->edca, edca, sizeof(pie->edca));
	pie->pending |= P_EDCA;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static void
set_ba(void *arg, const struct pie80211_drv_ba *ba)
{
	struct rtw88_pie *pie = arg;

	if (ba->tid >= 16 || ba->generation == 0 || ba->winsize > 64)
		return;
	rtw88_os_lock(pie->os);
	if (pie->closing || !pie->desired_up || pie->state.state != PIE80211_DRV_S_RUN) {
		rtw88_os_unlock(pie->os);
		return;
	}
	if (ba->winsize != 0)
		pie->ba_generation[ba->tid] = ba->generation;
	else if (pie->ba_generation[ba->tid] == ba->generation) {
		pie->ba_generation[ba->tid] = 0;
		pie->pending |= P_BA_STOP;
	}
	pie->pending |= P_BA;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

static int
transmit(void *arg, struct pie80211_mbuf *m, const struct pie80211_drv_tx *tx)
{
	struct rtw88_pie *pie = arg;
	uint8_t leave_frame[LEAVE_FRAME_SIZE];
	unsigned int at;
	bool full, leave = (tx->flags & PIE80211_DRV_TX_LEAVE) != 0;
	int error = 0;
	if (leave && (tx->flags != (PIE80211_DRV_TX_MGMT | PIE80211_DRV_TX_LEAVE) ||
	    pie80211_m_pktlen(m) != sizeof(leave_frame) ||
	    pie80211_m_tobuf(m, leave_frame, sizeof(leave_frame)) != sizeof(leave_frame) ||
	    leave_frame[0] != 0xa0 || (leave_frame[1] & 0x40) != 0 ||
	    leave_frame[24] != 8 || leave_frame[25] != 0)) {
		pie80211_m_freem(m);
		return EINVAL;
	}
	rtw88_os_lock(pie->os);
	if (pie->closing || pie->faulted || !pie->desired_up || pie->reset_on_start ||
	    (pie->paused && !(leave && pie->tx_draining)))
		error = ENETDOWN;
	else if (leave) {
		if (!pie->up || !pie->media_connected || pie->state.state != PIE80211_DRV_S_RUN ||
		    memcmp(leave_frame + 4, pie->state.bssid, 6) != 0 ||
		    memcmp(leave_frame + 16, pie->state.bssid, 6) != 0)
			error = ENETDOWN;
		else {
			memcpy(pie->leave_frame, leave_frame, sizeof(leave_frame));
			pie->leave_generation = pie->generation;
			pie->leave_ready = true;
			pie->paused = true;
		}
	} else if (pie->tx_count == TX_QUEUE_SIZE)
		error = ENOBUFS;
	if (error == 0 && !leave) {
		at = (pie->tx_head + pie->tx_count) % TX_QUEUE_SIZE;
		pie->queue[at].m = m;
		pie->queue[at].tx = *tx;
		pie->queue[at].key_epoch = pie->key_epoch;
		pie->tx_count++;
	}
	full = pie->tx_count >= TX_QUEUE_HIGH;
	rtw88_os_unlock(pie->os);
	if (error != 0) {
		if ((tx->flags & PIE80211_DRV_TX_STATUS) != 0 && tx->cookie != 0)
			pie80211_drv_tx_done(pie->driver, tx->cookie, 0);
		pie80211_m_freem(m);
	} else if (leave)
		pie80211_m_freem(m);
	if (full)
		pie80211_drv_tx_flow(pie->driver, 1);
	if (!leave || error != 0)
		rtw88_os_kick(pie->os);
	return error;
}

static int
policy_channels(struct rtw88_pie *pie, const char country[2],
    struct pie_rtw_reg_channel channels[PIE80211_DRV_MAXCHAN], size_t *count)
{
	struct pie_rtw_reg_channel board;
	size_t at, kept = 0;
	int error = pie_rtw_reg_lookup(country, channels, PIE80211_DRV_MAXCHAN, count);
	if (error != 0)
		return error;
	for (at = 0; at < *count; at++) {
		if ((channels[at].freq < 3000 && !pie->hw.board->band_2g.supported) ||
		    (channels[at].freq > 5000 && !pie->hw.board->band_5g.supported))
			continue;
		channels[kept++] = channels[at];
	}
	*count = kept;
	kept = 0;
	if (pie->hardware_country[0] != 0) {
		for (at = 0; at < *count; at++) {
			error = pie_rtw_reg_find(pie->hardware_country, channels[at].freq, &board);
			if (error == EINVAL)
				return EOPNOTSUPP;
			if (error != 0)
				continue;
			channels[kept] = channels[at];
			if (channels[kept].max_eirp_mbm > board.max_eirp_mbm)
				channels[kept].max_eirp_mbm = board.max_eirp_mbm;
			channels[kept].listen |= board.listen;
			kept++;
		}
		*count = kept;
	}
	return *count != 0 ? 0 : EOPNOTSUPP;
}

static int
policy_channel(struct rtw88_pie *pie, uint16_t freq, struct pie_rtw_reg_channel *channel)
{
	struct pie_rtw_reg_channel board;
	int error = pie_rtw_reg_find(pie->country, freq, channel);
	if (error == 0 && pie->hardware_country[0] != 0) {
		error = pie_rtw_reg_find(pie->hardware_country, freq, &board);
		if (error == 0 && channel->max_eirp_mbm > board.max_eirp_mbm)
			channel->max_eirp_mbm = board.max_eirp_mbm;
		if (error == 0)
			channel->listen |= board.listen;
	}
	return error;
}

static uint16_t
channel_flags(const struct pie_rtw_reg_channel *channel)
{
	return (uint16_t)((channel->freq < 3000 ? PIE80211_DRV_CHAN_2GHZ : PIE80211_DRV_CHAN_5GHZ) |
	    (channel->listen != 0 ? PIE80211_DRV_CHAN_PASSIVE | PIE80211_DRV_CHAN_LISTEN : 0));
}

static int
set_country(void *arg, const char country[2])
{
	struct rtw88_pie *pie = arg;
	struct pie_rtw_reg_channel channels[PIE80211_DRV_MAXCHAN];
	size_t count;
	int error = policy_channels(pie, country, channels, &count);
	if (error != 0)
		return error;
	if (count == 0)
		return EOPNOTSUPP;
	rtw88_os_lock(pie->os);
	if (pie->closing || pie->faulted) {
		rtw88_os_unlock(pie->os);
		return ENETDOWN;
	}
	/* In force already, and no other one is on its way. */
	if ((pie->pending & P_COUNTRY) == 0 && memcmp(pie->country, country, sizeof(pie->country)) == 0) {
		rtw88_os_unlock(pie->os);
		return 0;
	}
	memcpy(pie->pending_country, country, sizeof(pie->pending_country));
	pie->pending |= P_COUNTRY;
	pie->paused = true;
	pie->epoch++;
	rtw88_os_unlock(pie->os);
	pie80211_drv_tx_flow(pie->driver, 1);
	rtw88_os_kick(pie->os);
	return 0;
}

static const struct pie80211_drv_ops operations = {
	start, stop, set_state, set_key, delete_key, set_edca, transmit, set_country, set_ba,
	reset_start
};

static void
purge_transmit(struct rtw88_pie *pie)
{
	struct rtw88_queued queued;
	unsigned int i;
	for (;;) {
		rtw88_os_lock(pie->os);
		if (pie->tx_count == 0) {
			rtw88_os_unlock(pie->os);
			break;
		}
		queued = pie->queue[pie->tx_head];
		pie->tx_head = (pie->tx_head + 1) % TX_QUEUE_SIZE;
		pie->tx_count--;
		rtw88_os_unlock(pie->os);
		if ((queued.tx.flags & PIE80211_DRV_TX_STATUS) != 0 && queued.tx.cookie != 0)
			pie80211_drv_tx_done(pie->driver, queued.tx.cookie, 0);
		pie80211_m_freem(queued.m);
	}
	for (i = 0; i < TX_REPORT_SIZE; i++) {
		if (pie->reports[i].cookie != 0)
			pie80211_drv_tx_done(pie->driver, pie->reports[i].cookie, 0);
		pie->reports[i].cookie = 0;
	}
}

/* Notes a frame of the access point. */
static bool
note_peer(struct rtw88_pie *pie, const struct rtw88_rx_packet *packet)
{
	if (!pie->joined || packet->len < 16 || memcmp(packet->data + 10, pie->peer, 6) != 0)
		return false;
	pie->heard = rtw88_os_now();
	pie->heard_at = rtw88_os_continuous();
	if (packet->rssi != 0)
		pie->signal = packet->rssi;
	if (rtw88_switch_announced(packet->data, packet->len, pie->peer))
		pie->switching = true;
	else if (pie->media_connected ||
	    (packet->len >= 36 && (packet->data[0] == 0x80 || packet->data[0] == 0x50)))
		pie->answered = true;
	return true;
}

static int
receive(void *arg, const struct rtw88_rx_packet *packet)
{
	struct rtw88_pie *pie = arg;
	struct pie80211_drv_rx rx;
	struct pie80211_mbuf *m;
	uint8_t sequence, mac_id, rate;
	bool acked, short_gi, peer;
	if (packet->c2h) {
		if (rtw88_tx_report(packet->data, packet->len, &sequence, &acked) == 0) {
			unsigned int slot = sequence >> 2;
			if (sequence == LEAVE_REPORT_ID && pie->leave_waiting) {
				pie->leave_done = true;
				pie->leave_acked = acked;
			} else if (slot < TX_REPORT_SIZE && pie->reports[slot].cookie != 0) {
				pie80211_drv_tx_done(pie->driver, pie->reports[slot].cookie, acked);
				pie->reports[slot].cookie = 0;
			}
		}
		if (rtw88_ra_report(packet->data, packet->len, &mac_id, &rate, &short_gi) == 0 &&
		    mac_id == 0 && rate <= RTW88_RATE_MCS7 && pie->media_connected &&
		    (rate < RTW88_RATE_MCS0 || !short_gi || pie->short_gi) &&
		    (pie->rate_mask & RTW88_BIT(rate)) != 0) {
			rtw88_os_lock(pie->os);
			if (pie->desired_up && pie->up && pie->state.state == PIE80211_DRV_S_RUN &&
			    (pie->pending & (P_STOP | P_STATE | P_COUNTRY | P_RESET | P_HOST_RESET | P_DISCONNECT)) == 0) {
				pie->data_rate = rate;
				pie80211_drv_tx_rate(pie->driver, pie->state.bssid,
				    rate < RTW88_RATE_MCS0 ? rtw88_legacy_rate(rate) :
				    (uint8_t)(PIE80211_DRV_RATE_MCS | (rate - RTW88_RATE_MCS0) |
				    (short_gi ? PIE80211_DRV_RATE_SGI : 0)));
			}
			rtw88_os_unlock(pie->os);
		}
		return 0;
	}
	if (packet->icv_error) {
		pie->icv_errors++;
		return 0;
	}
	if (!pie->up || (packet->decrypted && !pie->hw.key_valid))
		return 0;
	peer = note_peer(pie, packet);
	m = pie80211_m_frombuf(packet->data, packet->len, 0);
	if (m == NULL)
		return 0;
	memset(&rx, 0, sizeof(rx));
	rx.freq = packet->freq;
	/* The chip measures the signal once for all frames that come together. */
	rx.rssi = packet->rssi != 0 ? packet->rssi : peer ? pie->signal : -100;
	rx.tstamp = packet->timestamp;
	if (packet->decrypted) {
		rx.flags = PIE80211_DRV_RX_DECRYPTED | PIE80211_DRV_RX_KEY_GENERATION;
		rx.key_generation = pie->hardware_key_generation;
	}
	pie80211_drv_input(pie->driver, m, &rx);
	return 0;
}

static int
receive_leave(void *arg, const struct rtw88_rx_packet *packet)
{
	if (packet->c2h)
		return receive(arg, packet);
	if (!packet->icv_error)
		(void)note_peer(arg, packet);
	return 0;
}

static void
close_transmit(struct rtw88_pie *pie)
{
	pie->switching = pie->answered = pie->joined = false;
	pie->send = SEND_CLOSED;
	pause_transmit(pie);
}

static int
finish_leave(struct rtw88_pie *pie)
{
	struct rtw88_tx_packet tx = {0};
	uint8_t frame[LEAVE_FRAME_SIZE];
	unsigned int generation, poll;
	uint64_t deadline, now;
	bool ready, sent = false;
	int error = ETIMEDOUT;

	rtw88_os_lock(pie->os);
	ready = pie->leave_ready;
	pie->leave_ready = false;
	generation = pie->leave_generation;
	memcpy(frame, pie->leave_frame, sizeof(frame));
	rtw88_os_unlock(pie->os);
	if (!ready || !pie->up || !pie->hw.firmware_ready || pie->hw.error != 0 ||
	    generation != pie->generation || pie_sdio_generation(pie->function) != generation)
		return 0;
	error = rtw88_rx_drain(&pie->hw, receive, pie);
	if (error != 0)
		return error;
	if (pie->switching)
		close_transmit(pie);
	if (pie->send != SEND_OPEN)
		return 0;
	error = ETIMEDOUT;
	deadline = rtw88_os_now() + LEAVE_TIMEOUT_NS;
	tx.qsel = 18;
	tx.rate = pie->basic_rate;
	tx.report = true;
	tx.report_id = LEAVE_REPORT_ID;
	pie->leave_done = pie->leave_acked = false;
	if (pie->hw.tx_paused)
		open_transmit(pie);
	if (pie->hw.error != 0)
		return pie->hw.error;
	for (poll = 0; poll < LEAVE_POLLS && rtw88_os_now() < deadline; poll++) {
		if (pie_sdio_generation(pie->function) != generation) {
			error = ENXIO;
			break;
		}
		error = rtw88_rx_drain(&pie->hw, receive_leave, pie);
		if (error != 0)
			break;
		if (pie->switching) {
			pie->leave_waiting = false;
			close_transmit(pie);
			return 0;
		}
		if (sent && pie->leave_done) {
			pie->leave_waiting = false;
			if (!pie->leave_acked)
				rtw88_os_failure("leave no ack", 0, EHOSTUNREACH);
			return 0;
		}
		if (!sent && (pie->send != SEND_OPEN || (pie->listen && !heard_lately(pie))))
			return 0;
		if (!sent) {
			error = rtw88_tx_descriptor(pie->hw.scratch, sizeof(pie->hw.scratch), frame, sizeof(frame), &tx);
			if (error != 0)
				break;
			memcpy(pie->hw.scratch + RTW88_TXDESC, frame, sizeof(frame));
			pie->leave_waiting = true;
			error = rtw88_write_port(&pie->hw, tx.qsel, pie->hw.scratch, sizeof(frame) + RTW88_TXDESC, true);
			if (error != 0 && error != EAGAIN)
				break;
			sent = error == 0;
			if (!sent)
				pie->leave_waiting = false;
		}
		error = ETIMEDOUT;
		now = rtw88_os_now();
		if (now >= deadline || deadline - now < UINT64_C(5000000))
			break;
		rtw88_os_delay(5000);
	}
	pie->leave_waiting = false;
	return error;
}

static int
send_queued(struct rtw88_pie *pie)
{
	struct rtw88_queued queued;
	struct rtw88_tx_packet tx;
	size_t len;
	unsigned int processed, slot = 0, scanned;
	int error;
	for (processed = 0; processed < 8; processed++) {
		rtw88_os_lock(pie->os);
		if (pie->tx_count == 0 || pie->pending != 0 || pie->paused || pie->send != SEND_OPEN || !pie->desired_up) {
			rtw88_os_unlock(pie->os);
			return 0;
		}
		queued = pie->queue[pie->tx_head];
		if (((queued.tx.flags & PIE80211_DRV_TX_HW_KEY) != 0 &&
		    (!pie->hw.key_valid || queued.key_epoch != pie->hardware_key_epoch)) ||
		    ((queued.tx.flags & PIE80211_DRV_TX_AMPDU) != 0 &&
		    (queued.tx.tid >= 16 || queued.tx.ba_generation == 0 ||
		    queued.tx.ba_generation != pie->ba_generation[queued.tx.tid]))) {
			pie->tx_head = (pie->tx_head + 1) % TX_QUEUE_SIZE;
			pie->tx_count--;
			rtw88_os_unlock(pie->os);
			if ((queued.tx.flags & PIE80211_DRV_TX_STATUS) != 0 && queued.tx.cookie != 0)
				pie80211_drv_tx_done(pie->driver, queued.tx.cookie, 0);
			pie80211_m_freem(queued.m);
			continue;
		}
		rtw88_os_unlock(pie->os);
		len = pie80211_m_pktlen(queued.m);
		if (len > sizeof(pie->frame) || len < 24)
			return EMSGSIZE;
		if (pie80211_m_tobuf(queued.m, pie->frame, sizeof(pie->frame)) != (int)len)
			return EINVAL;
		memset(&tx, 0, sizeof(tx));
		tx.qsel = (queued.tx.flags & PIE80211_DRV_TX_MGMT) != 0 ? 18 : queued.tx.tid;
		tx.rate_adapt = pie->media_connected &&
		    (queued.tx.flags & (PIE80211_DRV_TX_MGMT | PIE80211_DRV_TX_STATUS)) == 0 &&
		    (pie->frame[0] & 0x0c) == 0x08 && (pie->frame[0] & 0x40) == 0;
		tx.rate = tx.rate_adapt ? pie->data_rate : pie->basic_rate;
		tx.rate_id = tx.rate_adapt ? pie->rate_id : 0;
		tx.no_ack = (queued.tx.flags & PIE80211_DRV_TX_NO_ACK) != 0;
		tx.ampdu = tx.rate_adapt && !tx.no_ack && pie->frame[0] == 0x88 &&
		    (pie->frame[4] & 1) == 0 && (queued.tx.flags & PIE80211_DRV_TX_AMPDU) != 0 &&
		    queued.tx.ba_window >= 4 && pie->rate_mask >= RTW88_BIT(RTW88_RATE_MCS0);
		if (tx.ampdu) {
			tx.ampdu_params = queued.tx.ampdu_params;
			tx.ampdu_window = queued.tx.ba_window;
		}
		tx.protection = pie->hw.protection && !tx.no_ack && (pie->frame[4] & 1) == 0 &&
		    (queued.tx.flags & PIE80211_DRV_TX_MGMT) == 0;
		tx.rts_rate = pie->hw.rts_rate;
		tx.hardware_key = (queued.tx.flags & PIE80211_DRV_TX_HW_KEY) != 0;
		if (tx.hardware_key && !pie->hw.key_valid)
			return EACCES;
		tx.report = (queued.tx.flags & PIE80211_DRV_TX_STATUS) != 0;
		if (tx.report) {
			for (scanned = 0; scanned < TX_REPORT_SIZE; scanned++) {
				slot = (pie->report_next + scanned) % TX_REPORT_SIZE;
				if (pie->reports[slot].cookie == 0)
					break;
			}
			if (scanned == TX_REPORT_SIZE)
				return EAGAIN;
			tx.report_id = (uint8_t)(slot << 2);
		}
		error = rtw88_tx_descriptor(pie->hw.scratch, sizeof(pie->hw.scratch), pie->frame, len, &tx);
		if (error != 0)
			return error;
		memcpy(pie->hw.scratch + RTW88_TXDESC, pie->frame, len);
		error = rtw88_write_port(&pie->hw, tx.qsel, pie->hw.scratch, len + RTW88_TXDESC, true);
		if (error != 0)
			return error;
		rtw88_os_lock(pie->os);
		pie->tx_head = (pie->tx_head + 1) % TX_QUEUE_SIZE;
		pie->tx_count--;
		rtw88_os_unlock(pie->os);
		if (tx.report) {
			pie->report_next = (slot + 1) % TX_REPORT_SIZE;
			pie->reports[slot].cookie = queued.tx.cookie;
			pie->reports[slot].deadline = rtw88_os_now() + REPORT_TIMEOUT_NS;
		}
		pie80211_m_freem(queued.m);
	}
	return 0;
}

/*
 * An access point that announces another channel is left at once and without
 * a further frame, also if it lets the station send until the change.
 */
static void
leave_channel(struct rtw88_pie *pie)
{
	close_transmit(pie);
	pie80211_drv_recovery(pie->driver, PIE80211_RECOVERY_SWITCH, 1);
}

/*
 * On a channel to listen on, the first frame of a join waits for a beacon or a
 * probe answer of the access point. When the access point is not heard for a
 * second, sending waits until it is heard again.
 */
static int
listen_first(struct rtw88_pie *pie)
{
	int error = 0;
	if (pie->send == SEND_LISTEN && pie->answered) {
		if (pie->calibrate) {
			error = rtw88_rx_quiesce(&pie->hw, receive, pie);
			if (error == 0)
				error = rtw88_calibrate(&pie->hw);
			if (error == 0)
				error = rtw88_rx_resume(&pie->hw);
		}
		if (error != 0 || pie->switching)
			return error;
		pie->calibrate = false;
		(void)open_clock(pie);
		pie->send = SEND_OPEN;
		open_transmit(pie);
		rtw88_os_kick(pie->os);
	} else if (pie->listen && pie->joined && pie->send == SEND_OPEN && !heard_lately(pie))
		wait_transmit(pie);
	return error;
}

static int32_t
pages_field(const uint32_t pages[3], unsigned int field)
{
	return (int32_t)((pages[field / 2] >> (16 * (field % 2))) & 0xfff);
}

static int
tx_watch(struct rtw88_pie *pie, bool reopened)
{
	uint32_t pages[3];
	uint64_t now;
	int32_t current, expected;
	unsigned int field;
	bool rebase;
	int error, stalled = 0;
	error = rtw88_tx_free(&pie->hw, pages);
	if (error != 0)
		return error;
	now = open_clock(pie);
	if (pie->tx_draining && now >= pie->tx_drain_deadline)
		return ETIMEDOUT;
	rtw88_os_lock(pie->os);
	rebase = reopened || (pie->hw.tx_paused && pie->send != SEND_LISTEN) ||
	    (pie->pending & (P_STOP | P_RESET | P_HOST_RESET)) != 0 ||
	    (!pie->tx_draining && (pie->paused || (pie->pending & (P_STATE | P_COUNTRY)) != 0));
	rtw88_os_unlock(pie->os);
	for (field = 0; field < 5; field++) {
		current = pages_field(pages, field);
		expected = pages_field(pie->tx_last, field) - (int32_t)pie->hw.tx_used[field];
		if (field != 3) {
			current += pages_field(pages, 3);
			expected += pages_field(pie->tx_last, 3) - (int32_t)pie->hw.tx_used[3];
		}
		if (rebase || current > expected ||
		    pages_field(pie->tx_last, field) >= pages_field(pie->tx_idle, field) ||
		    pages_field(pages, field) >= pages_field(pie->tx_idle, field))
			pie->tx_since[field] = now;
		else if (now - pie->tx_since[field] >= TX_STALL_NS)
			stalled = ETIMEDOUT;
	}
	memcpy(pie->tx_last, pages, sizeof(pie->tx_last));
	memset(pie->hw.tx_used, 0, sizeof(pie->hw.tx_used));
	return stalled;
}

static void
publish(struct rtw88_pie *pie, unsigned int epoch, uint64_t key_epoch,
    uint64_t key_generation, bool started,
    int start_error, bool state_done, bool key_done, int key_error)
{
	rtw88_os_lock(pie->os);
	if (epoch == pie->epoch && !pie->closing) {
		if (started)
			pie80211_drv_started(pie->driver, start_error);
		if (state_done)
			pie80211_drv_state_done(pie->driver);
		if (key_done && key_epoch == pie->key_epoch)
			pie80211_drv_key_done_generation(pie->driver, key_generation, key_error);
	}
	rtw88_os_unlock(pie->os);
}

static void
disconnect(struct rtw88_pie *pie)
{
	pie->media_connected = false;
	pie->rate_mask = 0;
	rtw88_os_lock(pie->os);
	memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	rtw88_os_unlock(pie->os);
}

static void
defer_commands(struct rtw88_pie *pie, unsigned int flags,
    const struct pie80211_drv_key *key, uint64_t key_epoch)
{
	bool first;

	rtw88_os_lock(pie->os);
	first = !pie->tx_draining;
	if (first)
		pie->tx_drain_deadline = open_clock(pie) + TX_DRAIN_NS;
	pie->tx_draining = true;
	pie->paused = true;
	pie->pending |= flags & (P_START | P_STATE | P_COUNTRY | P_EDCA |
	    P_DISCONNECT | P_BA | P_BA_STOP);
	if (key_epoch == pie->key_epoch) {
		pie->pending |= flags & (P_KEY | P_DELETE_KEY);
		if ((flags & P_KEY) != 0)
			pie->key = *key;
	}
	rtw88_os_unlock(pie->os);
	if (first)
		rtw88_os_drain_deferred();
	pie80211_drv_tx_flow(pie->driver, 1);
}

static void
quiet_card(struct rtw88_pie *pie)
{
	if (!pie->function_enabled || pie_sdio_claim(pie->function) != 0)
		return;
	(void)rtw88_irq_mask(&pie->hw, 0);
	if (pie->interrupt_registered) {
		(void)pie_sdio_interrupt_unregister(pie->function);
		pie->interrupt_registered = false;
	}
	pie_sdio_release(pie->function);
}

static void
defer_reset(struct rtw88_pie *pie, unsigned int retries, uint64_t last_failure)
{
	pie->up = false;
	pie->hw.key_valid = false;
	pie->hw.firmware_ready = false;
	disconnect(pie);
	rtw88_os_lock(pie->os);
	pie->tx_draining = false;
	pie->paused = true;
	pie->leave_ready = false;
	pie->reset_on_start = true;
	pie->retries = retries;
	pie->last_failure = last_failure;
	wipe(&pie->key, sizeof(pie->key));
	pie->hardware_key_epoch = 0;
	pie->hardware_key_generation = 0;
	pie->pending &= P_COUNTRY | P_START;
	if (pie->desired_up)
		pie->pending |= P_START;
	rtw88_os_unlock(pie->os);
	quiet_card(pie);
	purge_transmit(pie);
	rtw88_os_kick(pie->os);
}

static int
reset_card(struct rtw88_pie *pie)
{
	unsigned int at, settle;
	int error = 0;
	if (pie_sdio_generation(pie->function) == pie->generation)
		error = pie_sdio_reset_card(pie->function);
	settle = pie_sdio_generation(pie->function);
	pie_sdio_release(pie->function);
	if (error != 0)
		return error;
	for (at = 0;; at++) {
		rtw88_os_delay(RESET_WAIT_US);
		error = pie_sdio_claim(pie->function);
		if (error != 0)
			return error;
		if (pie_sdio_generation(pie->function) == settle)
			break;
		settle = pie_sdio_generation(pie->function);
		pie_sdio_release(pie->function);
		if (at == 2)
			return EAGAIN;
	}
	error = initialize(pie);
	if (error == 0 && !pie->interrupt_registered) {
		error = pie_sdio_interrupt_register(pie->function, interrupt, pie);
		pie->interrupt_registered = error == 0;
	}
	pie_sdio_release(pie->function);
	return error;
}

static void
schedule_retry(struct rtw88_pie *pie, uint64_t now)
{
	uint64_t delay = UINT64_C(60000000000);
	if (pie->retry_step == 0)
		delay = UINT64_C(5000000000);
	else if (pie->retry_step == 1)
		delay = UINT64_C(15000000000);
	else if (pie->retry_step == RETRY_STEPS - 1)
		delay = UINT64_C(600000000000);
	pie->retry_at = now + delay;
	if (pie->retry_step < RETRY_STEPS - 1)
		pie->retry_step++;
}

static void
retry_card(struct rtw88_pie *pie)
{
	bool back = false, gone = false;
	int error;
	pie->quiet = true;
	error = pie_sdio_claim(pie->function);
	if (error == 0 && pie_sdio_generation(pie->function) == 0) {
		pie_sdio_release(pie->function);
		error = ENXIO;
	} else if (error == 0)
		error = reset_card(pie);
	rtw88_os_lock(pie->os);
	if (error == 0 && pie->fault_recovery && pie->desired_up)
		pie->reset_on_start = false;
	else if (!pie->closing && pie->faulted && !pie->fault_recovery) {
		if (error == 0) {
			pie->faulted = false;
			pie->reset_on_start = false;
			pie->retries = 3;
			pie->last_failure = rtw88_os_now();
			pie80211_drv_fault(pie->driver, 0);
			back = true;
		} else if (error == ENXIO) {
			pie->retrying = false;
			pie->retry_step = 0;
			gone = true;
		} else
			schedule_retry(pie, rtw88_os_now());
	}
	rtw88_os_unlock(pie->os);
	if (error != 0 && pie->interrupt_registered)
		quiet_card(pie);
	pie->quiet = false;
	if (back)
		pie80211_drv_restart(pie->driver);
	else if (gone)
		rtw88_os_gone();
}

static void
power_off(struct rtw88_pie *pie)
{
	if (pie_sdio_generation(pie->function) == 0)
		return;
	if (pie->hw.error == 0 && pie->hw.powered)
		(void)rtw88_key_clear(&pie->hw);
	if (pie->hw.error != 0) {
		pie->hw.error = 0;
		pie->quiet = true;
	}
	(void)rtw88_power(&pie->hw, false);
	pie->quiet = false;
}

static void
attach_now(struct rtw88_pie *pie)
{
	struct pie80211_drv *driver;
	int error;
	driver = rtw88_pie_attach(pie, &error);
	error = pie->attach_done(pie->attach_owner, driver, driver != NULL ? 0 : error);
	if (error == 0)
		return;
	rtw88_os_lock(pie->os);
	pie->ready = false;
	rtw88_os_unlock(pie->os);
	if (!pie->function_enabled || pie_sdio_claim(pie->function) != 0)
		return;
	if (pie->interrupt_registered) {
		(void)pie_sdio_interrupt_unregister(pie->function);
		pie->interrupt_registered = false;
	}
	power_off(pie);
	(void)pie_sdio_disable(pie->function);
	pie->function_enabled = false;
	pie_sdio_release(pie->function);
}

static void
worker(void *arg)
{
	struct rtw88_pie *pie = arg;
	struct pie80211_drv_state state;
	struct pie80211_drv_key key;
	struct pie80211_drv_edca edca[4];
	struct pie_rtw_reg_channel allowed[PIE80211_DRV_MAXCHAN];
	struct pie80211_drv_chan channels[PIE80211_DRV_MAXCHAN];
	unsigned int flags, epoch, at, host_generation, retries;
	uint64_t key_epoch, key_generation, last_failure;
	uint16_t response_rates = 0;
	bool desired, closing, state_done = false, key_done = false, start_done = false;
	bool stopping, start_reset, new_fault = false, recovered = false, cancelled = false;
	bool settled = false, discard;
	char country[2];
	int error = 0, key_error = 0, irq_error;
	const char *stage = "bus claim";
	struct pie_rtw_reg_channel channel;
	size_t count = 0;
	uint64_t now;
	rtw88_os_lock(pie->os);
	if (pie->attach_pending && !pie->closing) {
		pie->attach_pending = false;
		rtw88_os_unlock(pie->os);
		attach_now(pie);
		return;
	}
	if (!pie->ready || pie->closing) {
		rtw88_os_unlock(pie->os);
		return;
	}
	if (pie->faulted && !pie->fault_recovery && pie->retry_at != 0 &&
	    rtw88_os_now() >= pie->retry_at) {
		pie->retry_at = 0;
		rtw88_os_unlock(pie->os);
		retry_card(pie);
		return;
	}
	if (pie->leave_ready && (pie->pending & (P_STOP | P_RESET | P_HOST_RESET)) == 0) {
		rtw88_os_unlock(pie->os);
		return;
	}
	flags = pie->pending;
	pie->pending &= P_COUNTRY;
	stopping = (flags & P_STOP) != 0;
	start_reset = pie->reset_on_start && pie->desired_up;
	if (pie->reset_on_start && !pie->desired_up) {
		if (!stopping || !pie->up) {
			rtw88_os_unlock(pie->os);
			return;
		}
		flags = P_STOP;
	} else if (start_reset) {
		pie->reset_on_start = false;
		flags |= P_RESET;
	}
	retries = pie->retries;
	last_failure = pie->last_failure;
	epoch = pie->epoch;
	key_epoch = pie->key_epoch;
	host_generation = pie->host_generation;
	desired = pie->desired_up;
	state = pie->state;
	key = pie->key;
	key_generation = key.generation;
	if ((flags & P_KEY) != 0)
		wipe(&pie->key, sizeof(pie->key));
	memcpy(edca, pie->edca, sizeof(edca));
	memcpy(country, pie->pending_country, sizeof(country));
	if ((flags & P_COUNTRY) != 0)
		memcpy(pie->country, country, sizeof(country));
	rtw88_os_unlock(pie->os);
	if (pie->faulted && !pie->fault_recovery) {
		wipe(&key, sizeof(key));
		if ((flags & P_START) != 0 && desired)
			publish(pie, epoch, key_epoch, key_generation, true, ENXIO, false, false, 0);
		return;
	}
	if (start_reset || (flags & (P_STATE | P_STOP)) != 0)
		purge_transmit(pie);
	error = pie_sdio_claim(pie->function);
	if (error != 0) {
		if (!stopping && pie->retries < 3)
			pie->retries++;
		goto failed;
	}
	if ((flags & P_HOST_RESET) != 0 && (host_generation == 0 || host_generation > pie->generation))
		flags |= P_RESET;
	if (pie_sdio_generation(pie->function) != pie->generation || pie->hw.error != 0) {
		if ((flags & P_RESET) == 0) {
			rtw88_os_lock(pie->os);
			pie->last_failure = rtw88_os_now();
			rtw88_os_unlock(pie->os);
		}
		flags |= P_RESET;
	}
	if ((flags & P_RESET) != 0 && (stopping || !desired)) {
		stage = "stop";
		stopping = true;
		pie_sdio_release(pie->function);
		goto failed;
	}
	if ((flags & P_RESET) != 0) {
		stage = "card reset";
		rtw88_os_lock(pie->os);
		if ((flags & P_HOST_RESET) != 0 && !pie->fault_recovery) {
			now = rtw88_os_now();
			if (now - pie->last_failure >= RECOVERY_WINDOW_NS)
				pie->retries = 0;
			pie->last_failure = now;
		}
		pie->paused = true;
		pie->epoch++;
		epoch++;
		rtw88_os_unlock(pie->os);
		pie->up = false;
		discard = pie->discard;
		pie->discard = false;
		if (!start_reset && !discard && pie->retries >= 3) {
			error = EIO;
			pie_sdio_release(pie->function);
			goto failed;
		}
		if (!start_reset && !discard)
			pie->retries++;
		error = reset_card(pie);
		if (error != 0) {
			if (discard)
				pie->retries++;
			goto failed;
		}
		purge_transmit(pie);
		wipe(&key, sizeof(key));
		rtw88_os_lock(pie->os);
		if (pie->reset_on_start && pie->desired_up) {
			pie->reset_on_start = false;
			start_reset = true;
		}
		if (start_reset && pie->desired_up)
			pie->pending |= P_START;
		rtw88_os_unlock(pie->os);
		if (start_reset) {
			rtw88_os_kick(pie->os);
			return;
		}
		pie80211_drv_restart(pie->driver);
		return;
	}
	/* Frames cannot leave the queues while they are paused: a block ack session ends when they are open again. */
	if ((flags & P_BA_STOP) != 0 && pie->send != SEND_OPEN &&
	    (flags & (P_STOP | P_STATE | P_COUNTRY | P_KEY | P_DELETE_KEY)) == 0) {
		flags &= ~(unsigned int)P_BA_STOP;
		rtw88_os_lock(pie->os);
		pie->pending |= P_BA_STOP;
		rtw88_os_unlock(pie->os);
	}
	if ((flags & P_STOP) == 0 && ((flags & (P_COUNTRY | P_KEY | P_DELETE_KEY)) != 0 ||
	    ((flags & (P_STATE | P_BA_STOP)) != 0 && pie->up))) {
		stage = "transmit drain";
		if (pie->tx_draining && open_clock(pie) >= pie->tx_drain_deadline) {
			error = ETIMEDOUT;
			pie_sdio_release(pie->function);
			goto failed;
		}
		error = rtw88_tx_quiesce(&pie->hw);
		if (error == ETIMEDOUT && pie->hw.error == 0 && pie->send != SEND_OPEN) {
			/* The frames that wait in the chip may not go out, here or on the next channel. */
			pie_sdio_release(pie->function);
			wipe(&key, sizeof(key));
			pie->discard = true;
			rtw88_os_lock(pie->os);
			pie->paused = true;
			pie->pending |= P_RESET;
			rtw88_os_unlock(pie->os);
			rtw88_os_kick(pie->os);
			return;
		}
		if (error == ETIMEDOUT && pie->hw.error == 0) {
			open_transmit(pie);
			error = pie->hw.error;
			if (error == 0) {
				defer_commands(pie, flags, &key, key_epoch);
				goto active;
			}
		}
		if (error != 0) {
			pie_sdio_release(pie->function);
			goto failed;
		}
		rtw88_os_lock(pie->os);
		pie->tx_draining = false;
		rtw88_os_unlock(pie->os);
	}
	if ((flags & P_STOP) != 0) {
		rtw88_os_lock(pie->os);
		pie->tx_draining = false;
		rtw88_os_unlock(pie->os);
		stage = "leave";
		error = finish_leave(pie);
		if (error != 0) {
			(void)rtw88_tx_quiesce(&pie->hw);
			(void)rtw88_irq_mask(&pie->hw, 0);
			pie_sdio_release(pie->function);
			goto failed;
		}
	}
	if ((flags & (P_STOP | P_COUNTRY | P_DISCONNECT)) != 0 ||
	    ((flags & P_STATE) != 0 && state.state != PIE80211_DRV_S_RUN))
		disconnect(pie);
	if ((flags & P_BA_STOP) != 0 && pie->up &&
	    (flags & (P_STOP | P_STATE | P_COUNTRY | P_DISCONNECT)) == 0)
		open_transmit(pie);
	if ((flags & P_COUNTRY) != 0) {
		stage = "country";
		if ((flags & P_STOP) != 0)
			error = rtw88_tx_quiesce(&pie->hw);
		if (error == 0)
			error = rtw88_rx_quiesce(&pie->hw, receive, pie);
		irq_error = rtw88_irq_mask(&pie->hw, 0);
		if (error == 0)
			error = irq_error;
		if (error == 0)
			error = rtw88_key_clear(&pie->hw);
		pie->up = false;
		if (error == 0)
			error = policy_channels(pie, country, allowed, &count);
		if (error == 0 && count != 0) {
			memcpy(pie->hw.country, country, sizeof(country));
			error = rtw88_phy_channel(&pie->hw, allowed[0].freq, allowed[0].max_eirp_mbm);
			for (at = 0; at < count; at++) {
				channels[at].freq = allowed[at].freq;
				channels[at].flags = channel_flags(&allowed[at]);
			}
		}
		pie_sdio_release(pie->function);
		purge_transmit(pie);
		wipe(&key, sizeof(key));
		if (error == 0 && count != 0)
			error = pie80211_drv_channels(pie->driver, channels, count);
		if (error != 0)
			goto failed;
		rtw88_os_lock(pie->os);
		if (memcmp(country, pie->pending_country, sizeof(country)) == 0)
			pie->pending &= ~P_COUNTRY;
		pie->pending &= ~P_STATE;
		rtw88_os_unlock(pie->os);
		return;
	}
	if ((flags & P_STOP) != 0) {
		stage = "stop";
		pie->up = false;
		error = rtw88_tx_quiesce(&pie->hw);
		if (error == 0)
			error = rtw88_rx_quiesce(&pie->hw, receive, pie);
		irq_error = rtw88_irq_mask(&pie->hw, 0);
		if (error == 0)
			error = irq_error;
		if (error == 0)
			error = rtw88_key_clear(&pie->hw);
		if (error == 0)
			stopping = false;
	}
	if (error == 0 && (flags & P_START) != 0 && desired) {
		stage = "start";
		error = policy_channels(pie, pie->country, allowed, &count);
		if (error == 0 && count == 0)
			error = EOPNOTSUPP;
		if (error == 0)
			error = rtw88_phy_channel(&pie->hw, allowed[0].freq, allowed[0].max_eirp_mbm);
		if (error == 0) {
			rtw88_os_lock(pie->os);
			if ((pie->pending & P_COUNTRY) == 0 && pie->desired_up && epoch == pie->epoch) {
				pie->up = true;
				start_done = true;
				pie->data_rate = pie->basic_rate = allowed[0].freq > 5000 ? 4 : 0;
			}
			rtw88_os_unlock(pie->os);
		}
	}
	if (error == 0 && (flags & P_STATE) != 0 && pie->up) {
		stage = "state";
		if (error == 0)
			error = rtw88_rx_quiesce(&pie->hw, receive, pie);
		if (error == 0 && state.state != PIE80211_DRV_S_INIT) {
			error = policy_channel(pie, state.freq, &channel);
			/* After the calibration of an authentication, the channel stays as it is until the station leaves. */
			if (error == 0 && (state.state <= PIE80211_DRV_S_AUTH || pie->hw.freq != state.freq)) {
				if (pie->switching)
					close_transmit(pie);
				error = rtw88_phy_channel(&pie->hw, state.freq, channel.max_eirp_mbm);
				pie->listen = channel.listen != 0;
				if (state.state == PIE80211_DRV_S_AUTH || pie->send != SEND_CLOSED)
					pie->send = pie->listen ? SEND_LISTEN : SEND_OPEN;
				pie->switching = pie->answered = pie->calibrate = false;
			}
			if (error == 0 && state.state == PIE80211_DRV_S_AUTH) {
				pie->signal = -100;
				pie->calibrate = pie->listen;
				if (!pie->listen)
					error = rtw88_calibrate(&pie->hw);
			}
		}
		if (error == 0) {
			static const uint8_t legacy[] = {2,4,11,22,12,18,24,36,48,72,96,108};
			unsigned int i, j;
			for (i = 0; i < state.nrates && i < PIE80211_DRV_MAXRATES; i++)
				if ((state.rates[i] & 0x80) != 0)
					for (j = 0; j < sizeof(legacy); j++)
						if ((state.rates[i] & 0x7f) == legacy[j])
							response_rates |= (uint16_t)(1U << j);
			if (state.state <= PIE80211_DRV_S_SCAN)
				pie->basic_rate = pie->hw.freq > 5000 ? 4 : 0;
			if (state.state >= PIE80211_DRV_S_AUTH && state.nrates != 0)
				error = rtw88_basic_rate(pie->hw.freq, state.rates, state.nrates, &pie->basic_rate);
			if (state.state == PIE80211_DRV_S_RUN && error == 0)
				error = rtw88_legacy_ra(pie->hw.freq, state.rates, state.nrates,
				    &pie->rate_id, &pie->rate_mask);
			if (state.state == PIE80211_DRV_S_RUN && error == 0) {
				pie->short_gi = false;
				if (state.ht && state.ht_mcs[0] != 0 && pie->hw.mcs_usable) {
					rtw88_ht_ra(pie->hw.freq, state.ht_mcs[0], &pie->rate_id, &pie->rate_mask);
					pie->short_gi = (state.ht_cap & RTW88_HT_CAP_SGI20) != 0;
				}
			}
			if (error == 0)
				error = rtw88_state(&pie->hw, state.state, state.bssid, state.aid,
			    state.beacon_int, state.erp, response_rates);
			pie->joined = state.state >= PIE80211_DRV_S_AUTH && pie->send != SEND_CLOSED;
			memcpy(pie->peer, state.bssid, sizeof(pie->peer));
			if (state.state != PIE80211_DRV_S_INIT)
				open_transmit(pie);
			if (error == 0 && state.state == PIE80211_DRV_S_RUN) {
				stage = "media connect";
				pie->heard = rtw88_os_now();
				if (!pie->media_connected) {
					error = rtw88_media_status(&pie->hw, true);
					pie->media_connected = error == 0;
				}
				if (error == 0) {
					stage = "rate adaptation";
					error = rtw88_ra_info(&pie->hw, pie->rate_id, pie->rate_mask, pie->short_gi);
				}
				pie->data_rate = pie->basic_rate;
				for (i = 0; i < 12; i++)
					if ((pie->rate_mask & RTW88_BIT(i)) != 0 &&
					    rtw88_legacy_rate(i) > rtw88_legacy_rate(pie->data_rate))
						pie->data_rate = (uint8_t)i;
				for (i = RTW88_RATE_MCS0; i <= RTW88_RATE_MCS7; i++)
					if ((pie->rate_mask & RTW88_BIT(i)) != 0)
						pie->data_rate = (uint8_t)i;
			}
		}
		state_done = error == 0;
		if (state_done && state.state != PIE80211_DRV_S_INIT)
			error = rtw88_rx_resume(&pie->hw);
	}
	if (error == 0 && (flags & (P_KEY | P_DELETE_KEY)) != 0) {
		stage = "key";
		if (error == 0)
			error = rtw88_rx_quiesce(&pie->hw, receive, pie);
	}
	if (error == 0 && (flags & P_DELETE_KEY) != 0) {
		error = rtw88_key_clear(&pie->hw);
		rtw88_os_lock(pie->os);
		pie->hardware_key_epoch = 0;
		pie->hardware_key_generation = 0;
		rtw88_os_unlock(pie->os);
	}
	if (error == 0 && (flags & P_KEY) != 0 && pie->up) {
		if (key.len == 16)
			key_error = rtw88_key(&pie->hw, key.addr, key.key);
		else {
			error = rtw88_key_clear(&pie->hw);
			key_error = EINVAL;
		}
		rtw88_os_lock(pie->os);
		pie->hardware_key_epoch = key_error == 0 ? key_epoch : 0;
		pie->hardware_key_generation = key_error == 0 ? key_generation : 0;
		rtw88_os_unlock(pie->os);
		key_done = true;
	}
	if (error == 0 && (flags & (P_KEY | P_DELETE_KEY)) != 0 && pie->up) {
		error = rtw88_rx_resume(&pie->hw);
		if (error == 0)
			open_transmit(pie);
	}
	if (error == 0 && (flags & P_EDCA) != 0 && pie->up) {
		stage = "EDCA";
		for (at = 0; at < 4 && error == 0; at++) {
			error = rtw88_edca(&pie->hw, at, edca[at].aifsn, edca[at].ecwmin, edca[at].ecwmax, edca[at].txop);
			/* The chip keeps its values if the access point sends some that cannot be used. */
			if (error == EINVAL)
				error = pie->hw.error;
		}
	}
active:
	rtw88_os_lock(pie->os);
	if (pie->up && !pie->tx_draining && !pie->reset_on_start &&
	    (pie->pending & (P_STOP | P_STATE | P_COUNTRY | P_RESET | P_HOST_RESET)) == 0)
		pie->paused = false;
	closing = pie->closing;
	rtw88_os_unlock(pie->os);
	if (error == 0 && (pie->up || pie->tx_draining) && !closing) {
		stage = "receive";
		error = rtw88_rx_drain(&pie->hw, receive, pie);
	}
	if (error == 0 && pie->up && pie->switching)
		leave_channel(pie);
	else if (error == 0 && pie->up) {
		stage = "listen";
		error = listen_first(pie);
	}
	if (error == 0) {
		now = rtw88_os_now();
		if (pie->media_connected && now - pie->heard >= BEACON_WAIT_NS) {
			pie->heard = now;
			if (pie->send != SEND_OPEN)
				pie80211_drv_recovery(pie->driver, PIE80211_RECOVERY_BEACONS, 1);
			else
				pie80211_drv_lost(pie->driver);
		}
		for (at = 0; at < TX_REPORT_SIZE; at++) {
			if (pie->reports[at].cookie != 0 && now >= pie->reports[at].deadline) {
				pie80211_drv_tx_done(pie->driver, pie->reports[at].cookie, 0);
				pie->reports[at].cookie = 0;
			}
		}
	}
	if (error == 0 && pie->up && !pie->tx_draining && !closing) {
		stage = "transmit";
		error = send_queued(pie);
		if (error == EAGAIN)
			error = 0;
	}
	if (error == 0 && (pie->up || pie->tx_draining) && !closing) {
		stage = "transmit queue";
		error = tx_watch(pie, !pie->tx_draining &&
		    (flags & (P_START | P_STATE | P_KEY | P_DELETE_KEY)) != 0);
	}
	if ((pie->up || pie->tx_draining) && error == 0) {
		stage = "interrupt mask";
		error = rtw88_irq_mask(&pie->hw, RTW88_IRQ_MASK);
	}
	pie_sdio_release(pie->function);
	wipe(&key, sizeof(key));
	if (error != 0 || pie->hw.error != 0)
		goto failed;
	rtw88_os_lock(pie->os);
	if (start_done && pie->fault_recovery && pie->desired_up && epoch == pie->epoch) {
		pie->faulted = false;
		pie->fault_recovery = false;
		pie->retries = 0;
		pie->last_failure = 0;
		pie->retrying = false;
		pie->retry_step = 0;
		pie->retry_at = 0;
		recovered = true;
	} else if (start_done && pie->faulted)
		cancelled = true;
	rtw88_os_unlock(pie->os);
	if (cancelled) {
		defer_reset(pie, retries, last_failure);
		return;
	}
	if (recovered)
		rtw88_os_recovered();
	publish(pie, epoch, key_epoch, key_generation, start_done, 0, state_done, key_done, key_error);
	if ((flags & P_STOP) != 0)
		purge_transmit(pie);
	rtw88_os_lock(pie->os);
	now = rtw88_os_now();
	if (pie->up && !pie->faulted && now - pie->last_failure >= RECOVERY_WINDOW_NS) {
		pie->retries = 0;
		settled = pie->retrying;
		pie->retrying = false;
		pie->retry_step = 0;
		pie->retry_at = 0;
	}
	desired = pie->tx_count < TX_QUEUE_LOW && !pie->paused;
	rtw88_os_unlock(pie->os);
	if (settled)
		rtw88_os_recovered();
	if (desired)
		pie80211_drv_tx_flow(pie->driver, 0);
	return;
failed:
	wipe(&key, sizeof(key));
	rtw88_os_lock(pie->os);
	stopping = stopping || !pie->desired_up || (pie->pending & P_STOP) != 0;
	if (!stopping && epoch != pie->epoch && pie->reset_on_start &&
	    (pie->pending & P_START) != 0) {
		rtw88_os_unlock(pie->os);
		defer_reset(pie, retries, last_failure);
		return;
	}
	if (stopping) {
		int stop_error = error != 0 ? error : pie->hw.error;
		rtw88_os_unlock(pie->os);
		defer_reset(pie, retries, last_failure);
		if (stop_error != 0)
			rtw88_os_stop_error(stage, pie->hw.failed_register, stop_error);
		return;
	}
	pie->up = false;
	pie->tx_draining = false;
	pie->hw.key_valid = false;
	pie->hw.firmware_ready = false;
	pie->media_connected = false;
	pie->rate_mask = 0;
	pie->last_failure = rtw88_os_now();
	pie->paused = true;
	memset(pie->ba_generation, 0, sizeof(pie->ba_generation));
	pie->leave_ready = false;
	if (!pie->fault_recovery && pie->retries < 3)
		pie->pending |= P_RESET;
	else {
		new_fault = !pie->faulted || pie->fault_recovery;
		pie->faulted = true;
		pie->fault_recovery = false;
		pie->pending &= P_COUNTRY;
		wipe(&pie->key, sizeof(pie->key));
		pie80211_drv_fault(pie->driver, 1);
		if (new_fault) {
			if (!pie->retrying || pie->retry_at == 0)
				schedule_retry(pie, pie->last_failure);
			new_fault = !pie->retrying;
			pie->retrying = true;
		}
	}
	rtw88_os_unlock(pie->os);
	if (pie->faulted)
		quiet_card(pie);
	purge_transmit(pie);
	if (new_fault)
		rtw88_os_fault(stage, error != 0 ? error : pie->hw.error != 0 ? pie->hw.error : EIO);
	else if (!pie->faulted)
		rtw88_os_error(stage, pie->hw.failed_register,
		    error != 0 ? error : pie->hw.error != 0 ? pie->hw.error : EIO, (int)pie->retries);
	if ((flags & P_START) != 0 && desired)
		publish(pie, epoch, key_epoch, key_generation, true, error != 0 ? error : EIO, false, false, 0);
	if (!pie->faulted)
		pie80211_drv_lost(pie->driver);
}

struct rtw88_pie *
rtw88_pie_new(struct pie_sdio_func *function, const struct rtw88_board_profile *profile)
{
	struct rtw88_pie *pie = rtw88_os_alloc_mem(sizeof(*pie));
	if (pie == NULL)
		return NULL;
	pie->function = function;
	pie->hw.board = profile;
	pie->os = rtw88_os_new(worker, pie);
	if (pie->os == NULL) {
		rtw88_os_free_mem(pie, sizeof(*pie));
		return NULL;
	}
	pie->country[0] = pie->country[1] = '0';
	pie->pending_country[0] = pie->pending_country[1] = '0';
	pie->hw.country[0] = pie->hw.country[1] = '0';
	pie->hw.io = (struct rtw88_io){read_byte, write_byte, read_bytes, write_bytes, delay, pie, 0, 512};
	return pie;
}

struct pie80211_drv *
rtw88_pie_attach(struct rtw88_pie *pie, int *error)
{
	struct pie80211_drv_desc description;
	struct pie_rtw_reg_channel allowed[PIE80211_DRV_MAXCHAN];
	size_t count, at;
	*error = rtw88_board_validate(pie->hw.board);
	if (*error != 0)
		return NULL;
	*error = rtw88_os_firmware(&pie->firmware, &pie->firmware_size);
	if (*error != 0)
		return NULL;
	*error = pie_sdio_claim(pie->function);
	if (*error != 0)
		return NULL;
	if (pie_sdio_vendor(pie->function) != RTW88_SDIO_VENDOR ||
	    pie_sdio_device(pie->function) != RTW88_SDIO_DEVICE ||
	    pie_sdio_number(pie->function) != RTW88_SDIO_FUNCTION) {
		pie_sdio_release(pie->function);
		*error = ENODEV;
		return NULL;
	}
	*error = pie_sdio_set_block_size(pie->function, 512);
	if (*error != 0)
		rtw88_os_failure("block size", 0, *error);
	if (*error == 0) {
		*error = pie_sdio_enable(pie->function);
		if (*error != 0) {
			rtw88_os_failure("function enable", 0, *error);
			(void)pie_sdio_disable(pie->function);
		}
		pie->function_enabled = *error == 0;
	}
	if (*error == 0)
		*error = initialize(pie);
	pie_sdio_release(pie->function);
	if (*error != 0)
		return NULL;
	*error = policy_channels(pie, pie->country, allowed, &count);
	if (*error != 0 || count == 0) {
		if (*error == 0)
			*error = EOPNOTSUPP;
		return NULL;
	}
	memset(&description, 0, sizeof(description));
	memcpy(description.addr, pie->hw.mac, sizeof(description.addr));
	description.caps = PIE80211_DRV_CAP_SHORT_PREAMBLE | PIE80211_DRV_CAP_SHORT_SLOT |
	    PIE80211_DRV_CAP_HT | PIE80211_DRV_CAP_TX_AMPDU | PIE80211_DRV_CAP_TX_LEAVE |
	    PIE80211_DRV_CAP_RESET_START;
	description.ht_cap = RTW88_HT_CAP_SMPS_DISABLED | RTW88_HT_CAP_SGI20;
	description.ht_ampdu = RTW88_HT_AMPDU;
	description.ht_mcs[0] = 0xff;
	description.nchan = (uint32_t)count;
	for (at = 0; at < count; at++) {
		description.chan[at].freq = allowed[at].freq;
		description.chan[at].flags = channel_flags(&allowed[at]);
	}
	pie->driver = pie80211_drv_attach(&description, &operations, pie, error);
	if (pie->driver == NULL)
		return NULL;
	*error = pie_sdio_reset_register(pie->function, reset, pie);
	if (*error != 0)
		return NULL;
	pie->reset_registered = true;
	*error = pie_sdio_claim(pie->function);
	if (*error != 0)
		return NULL;
	*error = pie_sdio_interrupt_register(pie->function, interrupt, pie);
	pie_sdio_release(pie->function);
	if (*error != 0)
		return NULL;
	pie->interrupt_registered = true;
	rtw88_os_lock(pie->os);
	pie->ready = true;
	rtw88_os_unlock(pie->os);
	return pie->driver;
}

void
rtw88_pie_attach_later(struct rtw88_pie *pie,
    int (*done)(void *, struct pie80211_drv *, int), void *owner)
{
	rtw88_os_lock(pie->os);
	pie->attach_done = done;
	pie->attach_owner = owner;
	pie->attach_pending = true;
	rtw88_os_unlock(pie->os);
	rtw88_os_kick(pie->os);
}

void
rtw88_pie_delete(struct rtw88_pie *pie)
{
	if (pie == NULL)
		return;
	rtw88_os_lock(pie->os);
	pie->closing = true;
	pie->ready = false;
	rtw88_os_unlock(pie->os);
	rtw88_os_stop(pie->os);
	if (pie->reset_registered)
		(void)pie_sdio_reset_register(pie->function, NULL, NULL);
	disconnect(pie);
	if (pie->interrupt_registered && pie_sdio_claim(pie->function) == 0) {
		(void)pie_sdio_interrupt_unregister(pie->function);
		pie_sdio_release(pie->function);
	}
	if (pie->function_enabled && pie_sdio_claim(pie->function) == 0) {
		if (pie->hw.error == 0 && pie->leave_ready && pie_sdio_generation(pie->function) != 0) {
			(void)finish_leave(pie);
			(void)rtw88_tx_quiesce(&pie->hw);
		}
		power_off(pie);
		(void)pie_sdio_disable(pie->function);
		pie_sdio_release(pie->function);
	}
	purge_transmit(pie);
	if (pie->driver != NULL)
		pie80211_drv_detach(pie->driver);
	if (pie->firmware != NULL)
		rtw88_os_free_mem(pie->firmware, pie->firmware_size);
	rtw88_os_free(pie->os);
	wipe(pie, sizeof(*pie));
	rtw88_os_free_mem(pie, sizeof(*pie));
}
