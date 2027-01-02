/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <pie80211/compat.h>
#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_priv.h>
#include <pie80211/driver.h>
#include <pie80211/fullmac.h>
#include <pie80211/family.h>
#include <pie80211/ioctl.h>
#include "pie80211_ifops.h"

#define DRV_DWELL_MSEC		200
#define DRV_DWELL_HOME_MSEC	600
#define DRV_TUNE_MSEC		10	/* for the change to a channel */
#define DRV_RXQ_MAX		256
#define DRV_PORT_SEC		10

struct pie80211_drv {
	struct ieee80211com d_ic;
	struct ieee80211com *d_icp;
	const struct pie80211_drv_ops *d_ops;
	void (*d_reset_start)(void *);
	const struct pie80211_fullmac_ops *d_fmops;
	struct timeout d_fm_wd_to;
	void *d_softc;
	struct pie80211_drv_host d_host;
	int (*d_newstate)(struct ieee80211com *, enum ieee80211_state, int);
	void (*d_node_copy)(struct ieee80211com *, struct ieee80211_node *, const struct ieee80211_node *);
	int (*d_set_key)(struct ieee80211com *, struct ieee80211_node *, struct ieee80211_key *);
	enum ieee80211_state d_nstate;
	int d_narg;
	int d_state_busy;
	int d_state_again;
	uint32_t d_state_problem;
	int d_scan_only;
	int d_group_ccmp;
	struct ieee80211_key *d_group_hw[4], *d_group_pending[4];
	uint64_t d_group_serial, d_group_generation[4], d_group_completed[4];
	int d_group_error[4];
	struct mbuf_list d_rxq;
	struct ieee80211_key *d_hwkey;
	struct ieee80211_key *d_keypend;
	uint64_t d_key_generation;
	uint64_t d_key_completed;
	int d_key_error;
	int d_start_error;
	int d_failure_error;
	uint64_t d_attempt,d_start_attempt,d_failure_attempt;
	uint32_t d_problem;
	uint8_t d_problem_ssid[IEEE80211_NWID_LEN];
	uint8_t d_problem_len;
	int d_good;	/* a link came up with d_good_psk */
	uint8_t d_good_psk[IEEE80211_PMK_LEN];
	uint32_t d_tx_cookie;
	int d_tx_full;
	uint8_t d_tx_rate;
	uint8_t d_tx_rate_bssid[IEEE80211_ADDR_LEN];
	uint32_t d_rate_kbps;
	int d_ht;
	int d_leave_cap;
	int d_leaving;
	int d_no_leave;
	int d_faulted;
	uint16_t d_rx_ba_tids;
	uint32_t d_ba_generation;
	uint32_t d_tx_ba_generation[IEEE80211_NUM_TID];
	u_int d_eapol_lost;
	uint64_t d_port_deadline;
	struct timeout d_scan_to;
	struct timeout d_wd_to;
	struct task d_state_task;
	struct task d_start_task;
	struct task d_failure_task;
	struct task d_key_task;
	struct task d_rx_task;
	struct task d_lost_task;
	struct task d_rejoin_task;
	int d_rejoining;
	u_int d_home_chan;
	uint8_t d_listen[howmany(IEEE80211_CHAN_MAX + 1, NBBY)];
	uint32_t d_recoveries;
	uint32_t d_recovery_reason;
	uint64_t d_recovery_ns;
	struct task d_restart_task;
	struct task d_fault_task;
	struct task d_refuse_task;
	struct task d_txst_task;
	struct task d_txwake_task;
	struct task d_rate_task;
};

void ieee80211_setbasicrates(struct ieee80211com *);
void pie80211_ioctl_settle(struct ieee80211com *);

static void drv_if_input(struct ifnet *, struct mbuf_list *);
static void drv_if_link(struct ifnet *);
static int drv_rx_key_valid(struct ifnet *, struct mbuf *);

static const struct pie80211_ifops drv_ifops = {
	.input = drv_if_input,
	.link_state = drv_if_link,
	.rx_key_valid = drv_rx_key_valid,
};

static int
drv_state_of(enum ieee80211_state s)
{
	switch (s) {
	case IEEE80211_S_SCAN:
		return PIE80211_DRV_S_SCAN;
	case IEEE80211_S_AUTH:
		return PIE80211_DRV_S_AUTH;
	case IEEE80211_S_ASSOC:
		return PIE80211_DRV_S_ASSOC;
	case IEEE80211_S_RUN:
		return PIE80211_DRV_S_RUN;
	default:
		return PIE80211_DRV_S_INIT;
	}
}

static void
drv_problem(struct pie80211_drv *d, uint32_t problem, const struct ieee80211_node *ni)
{
	struct ifnet *ifp = &d->d_icp->ic_if;
	static const char *const what[] = {
		[PIE80211_PROBLEM_GROUP_CIPHER] = "the network's group cipher is not supported",
		[PIE80211_PROBLEM_PAIRWISE_CIPHER] = "the network's pairwise cipher is not supported",
		[PIE80211_PROBLEM_KEY_INSTALL] = "the driver could not install the key",
		[PIE80211_PROBLEM_EAPOL_NOACK] = "the access point did not acknowledge a handshake frame",
		[PIE80211_PROBLEM_HANDSHAKE] = "the network ended the WPA2 handshake: the passphrase may be wrong",
		[PIE80211_PROBLEM_HANDSHAKE_TIMEOUT] = "the WPA2 handshake did not finish",
		[PIE80211_PROBLEM_HARDWARE_TIMEOUT] = "the WiFi hardware timed out",
		[PIE80211_PROBLEM_DRIVER] = "the WiFi driver failed",
		[PIE80211_PROBLEM_CHANNEL] = "the country and factory plan do not allow transmitting on this channel",
		[PIE80211_PROBLEM_ASSOCIATION] = "the network sent invalid association values",
		[PIE80211_PROBLEM_HANDSHAKE_KNOWN] = "the network ended the WPA2 handshake, but this passphrase has worked before",
	};
	int same;

	same = d->d_problem == problem && ni != NULL && d->d_problem_len == ni->ni_esslen &&
	    memcmp(d->d_problem_ssid, ni->ni_essid, ni->ni_esslen) == 0;
	d->d_problem = problem;
	d->d_problem_len = 0;
	if (ni != NULL && ni->ni_esslen <= IEEE80211_NWID_LEN) {
		memcpy(d->d_problem_ssid, ni->ni_essid, ni->ni_esslen);
		d->d_problem_len = ni->ni_esslen;
	}
	if (same || problem == PIE80211_PROBLEM_NONE || problem >= nitems(what))
		return;
	printf("%s: ", ifp->if_xname);
	if (ni != NULL) {
		ieee80211_print_essid(ni->ni_essid, ni->ni_esslen);
		printf(": ");
	}
	printf("%s\n", what[problem]);
}

static void
drv_fill_state(struct pie80211_drv *d, struct pie80211_drv_state *st)
{
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	u_int i;

	memset(st, 0, sizeof(*st));
	st->state = drv_state_of(d->d_nstate);
	st->prev = drv_state_of(ic->ic_state);
	if (ni == NULL)
		return;
	if (ni->ni_chan != NULL && ni->ni_chan != IEEE80211_CHAN_ANYC)
		st->freq = ni->ni_chan->ic_freq;
	if (d->d_nstate < IEEE80211_S_AUTH)
		return;
	memcpy(st->bssid, ni->ni_bssid, sizeof(st->bssid));
	st->aid = IEEE80211_AID(ni->ni_associd);
	st->beacon_int = ni->ni_intval;
	st->dtim_period = ni->ni_dtimperiod;
	if (ISSET(ic->ic_flags, IEEE80211_F_SHSLOT))
		st->erp |= PIE80211_DRV_ERP_SHORT_SLOT;
	if (ISSET(ic->ic_flags, IEEE80211_F_SHPREAMBLE))
		st->erp |= PIE80211_DRV_ERP_SHORT_PREAMBLE;
	if (ISSET(ic->ic_flags, IEEE80211_F_USEPROT))
		st->erp |= PIE80211_DRV_ERP_PROTECTION;
	st->nrates = (uint8_t)MIN(ni->ni_rates.rs_nrates, PIE80211_DRV_MAXRATES);
	memcpy(st->rates, ni->ni_rates.rs_rates, st->nrates);
	if (d->d_ht && ISSET(ni->ni_flags, IEEE80211_NODE_HT)) {
		st->ht = 1;
		st->ht_cap = ni->ni_htcaps;
		st->ht_ampdu = ni->ni_ampdu_param;
		for (i = 0; i < sizeof(st->ht_mcs); i++)
			st->ht_mcs[i] = ni->ni_rxmcs[i] & ic->ic_sup_mcs[i];
	}
}

static void
drv_state_send(struct pie80211_drv *d)
{
	struct pie80211_drv_state st;

	drv_fill_state(d, &st);
	d->d_state_busy = 1;
	d->d_state_again = 0;
	pie80211_lock();
	d->d_tx_rate = 0;
	d->d_state_problem = PIE80211_PROBLEM_NONE;
	pie80211_unlock();
	d->d_rate_kbps = 0;
	d->d_ops->set_state(d->d_softc, &st);
}

static int
drv_refuse_bss(struct pie80211_drv *d)
{
	struct ieee80211com *ic = d->d_icp;
	struct ieee80211_node *ni = ic->ic_bss, *tree;

	if (!ISSET(ic->ic_flags, IEEE80211_F_RSNON) ||
	    ni->ni_rsngroupcipher == IEEE80211_CIPHER_CCMP)
		return 0;
	drv_problem(d, PIE80211_PROBLEM_GROUP_CIPHER, ni);
	tree = ieee80211_find_node(ic, ni->ni_macaddr);
	if (tree != NULL)
		tree->ni_fails++;
	task_add(systq, &d->d_refuse_task);
	return 1;
}

static uint64_t
drv_next_key_generation(struct pie80211_drv *d)
{
	uint64_t generation;

	pie80211_lock();
	if (++d->d_key_generation == 0)
		d->d_key_generation++;
	generation = d->d_key_generation;
	d->d_key_completed = 0;
	pie80211_unlock();
	return generation;
}

static uint64_t
drv_group_generation(struct pie80211_drv *d, unsigned id)
{
	uint64_t generation;
	pie80211_lock();
	++d->d_group_serial;
	generation = UINT64_C(0x8000000000000000) | (uint64_t)id << 56 |
		(d->d_group_serial & UINT64_C(0x00ffffffffffffff));
	d->d_group_generation[id] = generation;
	d->d_group_completed[id] = 0;
	pie80211_unlock();
	return generation;
}

static void
drv_drop_groups(struct pie80211_drv *d)
{
	for (unsigned id = 0; id < 4; ++id) {
		struct ieee80211_key *k = d->d_group_hw[id] != NULL ?
			d->d_group_hw[id] : d->d_group_pending[id];
		struct pie80211_drv_key dk = {0};
		if (k == NULL) continue;
		dk.id = id;
		dk.flags = PIE80211_DRV_KEY_GROUP;
		dk.generation = drv_group_generation(d,id);
		d->d_group_hw[id] = d->d_group_pending[id] = NULL;
		d->d_ops->delete_key(d->d_softc,&dk);
		explicit_bzero(k,sizeof(*k));
	}
}

static void
drv_drop_hwkey(struct pie80211_drv *d)
{
	struct ieee80211_key *k = d->d_hwkey != NULL ? d->d_hwkey : d->d_keypend;
	struct pie80211_drv_key dk;

	drv_next_key_generation(d);
	drv_drop_groups(d);
	if (k == NULL)
		return;
	memset(&dk, 0, sizeof(dk));
	if (d->d_ic.ic_bss != NULL)
		memcpy(dk.addr, d->d_ic.ic_bss->ni_macaddr, sizeof(dk.addr));
	d->d_hwkey = d->d_keypend = NULL;
	d->d_ops->delete_key(d->d_softc, &dk);
	explicit_bzero(k, sizeof(*k));
}

/*
 * A WPA2 association that ends before its port opens, with no other
 * problem seen: most often a wrong passphrase, as the access point drops
 * the station when the handshake's MIC does not check. The key of the last
 * link that came up is not likely wrong. A rejoin that a change of the stored
 * networks asked for is not the network's doing.
 */
static void
drv_check_handshake(struct pie80211_drv *d, struct ieee80211com *ic, enum ieee80211_state nstate)
{
	struct ieee80211_node *ni = ic->ic_bss;

	if (!d->d_rejoining && ic->ic_state == IEEE80211_S_RUN && nstate != IEEE80211_S_RUN &&
	    nstate != IEEE80211_S_INIT && ISSET(ic->ic_flags, IEEE80211_F_RSNON) && ni != NULL &&
	    !ni->ni_port_valid && (d->d_problem == PIE80211_PROBLEM_NONE ||
	    d->d_problem == PIE80211_PROBLEM_HANDSHAKE_KNOWN ||
	    (d->d_problem == PIE80211_PROBLEM_HANDSHAKE_TIMEOUT && d->d_port_deadline != 0)))
		drv_problem(d, d->d_good && ISSET(ic->ic_flags, IEEE80211_F_PSK) &&
		    memcmp(d->d_good_psk, ic->ic_psk, sizeof(d->d_good_psk)) == 0 ?
		    PIE80211_PROBLEM_HANDSHAKE_KNOWN : PIE80211_PROBLEM_HANDSHAKE, ni);
}

static int
drv_ampdu_rx_start(struct ieee80211com *ic, struct ieee80211_node *ni, uint8_t tid)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;

	if (ni != ic->ic_bss || ic->ic_state != IEEE80211_S_RUN || d->d_nstate != IEEE80211_S_RUN)
		return EOPNOTSUPP;
	if (!ISSET(d->d_rx_ba_tids, 1U << tid)) {
		SET(d->d_rx_ba_tids, 1U << tid);
		printf("%.15s: RX BA start tid=%u win=%u\n", ic->ic_if.if_xname,
		    tid, ni->ni_rx_ba[tid].ba_winsize);
	}
	return 0;
}

static void
drv_ampdu_rx_stop(struct ieee80211com *ic, struct ieee80211_node *ni, uint8_t tid)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;

	if (ni == ic->ic_bss && ISSET(d->d_rx_ba_tids, 1U << tid)) {
		CLR(d->d_rx_ba_tids, 1U << tid);
		printf("%.15s: RX BA stop tid=%u win=%u\n", ic->ic_if.if_xname,
		    tid, ni->ni_rx_ba[tid].ba_winsize);
	}
}

static int
drv_ampdu_tx_start(struct ieee80211com *ic, struct ieee80211_node *ni, uint8_t tid)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;
	struct pie80211_drv_ba event;
	struct ieee80211_tx_ba *ba = &ni->ni_tx_ba[tid];

	if (ni != ic->ic_bss || ic->ic_state != IEEE80211_S_RUN || d->d_nstate != IEEE80211_S_RUN)
		return EOPNOTSUPP;
	if (d->d_tx_ba_generation[tid] != 0)
		return EALREADY;
	memset(&event, 0, sizeof(event));
	if (++d->d_ba_generation == 0)
		d->d_ba_generation++;
	event.generation = d->d_ba_generation;
	event.tid = tid;
	event.ssn = ba->ba_winstart;
	event.winsize = ba->ba_winsize;
	d->d_tx_ba_generation[tid] = event.generation;
	d->d_ops->set_ba(d->d_softc, &event);
	printf("%.15s: TX BA start tid=%u win=%u\n", ic->ic_if.if_xname, tid, event.winsize);
	return 0;
}

static void
drv_ampdu_tx_stop(struct ieee80211com *ic, struct ieee80211_node *ni, uint8_t tid)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;
	struct pie80211_drv_ba event;

	if (ni != ic->ic_bss || d->d_tx_ba_generation[tid] == 0)
		return;
	memset(&event, 0, sizeof(event));
	event.tid = tid;
	event.generation = d->d_tx_ba_generation[tid];
	d->d_tx_ba_generation[tid] = 0;
	d->d_ops->set_ba(d->d_softc, &event);
	printf("%.15s: TX BA stop tid=%u win=%u\n", ic->ic_if.if_xname,
	    tid, ni->ni_tx_ba[tid].ba_winsize);
}

static void
drv_ba_clear(struct pie80211_drv *d)
{
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	int tid;

	if (ni == NULL)
		return;
	for (tid = 0; tid < IEEE80211_NUM_TID; tid++) {
		if (timeout_initialized(&ni->ni_addba_req_to[tid]))
			timeout_del(&ni->ni_addba_req_to[tid]);
		if (ni->ni_tx_ba[tid].ba_state != IEEE80211_BA_INIT ||
		    d->d_tx_ba_generation[tid] != 0)
			ieee80211_delba_request(ic, ni, 0, 1, tid);
		if (ni->ni_rx_ba[tid].ba_state != IEEE80211_BA_INIT)
			ieee80211_delba_request(ic, ni, 0, 0, tid);
	}
}

static void
drv_node_copy(struct ieee80211com *ic, struct ieee80211_node *dst, const struct ieee80211_node *src)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;

	if (dst == ic->ic_bss)
		drv_ba_clear(d);
	d->d_node_copy(ic, dst, src);
}

static int
drv_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;

	KASSERT(!ISSET(ic->ic_caps, IEEE80211_C_MFP));
	if (d->d_scan_only && nstate >= IEEE80211_S_AUTH)
		return EOPNOTSUPP;
	drv_check_handshake(d, ic, nstate);
	timeout_del(&d->d_scan_to);
	if (nstate != IEEE80211_S_RUN)
		d->d_port_deadline = 0;
	if (nstate != IEEE80211_S_RUN)
		drv_ba_clear(d);
	if (ic->ic_state == IEEE80211_S_RUN && nstate != IEEE80211_S_RUN)
		drv_drop_hwkey(d);
	if (nstate == IEEE80211_S_SCAN)
		CLR(ic->ic_flags, IEEE80211_F_ASCAN);
	if (nstate == IEEE80211_S_AUTH && ic->ic_state == IEEE80211_S_SCAN && drv_refuse_bss(d))
		return 0;
	d->d_nstate = nstate;
	d->d_narg = arg;
	if (d->d_state_busy) {
		d->d_state_again = 1;
		return 0;
	}
	drv_state_send(d);
	return 0;
}

static void
drv_rate_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	struct ifnet *ifp = &ic->ic_if;
	uint8_t rate, bssid[IEEE80211_ADDR_LEN];
	u_int i;
	uint64_t baudrate;
	static const uint32_t ht20_kbps[2][8] = {
		{6500,13000,19500,26000,39000,52000,58500,65000},
		{7200,14400,21700,28900,43300,57800,65000,72200}
	};

	if (d->d_state_busy)
		return;
	pie80211_lock();
	rate = d->d_tx_rate;
	memcpy(bssid, d->d_tx_rate_bssid, sizeof(bssid));
	d->d_tx_rate = 0;
	pie80211_unlock();
	if (rate == 0 || !ISSET(ifp->if_flags, IFF_RUNNING) ||
	    ic->ic_state != IEEE80211_S_RUN || d->d_nstate != IEEE80211_S_RUN ||
	    ni == NULL || memcmp(bssid, ni->ni_bssid, sizeof(bssid)) != 0)
		return;
	if (ISSET(rate, PIE80211_DRV_RATE_MCS)) {
		i = rate & ~(PIE80211_DRV_RATE_MCS | PIE80211_DRV_RATE_SGI);
		if (i >= 8 || !d->d_ht ||
		    !ISSET(ni->ni_flags, IEEE80211_NODE_HT) ||
		    !isset(ic->ic_sup_mcs, i) || !isset(ni->ni_rxmcs, i) ||
		    (ISSET(rate, PIE80211_DRV_RATE_SGI) &&
		    !ISSET(ni->ni_flags, IEEE80211_NODE_HT_SGI20)))
			return;
		ni->ni_txmcs = i;
		baudrate = (uint64_t)ht20_kbps[ISSET(rate, PIE80211_DRV_RATE_SGI) != 0][i] * 1000;
	} else {
		for (i = 0; i < ni->ni_rates.rs_nrates; i++)
			if ((ni->ni_rates.rs_rates[i] & IEEE80211_RATE_VAL) == rate)
				break;
		if (i == ni->ni_rates.rs_nrates)
			return;
		ni->ni_txrate = i;
		baudrate = (uint64_t)rate * 500000;
	}
	d->d_rate_kbps = (uint32_t)(baudrate / 1000);
	if (ifp->if_baudrate != baudrate) {
		ifp->if_baudrate = baudrate;
		if (ifp->if_link_state == LINK_STATE_UP && d->d_host.link != NULL)
			d->d_host.link(d->d_host.ctx, 1, baudrate);
	}
}

static int
drv_dwell(struct pie80211_drv *d)
{
	struct ieee80211com *ic = &d->d_ic;

	return d->d_home_chan != 0 && ic->ic_bss != NULL &&
	    ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan) == d->d_home_chan ? DRV_DWELL_HOME_MSEC : DRV_DWELL_MSEC;
}

static uint32_t
drv_scan_msec(struct pie80211_drv *d)
{
	uint32_t msec = DRV_DWELL_HOME_MSEC - DRV_DWELL_MSEC;
	u_int i;

	for (i = 0; i <= IEEE80211_CHAN_MAX; i++)
		if (isset(d->d_ic.ic_chan_active, i))
			msec += DRV_DWELL_MSEC + DRV_TUNE_MSEC;
	return msec;
}

static void
drv_state_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni;
	enum ieee80211_state ostate;
	uint32_t problem;

	pie80211_lock();
	problem = d->d_state_problem;
	d->d_state_problem = PIE80211_PROBLEM_NONE;
	pie80211_unlock();

	d->d_state_busy = 0;
	if (d->d_state_again) {
		drv_state_send(d);
		return;
	}
	if (!ISSET(ic->ic_if.if_flags, IFF_RUNNING))
		return;
	if (problem != PIE80211_PROBLEM_NONE) {
		ni = ic->ic_bss;
		drv_problem(d, problem, ni);
		if (ni != NULL) {
			struct ieee80211_node *tree = ieee80211_find_node(ic, ni->ni_macaddr);
			if (tree != NULL)
				tree->ni_fails++;
		}
		if (ic->ic_state == IEEE80211_S_SCAN)
			ieee80211_begin_scan(&ic->ic_if);
		else
			ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
		return;
	}
	ostate = ic->ic_state;
	(void)d->d_newstate(ic, d->d_nstate, d->d_narg);
	ni = ic->ic_bss;
	if (ostate != IEEE80211_S_RUN && ic->ic_state == IEEE80211_S_RUN &&
	    ISSET(ic->ic_flags, IEEE80211_F_RSNON) && ni != NULL && !ni->ni_port_valid)
		d->d_port_deadline = pie80211_nsecuptime() + DRV_PORT_SEC * 1000000000ULL;
	if (ic->ic_state == IEEE80211_S_SCAN && !d->d_state_busy)
		timeout_add_msec(&d->d_scan_to, drv_dwell(d));
	if (ic->ic_state == IEEE80211_S_RUN && ni != NULL)
		d->d_home_chan = ieee80211_chan2ieee(ic, ni->ni_chan);
	if (ic->ic_state == IEEE80211_S_RUN && d->d_problem != PIE80211_PROBLEM_NONE &&
	    !ISSET(ic->ic_flags, IEEE80211_F_RSNON))
		drv_problem(d, PIE80211_PROBLEM_NONE, NULL);
	drv_rate_task(d);
}

static void
drv_scan_next(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;

	if (ic->ic_state != IEEE80211_S_SCAN || !ISSET(ic->ic_if.if_flags, IFF_RUNNING))
		return;
	if (d->d_state_busy) {
		timeout_add_msec(&d->d_scan_to, DRV_DWELL_MSEC);
		return;
	}
	CLR(ic->ic_flags, IEEE80211_F_ASCAN);
	ieee80211_next_scan(&ic->ic_if);
}

static void
drv_refuse_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = d->d_icp;

	if (ISSET(ic->ic_if.if_flags, IFF_RUNNING) && ic->ic_state == IEEE80211_S_SCAN &&
	    !d->d_state_busy)
		ieee80211_begin_scan(&ic->ic_if);
}

static void drv_record_recovery(struct pie80211_drv *, uint32_t, int);

/* The key that has worked is forgotten with the last stored network that has it. */
static void
drv_check_good(struct pie80211_drv *d)
{
	struct ieee80211_ess *ess;

	TAILQ_FOREACH(ess, &d->d_icp->ic_ess, ess_next) {
		if (ISSET(ess->flags, IEEE80211_F_PSK) &&
		    memcmp(ess->psk, d->d_good_psk, sizeof(ess->psk)) == 0)
			return;
	}
	d->d_good = 0;
	explicit_bzero(d->d_good_psk, sizeof(d->d_good_psk));
}

/* A network that is not chosen any more is forgotten once the driver has left it. */
static void
drv_settle(struct pie80211_drv *d)
{
	if (d->d_icp->ic_state <= IEEE80211_S_SCAN && d->d_nstate <= IEEE80211_S_SCAN)
		pie80211_ioctl_settle(d->d_icp);
}

static void
drv_watchdog(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct ieee80211_node *ni = ic->ic_bss;

	if (!ISSET(ifp->if_flags, IFF_RUNNING))
		return;
	drv_settle(d);
	if (ifp->if_timer > 0 && --ifp->if_timer == 0) {
		if (ic->ic_state == IEEE80211_S_RUN && ic->ic_mgt_timer == 1)
			drv_record_recovery(d, PIE80211_RECOVERY_BEACONS, 1);
		ieee80211_watchdog(ifp);
	}
	if (ic->ic_state == IEEE80211_S_RUN && ISSET(ic->ic_flags, IEEE80211_F_RSNON) &&
	    ni != NULL && !ni->ni_port_valid) {
		if (d->d_port_deadline != 0 && pie80211_nsecuptime() >= d->d_port_deadline) {
			d->d_port_deadline = 0;
			if ((d->d_problem != PIE80211_PROBLEM_EAPOL_NOACK &&
			    d->d_problem != PIE80211_PROBLEM_KEY_INSTALL) ||
			    d->d_problem_len != ni->ni_esslen ||
			    memcmp(d->d_problem_ssid, ni->ni_essid, ni->ni_esslen) != 0)
				drv_problem(d, PIE80211_PROBLEM_HANDSHAKE_TIMEOUT, ni);
			ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
		}
	} else {
		d->d_port_deadline = 0;
	}
	timeout_add_sec(&d->d_wd_to, 1);
}

static int
drv_set_key(struct ieee80211com *ic, struct ieee80211_node *ni, struct ieee80211_key *k)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;
	struct pie80211_drv_key dk;

	if (k->k_cipher != IEEE80211_CIPHER_CCMP) {
		drv_problem(d, ISSET(k->k_flags, IEEE80211_KEY_GROUP) ?
		    PIE80211_PROBLEM_GROUP_CIPHER : PIE80211_PROBLEM_PAIRWISE_CIPHER, ni);
		return EOPNOTSUPP;
	}
	if (ISSET(k->k_flags, IEEE80211_KEY_IGTK) ||
	    (ni == NULL && !ISSET(k->k_flags, IEEE80211_KEY_GROUP)))
		return ieee80211_set_key(ic, ni, k);
	if (ISSET(k->k_flags, IEEE80211_KEY_GROUP)) {
		if (!d->d_group_ccmp) return ieee80211_set_key(ic,ni,k);
		if (k->k_id > 3 || k->k_len != 16) return EINVAL;
		memset(&dk,0,sizeof(dk));
		memset(dk.addr,255,sizeof(dk.addr));
		dk.id = k->k_id;
		dk.flags = PIE80211_DRV_KEY_GROUP;
		dk.len = 16;
		memcpy(dk.key,k->k_key,16);
		dk.rsc = k->k_rsc[0]; dk.tsc = k->k_tsc;
		dk.generation = drv_group_generation(d,k->k_id);
		d->d_group_hw[k->k_id] = NULL;
		d->d_group_pending[k->k_id] = k;
		d->d_ops->set_key(d->d_softc,&dk);
		explicit_bzero(&dk,sizeof(dk));
		return EBUSY;
	}
	memset(&dk, 0, sizeof(dk));
	memcpy(dk.addr, ni->ni_macaddr, sizeof(dk.addr));
	dk.len = (uint8_t)MIN(k->k_len, sizeof(dk.key));
	memcpy(dk.key, k->k_key, dk.len);
	dk.rsc = k->k_rsc[0];
	dk.tsc = k->k_tsc;
	dk.generation = drv_next_key_generation(d);
	d->d_hwkey = NULL;
	d->d_keypend = k;
	d->d_ops->set_key(d->d_softc, &dk);
	explicit_bzero(&dk, sizeof(dk));
	return EBUSY;
}

static void
drv_delete_key(struct ieee80211com *ic, struct ieee80211_node *ni, struct ieee80211_key *k)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;
	struct pie80211_drv_key dk;

	if (d->d_group_ccmp && ISSET(k->k_flags,IEEE80211_KEY_GROUP) && k->k_id < 4) {
		unsigned id = k->k_id;
		memset(&dk,0,sizeof(dk)); dk.id = id; dk.flags = PIE80211_DRV_KEY_GROUP;
		dk.generation = drv_group_generation(d,id);
		d->d_group_hw[id] = d->d_group_pending[id] = NULL;
		d->d_ops->delete_key(d->d_softc,&dk);
		explicit_bzero(k,sizeof(*k));
		return;
	}
	if (k != d->d_hwkey && k != d->d_keypend) {
		ieee80211_delete_key(ic, ni, k);
		return;
	}
	memset(&dk, 0, sizeof(dk));
	if (ni != NULL)
		memcpy(dk.addr, ni->ni_macaddr, sizeof(dk.addr));
	drv_next_key_generation(d);
	d->d_hwkey = d->d_keypend = NULL;
	d->d_ops->delete_key(d->d_softc, &dk);
	explicit_bzero(k, sizeof(*k));
}

static void
drv_key_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	int error = 0;
	if (ni == NULL || ic->ic_state != IEEE80211_S_RUN) return;
	pie80211_lock();
	if (d->d_key_completed != 0 && d->d_key_completed == d->d_key_generation) {
		d->d_key_completed = 0;
		if (d->d_keypend == &ni->ni_pairwise_key) {
			error = d->d_key_error;
			if (error == 0) d->d_hwkey = d->d_keypend;
			d->d_keypend = NULL;
		}
	}
	for (unsigned id = 0; id < 4; ++id) {
		if (d->d_group_completed[id] == 0 ||
			d->d_group_completed[id] != d->d_group_generation[id]) continue;
		d->d_group_completed[id] = 0;
		if (d->d_group_pending[id] != NULL) {
			if (d->d_group_error[id] != 0) error = d->d_group_error[id];
			else d->d_group_hw[id] = d->d_group_pending[id];
		}
		d->d_group_pending[id] = NULL;
	}
	pie80211_unlock();
	if (error != 0) {
		drv_problem(d,PIE80211_PROBLEM_KEY_INSTALL,ni);
		IEEE80211_SEND_MGMT(ic,ni,IEEE80211_FC0_SUBTYPE_DEAUTH,IEEE80211_REASON_AUTH_LEAVE);
		ieee80211_new_state(ic,IEEE80211_S_SCAN,-1);
		return;
	}
	if (d->d_hwkey == NULL || d->d_keypend != NULL) return;
	for (unsigned id = 0; id < 4; ++id) if (d->d_group_pending[id] != NULL) return;
	if (ISSET(ni->ni_flags,IEEE80211_NODE_TXRXPROT) && !ni->ni_port_valid) {
		ni->ni_port_valid = 1;
		ieee80211_set_link_state(ic,LINK_STATE_UP);
		drv_problem(d,PIE80211_PROBLEM_NONE,NULL);
	}
}

static void
drv_updateedca(struct ieee80211com *ic)
{
	struct pie80211_drv *d = (struct pie80211_drv *)ic;
	struct pie80211_drv_edca e[EDCA_NUM_AC];
	int ac;

	for (ac = 0; ac < EDCA_NUM_AC; ac++) {
		e[ac].aifsn = ic->ic_edca_ac[ac].ac_aifsn;
		e[ac].ecwmin = ic->ic_edca_ac[ac].ac_ecwmin;
		e[ac].ecwmax = ic->ic_edca_ac[ac].ac_ecwmax;
		e[ac].acm = ic->ic_edca_ac[ac].ac_acm;
		e[ac].txop = ic->ic_edca_ac[ac].ac_txoplimit;
	}
	d->d_ops->set_edca(d->d_softc, e);
}

static struct mbuf *
drv_ccmp_hdr(struct mbuf *m, struct ieee80211_key *k)
{
	uint8_t *ivp;
	int hdrlen;

	hdrlen = ieee80211_get_hdrlen(mtod(m, struct ieee80211_frame *));
	M_PREPEND(m, IEEE80211_CCMP_HDRLEN, M_DONTWAIT);
	if (m == NULL)
		return NULL;
	if (m->m_len < hdrlen + IEEE80211_CCMP_HDRLEN &&
	    (m = m_pullup(m, hdrlen + IEEE80211_CCMP_HDRLEN)) == NULL)
		return NULL;
	memmove(mtod(m, uint8_t *), mtod(m, uint8_t *) + IEEE80211_CCMP_HDRLEN, hdrlen);
	ivp = mtod(m, uint8_t *) + hdrlen;
	k->k_tsc++;
	ivp[0] = (uint8_t)k->k_tsc;
	ivp[1] = (uint8_t)(k->k_tsc >> 8);
	ivp[2] = 0;
	ivp[3] = (uint8_t)(k->k_id << 6) | IEEE80211_WEP_EXTIV;
	ivp[4] = (uint8_t)(k->k_tsc >> 16);
	ivp[5] = (uint8_t)(k->k_tsc >> 24);
	ivp[6] = (uint8_t)(k->k_tsc >> 32);
	ivp[7] = (uint8_t)(k->k_tsc >> 40);
	return m;
}

static int
drv_is_eapol(struct mbuf *m, int hdrlen)
{
	static const uint8_t snap[8] = { 0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e };
	uint8_t llc[sizeof(snap)];

	if (m->m_pkthdr.len < hdrlen + (int)sizeof(llc))
		return 0;
	m_copydata(m, hdrlen, sizeof(llc), llc);
	return memcmp(llc, snap, sizeof(llc)) == 0;
}

static int
drv_tx_one(struct pie80211_drv *d, struct mbuf *m, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	struct pie80211_drv_tx tx;
	struct ieee80211_key *k;
	int error, tid = 0;

	memset(&tx, 0, sizeof(tx));
	if (IEEE80211_IS_MULTICAST(wh->i_addr1))
		tx.flags |= PIE80211_DRV_TX_NO_ACK;
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_MGT)
		tx.flags |= PIE80211_DRV_TX_MGMT;
	if (d->d_leaving && wh->i_fc[0] == IEEE80211_FC0_SUBTYPE_DISASSOC)
		tx.flags |= PIE80211_DRV_TX_LEAVE;
	if (ieee80211_has_qos(wh))
		tid = ieee80211_get_qos(wh) & IEEE80211_QOS_TID;
	tx.tid = (uint8_t)tid;
	tx.ac = (uint8_t)ieee80211_up_to_ac(ic, tid);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_DATA &&
	    drv_is_eapol(m, ieee80211_get_hdrlen(wh))) {
		if (++d->d_tx_cookie == 0)
			d->d_tx_cookie = 1;
		tx.cookie = d->d_tx_cookie;
		tx.flags |= PIE80211_DRV_TX_STATUS;
	}
	if (ni == ic->ic_bss && ISSET(ic->ic_caps, IEEE80211_C_TX_AMPDU) &&
	    wh->i_fc[0] == (IEEE80211_FC0_TYPE_DATA | IEEE80211_FC0_SUBTYPE_QOS) &&
	    !ISSET(tx.flags, PIE80211_DRV_TX_NO_ACK | PIE80211_DRV_TX_STATUS) &&
	    (ieee80211_get_qos(wh) & IEEE80211_QOS_ACK_POLICY_MASK) == IEEE80211_QOS_ACK_POLICY_NORMAL &&
	    ni->ni_tx_ba[tid].ba_state == IEEE80211_BA_AGREED && d->d_tx_ba_generation[tid] != 0 &&
	    ni->ni_tx_ba[tid].ba_winsize >= 4) {
		tx.flags |= PIE80211_DRV_TX_AMPDU;
		tx.ampdu_params = ni->ni_ampdu_param & (IEEE80211_AMPDU_PARAM_LE | IEEE80211_AMPDU_PARAM_SS);
		tx.ba_window = ni->ni_tx_ba[tid].ba_winsize;
		tx.ba_generation = d->d_tx_ba_generation[tid];
	}
	if (ISSET(wh->i_fc[1], IEEE80211_FC1_PROTECTED)) {
		k = ieee80211_get_txkey(ic, wh, ni);
		if (k != NULL && k == d->d_hwkey && k->k_cipher == IEEE80211_CIPHER_CCMP) {
			if ((m = drv_ccmp_hdr(m, k)) == NULL)
				return ENOBUFS;
			tx.flags |= PIE80211_DRV_TX_HW_KEY;
		} else if (k != NULL && ISSET(k->k_flags, IEEE80211_KEY_SWCRYPTO)) {
			if ((m = ieee80211_encrypt(ic, m, k)) == NULL)
				return ENOBUFS;
		} else {
			m_freem(m);
			return EIO;
		}
	}
	error = d->d_ops->tx(d->d_softc, m, &tx);
	if (error == 0 && ISSET(tx.flags, PIE80211_DRV_TX_AMPDU) &&
	    ni->ni_tx_ba[tid].ba_timeout_val != 0)
		timeout_add_usec(&ni->ni_tx_ba[tid].ba_to, ni->ni_tx_ba[tid].ba_timeout_val);
	return error;
}

static void
drv_start(struct ifnet *ifp)
{
	struct pie80211_drv *d = ifp->if_softc;
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni;
	struct mbuf *m;

	if (!ISSET(ifp->if_flags, IFF_RUNNING))
		return;
	for (;;) {
		m = mq_dequeue(&ic->ic_mgtq);
		if (m != NULL) {
			ni = m->m_pkthdr.ph_cookie;
		} else {
			if (d->d_leaving)
				break;
			if (ic->ic_state != IEEE80211_S_RUN ||
			    ISSET(ic->ic_xflags, IEEE80211_F_TX_MGMT_ONLY))
				break;
			m = pie80211_ifq_dequeue(&ifp->if_snd);
			if (m == NULL)
				break;
			m = ieee80211_encap(ifp, m, &ni);
			if (m == NULL) {
				ifp->if_oerrors++;
				continue;
			}
		}
		if (drv_tx_one(d, m, ni) != 0)
			ifp->if_oerrors++;
		if (ni != NULL)
			ieee80211_release_node(ic, ni);
	}
}

static int
drv_rx_key_valid(struct ifnet *ifp, struct mbuf *m)
{
	struct pie80211_drv *d = ifp->if_pie_arg;

	return !ISSET(m->m_pkthdr.ph_rxflags, PIE80211_DRV_RX_KEY_GENERATION) ||
	    ISSET(m->m_pkthdr.ph_rxflags, PIE80211_DRV_RX_GROUP_KEY) ||
	    (m->m_pkthdr.ph_key_generation != 0 &&
	    m->m_pkthdr.ph_key_generation == d->d_key_generation);
}

static void
drv_rx_one(struct pie80211_drv *d, struct mbuf *m, struct mbuf_list *ml)
{
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_frame *wh;
	struct ieee80211_rxinfo rxi;
	struct ieee80211_node *ni;
	struct ieee80211_key *k;
	int hdrlen;

	if (ISSET(m->m_pkthdr.ph_rxflags, PIE80211_DRV_RX_DECRYPTED) &&
	    !drv_rx_key_valid(&ic->ic_if, m)) {
		ic->ic_stats.is_rx_wepfail++;
		m_freem(m);
		return;
	}
	if (m->m_pkthdr.len < (int)sizeof(struct ieee80211_frame_min)) {
		ic->ic_stats.is_rx_tooshort++;
		m_freem(m);
		return;
	}
	if ((m = m_pullup(m, MIN(m->m_pkthdr.len, (int)sizeof(struct ieee80211_frame)))) == NULL)
		return;
	wh = mtod(m, struct ieee80211_frame *);
	memset(&rxi, 0, sizeof(rxi));
	/* In dBm, as net80211's limits for a good signal on 5 GHz. */
	rxi.rxi_rssi = (uint8_t)MIN(m->m_pkthdr.ph_rssi, -1);
	rxi.rxi_tstamp = m->m_pkthdr.ph_tstamp;
	if (m->m_pkthdr.ph_freq != 0)
		rxi.rxi_chan = (uint8_t)ieee80211_mhz2ieee(m->m_pkthdr.ph_freq, 0);
	/* Any frame of the access point answers drv_lost_task(). */
	if (ic->ic_state == IEEE80211_S_RUN && IEEE80211_ADDR_EQ(wh->i_addr2, ic->ic_bss->ni_bssid))
		ic->ic_mgt_timer = 0;
	ni = ieee80211_find_rxnode(ic, wh);
	if (d->d_group_ccmp && ISSET(wh->i_fc[1],IEEE80211_FC1_PROTECTED) &&
	    !ISSET(m->m_pkthdr.ph_rxflags,PIE80211_DRV_RX_DECRYPTED)) {
		ic->ic_stats.is_rx_wepfail++;
		m_freem(m); ieee80211_release_node(ic,ni); return;
	}
	if (ISSET(m->m_pkthdr.ph_rxflags, PIE80211_DRV_RX_DECRYPTED)) {
		hdrlen = ieee80211_get_hdrlen(wh);
		if (!ISSET(wh->i_fc[1],IEEE80211_FC1_PROTECTED) ||
		    m->m_pkthdr.len < hdrlen+IEEE80211_CCMP_HDRLEN+IEEE80211_CCMP_MICLEN) {
			ic->ic_stats.is_rx_wepfail++;
			m_freem(m); ieee80211_release_node(ic,ni); return;
		}
		m = m_pullup(m,hdrlen+IEEE80211_CCMP_HDRLEN);
		if (m == NULL) { ieee80211_release_node(ic,ni); return; }
		wh = mtod(m,struct ieee80211_frame *);
		k = ieee80211_get_rxkey(ic,m,ni);
		int group = ISSET(m->m_pkthdr.ph_rxflags,PIE80211_DRV_RX_GROUP_KEY);
		int valid = k != NULL && (group ? d->d_group_ccmp && IEEE80211_IS_MULTICAST(wh->i_addr1) &&
		    ISSET(m->m_pkthdr.ph_rxflags,PIE80211_DRV_RX_KEY_GENERATION) && k->k_id < 4 &&
		    k == d->d_group_hw[k->k_id] && m->m_pkthdr.ph_key_generation == d->d_group_generation[k->k_id] :
		    k == d->d_hwkey);
		if (!valid || k->k_cipher != IEEE80211_CIPHER_CCMP) {
			ic->ic_stats.is_rx_wepfail++;
			m_freem(m); ieee80211_release_node(ic,ni); return;
		}
		m_adj(m, -IEEE80211_CCMP_MICLEN);
		rxi.rxi_flags |= IEEE80211_RXI_HWDEC;
	}
	ieee80211_inputm(&ic->ic_if, m, ni, &rxi, ml);
	ieee80211_release_node(ic, ni);
}

static void
drv_rx_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	struct mbuf *m;

	for (;;) {
		pie80211_lock();
		m = pie80211_ml_dequeue(&d->d_rxq);
		pie80211_unlock();
		if (m == NULL)
			break;
		if (!ISSET(d->d_ic.ic_if.if_flags, IFF_RUNNING)) {
			m_freem(m);
			continue;
		}
		drv_rx_one(d, m, &ml);
	}
	if_input(&d->d_ic.ic_if, &ml);
}

static void
drv_if_input(struct ifnet *ifp, struct mbuf_list *ml)
{
	struct pie80211_drv *d = ifp->if_pie_arg;
	struct mbuf *m;

	/* net80211 takes data in each state. */
	if (ifp->if_link_state != LINK_STATE_UP) {
		pie80211_ml_purge(ml);
		return;
	}
	while ((m = pie80211_ml_dequeue(ml)) != NULL) {
		ifp->if_ipackets++;
		if (d->d_host.input != NULL)
			d->d_host.input(d->d_host.ctx, m);
		else
			m_freem(m);
	}
}

static void
drv_if_link(struct ifnet *ifp)
{
	struct pie80211_drv *d = ifp->if_pie_arg;
	struct ieee80211com *ic = d->d_icp;

	if (ifp->if_link_state == LINK_STATE_UP) {
		if (ic->ic_des_esslen != 0 && ISSET(ic->ic_flags, IEEE80211_F_RSNON) &&
		    ISSET(ic->ic_flags, IEEE80211_F_PSK)) {
			memcpy(d->d_good_psk, ic->ic_psk, sizeof(d->d_good_psk));
			d->d_good = 1;
		}
		d->d_port_deadline = 0;
		drv_problem(d, PIE80211_PROBLEM_NONE, NULL);
	}
	if (d->d_host.link != NULL)
		d->d_host.link(d->d_host.ctx, ifp->if_link_state == LINK_STATE_UP,
		    ifp->if_baudrate);
}

static void
drv_failure(struct pie80211_drv *d,int error)
{
	pie80211_lock();
	d->d_start_error = error;
	pie80211_unlock();
	task_del(systq,&d->d_start_task);
	task_del(systq,&d->d_state_task);
	task_del(systq,&d->d_rejoin_task);
	task_del(systq,&d->d_restart_task);
	pie80211_drv_down(d);
	CLR(d->d_ic.ic_if.if_flags,IFF_UP|IFF_RUNNING);
	drv_problem(d,error == ETIMEDOUT ? PIE80211_PROBLEM_HARDWARE_TIMEOUT : PIE80211_PROBLEM_DRIVER,NULL);
}

static void
drv_failure_task(void *arg)
{
	struct pie80211_drv *d = arg;
	pie80211_lock();
	int error = d->d_failure_error;
	uint64_t attempt = d->d_failure_attempt;
	pie80211_unlock();
	if (error != 0 && attempt == d->d_attempt) drv_failure(d,error);
}

static void
drv_start_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ifnet *ifp = &ic->ic_if;

	if (!ISSET(ifp->if_flags, IFF_UP) || ISSET(ifp->if_flags, IFF_RUNNING))
		return;
	pie80211_lock();
	int error = d->d_start_error;
	int current = d->d_start_attempt == d->d_attempt;
	pie80211_unlock();
	if (!current)
		return;
	if (error != 0) {
		printf("%s: the driver did not start: error %d\n", ifp->if_xname, error);
		if (d->d_reset_start == NULL)
			drv_failure(d, error);
		return;
	}
	if (d->d_problem == PIE80211_PROBLEM_HARDWARE_TIMEOUT || d->d_problem == PIE80211_PROBLEM_DRIVER)
		drv_problem(d,PIE80211_PROBLEM_NONE,NULL);
	SET(ifp->if_flags, IFF_RUNNING);
	pie80211_drv_tx_flow(d, 0);
	timeout_add_sec(&d->d_wd_to, 1);
	ieee80211_begin_scan(ifp);
}

static void
drv_lost_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;

	if (ic->ic_state == IEEE80211_S_RUN && ic->ic_mgt_timer == 0 &&
	    isclr(d->d_listen, ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan)))
		IEEE80211_SEND_MGMT(ic, ic->ic_bss, IEEE80211_FC0_SUBTYPE_PROBE_REQ, 0);
}

static void
drv_rejoin_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = d->d_icp;

	/* A join may be under way before the state shows it. */
	if (ISSET(ic->ic_if.if_flags, IFF_RUNNING) &&
	    (ic->ic_state != IEEE80211_S_SCAN || d->d_nstate > IEEE80211_S_SCAN)) {
		d->d_rejoining = 1;
		ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
		d->d_rejoining = 0;
	}
}

static void
drv_txst_task(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ieee80211com *ic = &d->d_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	u_int lost;

	pie80211_lock();
	lost = d->d_eapol_lost;
	d->d_eapol_lost = 0;
	pie80211_unlock();
	if (lost > 0 && ic->ic_state == IEEE80211_S_RUN && ni != NULL && !ni->ni_port_valid)
		drv_problem(d, PIE80211_PROBLEM_EAPOL_NOACK, ni);
}

static void
drv_txwake_task(void *arg)
{
	struct pie80211_drv *d = arg;

	if (d->d_host.tx_wake != NULL)
		d->d_host.tx_wake(d->d_host.ctx);
}

static void
drv_restart_task(void *arg)
{
	struct pie80211_drv *d = arg;
	int no_leave = d->d_no_leave;

	d->d_no_leave = 1;
	if (d->d_host.restart != NULL)
		d->d_host.restart(d->d_host.ctx);
	d->d_no_leave = no_leave;
}

static void
drv_fault_task(void *arg)
{
	struct pie80211_drv *d = arg;
	int no_leave = d->d_no_leave;

	d->d_no_leave = 1;
	pie80211_drv_down(d);
	d->d_no_leave = no_leave;
}

static int
drv_fm_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct pie80211_drv *d = ic->ic_if.if_pie_arg;

	if (nstate == IEEE80211_S_AUTH && ic->ic_state != IEEE80211_S_RUN && drv_refuse_bss(d))
		return 0;
	drv_check_handshake(d, ic, nstate);
	d->d_nstate = nstate;
	return d->d_newstate(ic, nstate, arg);
}

static int
drv_fm_set_key(struct ieee80211com *ic, struct ieee80211_node *ni, struct ieee80211_key *k)
{
	struct pie80211_drv *d = ic->ic_if.if_pie_arg;

	if (k->k_cipher != IEEE80211_CIPHER_CCMP) {
		drv_problem(d, ISSET(k->k_flags, IEEE80211_KEY_GROUP) ?
		    PIE80211_PROBLEM_GROUP_CIPHER : PIE80211_PROBLEM_PAIRWISE_CIPHER, ni);
		return EOPNOTSUPP;
	}
	return d->d_set_key(ic, ni, k);
}

static void
drv_fm_watchdog(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ifnet *ifp = &d->d_icp->ic_if;

	if (!ISSET(ifp->if_flags, IFF_UP))
		return;
	drv_settle(d);
	if (ifp->if_timer > 0 && --ifp->if_timer == 0 && ifp->if_watchdog != NULL)
		ifp->if_watchdog(ifp);
	timeout_add_sec(&d->d_fm_wd_to, 1);
}

static int
drv_fm_up(struct pie80211_drv *d)
{
	struct ifnet *ifp = &d->d_icp->ic_if;

	if (ISSET(ifp->if_flags, IFF_UP))
		return 0;
	SET(ifp->if_flags, IFF_UP);
	d->d_fmops->init(d->d_softc);
	if (!ISSET(ifp->if_flags, IFF_RUNNING)) {
		CLR(ifp->if_flags, IFF_UP);
		return EIO;
	}
	timeout_add_sec(&d->d_fm_wd_to, 1);
	return 0;
}

static void
drv_fm_down(struct pie80211_drv *d)
{
	struct ifnet *ifp = &d->d_icp->ic_if;

	if (!ISSET(ifp->if_flags, IFF_UP))
		return;
	CLR(ifp->if_flags, IFF_UP);
	timeout_del(&d->d_fm_wd_to);
	d->d_fmops->stop(d->d_softc);
	pie80211_ml_purge(&ifp->if_snd.q_pkts);
}

static void
drv_fm_detach(struct pie80211_drv *d)
{
	struct ifnet *ifp = &d->d_icp->ic_if;

	drv_fm_down(d);
	task_del(systq, &d->d_rejoin_task);
	task_del(systq, &d->d_restart_task);
	task_del(systq, &d->d_fault_task);
	task_del(systq, &d->d_refuse_task);
	d->d_icp->ic_newstate = d->d_newstate;
	d->d_icp->ic_set_key = d->d_set_key;
	ifp->if_pie = NULL;
	ifp->if_pie_arg = NULL;
	explicit_bzero(d->d_good_psk, sizeof(d->d_good_psk));
	free(d, M_DEVBUF, sizeof(*d));
}

struct drv_attach_ic_args {
	struct ieee80211com *ic;
	const struct pie80211_fullmac_ops *ops;
	void *softc;
	struct pie80211_drv *d;
	int error;
};

static void
drv_attach_ic_gated(void *arg)
{
	struct drv_attach_ic_args *a = arg;
	struct pie80211_drv *d;
	struct ifnet *ifp = &a->ic->ic_if;

	d = malloc(sizeof(*d), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (d == NULL) {
		a->error = ENOMEM;
		return;
	}
	d->d_icp = a->ic;
	d->d_fmops = a->ops;
	d->d_softc = a->softc;
	timeout_set(&d->d_fm_wd_to, drv_fm_watchdog, d);
	task_set(&d->d_rejoin_task, drv_rejoin_task, d);
	task_set(&d->d_restart_task, drv_restart_task, d);
	task_set(&d->d_fault_task, drv_fault_task, d);
	task_set(&d->d_refuse_task, drv_refuse_task, d);
	ifp->if_pie = &drv_ifops;
	ifp->if_pie_arg = d;
	d->d_newstate = a->ic->ic_newstate;
	a->ic->ic_newstate = drv_fm_newstate;
	d->d_set_key = a->ic->ic_set_key;
	a->ic->ic_set_key = drv_fm_set_key;
	a->d = d;
	a->error = 0;
}

struct pie80211_drv *
pie80211_drv_attach_ic(struct ieee80211com *ic, const struct pie80211_fullmac_ops *ops, void *softc,
    int *error)
{
	struct drv_attach_ic_args a = { ic, ops, softc, NULL, EINVAL };

	if (ops == NULL || ops->init == NULL || ops->stop == NULL) {
		*error = EINVAL;
		return NULL;
	}
	pie80211_gated(drv_attach_ic_gated, &a);
	*error = a.error;
	return a.d;
}

struct drv_attach_args {
	const struct pie80211_drv_desc *desc;
	const struct pie80211_drv_ops *ops;
	void *softc;
	struct pie80211_drv *d;
	int error;
};

static void
drv_attach_gated(void *arg)
{
	struct drv_attach_args *a = arg;
	const struct pie80211_drv_desc *desc = a->desc;
	struct pie80211_drv *d;
	struct ieee80211com *ic;
	struct ifnet *ifp;
	const struct pie80211_drv_chan *c;
	u_int i, chan, has5 = 0;

	a->error = EINVAL;
	if (ISSET(desc->caps, PIE80211_DRV_CAP_MFP) || desc->nchan == 0 ||
	    desc->nchan > PIE80211_DRV_MAXCHAN)
		return;
	if (ISSET(desc->caps, PIE80211_DRV_CAP_TX_AMPDU) &&
	    (!ISSET(desc->caps, PIE80211_DRV_CAP_HT) || a->ops->set_ba == NULL))
		return;
	d = malloc(sizeof(*d), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (d == NULL) {
		a->error = ENOMEM;
		return;
	}
	ic = &d->d_ic;
	d->d_icp = ic;
	d->d_leave_cap = ISSET(desc->caps, PIE80211_DRV_CAP_TX_LEAVE);
	if (ISSET(desc->caps, PIE80211_DRV_CAP_RESET_START))
		d->d_reset_start = a->ops->reset_start;
	ifp = &ic->ic_if;
	strlcpy(ifp->if_xname, "wlan0", sizeof(ifp->if_xname));
	ifp->if_softc = d;
	ifp->if_start = drv_start;
	ifp->if_pie = &drv_ifops;
	ifp->if_pie_arg = d;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	ic->ic_caps = IEEE80211_C_RSN | IEEE80211_C_QOS | IEEE80211_C_SCANALLBAND;
	if (ISSET(desc->caps, PIE80211_DRV_CAP_SHORT_PREAMBLE))
		SET(ic->ic_caps, IEEE80211_C_SHPREAMBLE);
	if (ISSET(desc->caps, PIE80211_DRV_CAP_SHORT_SLOT))
		SET(ic->ic_caps, IEEE80211_C_SHSLOT);
	if (ISSET(desc->caps, PIE80211_DRV_CAP_HT)) {
		d->d_ht = 1;
		ic->ic_htcaps = desc->ht_cap;
		ic->ic_ampdu_params = desc->ht_ampdu;
		memcpy(ic->ic_sup_mcs, desc->ht_mcs, sizeof(ic->ic_sup_mcs));
		ic->ic_tx_mcs_set = IEEE80211_TX_MCS_SET_DEFINED;
		ic->ic_ampdu_rx_start = drv_ampdu_rx_start;
		ic->ic_ampdu_rx_stop = drv_ampdu_rx_stop;
	}
	if (ISSET(desc->caps, PIE80211_DRV_CAP_TX_AMPDU)) {
		SET(ic->ic_caps, IEEE80211_C_TX_AMPDU);
		ic->ic_ampdu_tx_start = drv_ampdu_tx_start;
		ic->ic_ampdu_tx_stop = drv_ampdu_tx_stop;
	}
	memcpy(ic->ic_myaddr, desc->addr, sizeof(ic->ic_myaddr));
	for (i = 0; i < desc->nchan; i++) {
		c = &desc->chan[i];
		chan = ieee80211_mhz2ieee(c->freq, ISSET(c->flags, PIE80211_DRV_CHAN_5GHZ) ?
		    IEEE80211_CHAN_5GHZ : IEEE80211_CHAN_2GHZ);
		if (chan == 0 || chan > IEEE80211_CHAN_MAX)
			continue;
		ic->ic_channels[chan].ic_freq = c->freq;
		if (ISSET(c->flags, PIE80211_DRV_CHAN_5GHZ)) {
			ic->ic_channels[chan].ic_flags = IEEE80211_CHAN_A;
			has5 = 1;
		} else {
			ic->ic_channels[chan].ic_flags = IEEE80211_CHAN_B | IEEE80211_CHAN_G;
		}
		if (ISSET(c->flags, PIE80211_DRV_CHAN_PASSIVE))
			SET(ic->ic_channels[chan].ic_flags, IEEE80211_CHAN_PASSIVE);
		if (ISSET(c->flags, PIE80211_DRV_CHAN_LISTEN))
			setbit(d->d_listen, chan);
		if (d->d_ht)
			SET(ic->ic_channels[chan].ic_flags, IEEE80211_CHAN_HT);
	}
	ic->ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;
	if (has5)
		ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
	if_attach(ifp);
	ieee80211_ifattach(ifp);
	d->d_newstate = ic->ic_newstate;
	if (d->d_ht) {
		d->d_node_copy = ic->ic_node_copy;
		ic->ic_node_copy = drv_node_copy;
	}
	ic->ic_newstate = drv_newstate;
	ic->ic_set_key = drv_set_key;
	ic->ic_delete_key = drv_delete_key;
	ic->ic_updateedca = drv_updateedca;
	ieee80211_media_init(ifp, ieee80211_media_change, ieee80211_media_status);
	d->d_ops = a->ops;
	d->d_scan_only = ISSET(desc->caps, PIE80211_DRV_CAP_SCAN_ONLY);
	d->d_group_ccmp = ISSET(desc->caps, PIE80211_DRV_CAP_GROUP_CCMP);
	d->d_softc = a->softc;
	timeout_set(&d->d_scan_to, drv_scan_next, d);
	timeout_set(&d->d_wd_to, drv_watchdog, d);
	task_set(&d->d_state_task, drv_state_task, d);
	task_set(&d->d_start_task, drv_start_task, d);
	task_set(&d->d_failure_task, drv_failure_task, d);
	task_set(&d->d_key_task, drv_key_task, d);
	task_set(&d->d_rx_task, drv_rx_task, d);
	task_set(&d->d_lost_task, drv_lost_task, d);
	task_set(&d->d_rejoin_task, drv_rejoin_task, d);
	task_set(&d->d_restart_task, drv_restart_task, d);
	task_set(&d->d_fault_task, drv_fault_task, d);
	task_set(&d->d_refuse_task, drv_refuse_task, d);
	task_set(&d->d_txst_task, drv_txst_task, d);
	task_set(&d->d_txwake_task, drv_txwake_task, d);
	task_set(&d->d_rate_task, drv_rate_task, d);
	a->d = d;
	a->error = 0;
}

struct pie80211_drv *
pie80211_drv_attach(const struct pie80211_drv_desc *desc, const struct pie80211_drv_ops *ops,
    void *softc, int *error)
{
	struct drv_attach_args a = { desc, ops, softc, NULL, EINVAL };

	pie80211_gated(drv_attach_gated, &a);
	*error = a.error;
	return a.d;
}

static void
drv_detach_gated(void *arg)
{
	struct pie80211_drv *d = arg;
	struct ifnet *ifp = &d->d_ic.ic_if;

	if (d->d_fmops != NULL) {
		drv_fm_detach(d);
		return;
	}
	pie80211_drv_down(d);
	task_del(systq, &d->d_state_task);
	task_del(systq, &d->d_start_task);
	task_del(systq, &d->d_failure_task);
	task_del(systq, &d->d_key_task);
	task_del(systq, &d->d_rx_task);
	task_del(systq, &d->d_lost_task);
	task_del(systq, &d->d_rejoin_task);
	task_del(systq, &d->d_restart_task);
	task_del(systq, &d->d_fault_task);
	task_del(systq, &d->d_refuse_task);
	task_del(systq, &d->d_txst_task);
	task_del(systq, &d->d_txwake_task);
	task_del(systq, &d->d_rate_task);
	ieee80211_ifdetach(ifp);
	if_detach(ifp);
	explicit_bzero(d->d_good_psk, sizeof(d->d_good_psk));
	free(d, M_DEVBUF, sizeof(*d));
}

void
pie80211_drv_detach(struct pie80211_drv *d)
{
	pie80211_gated(drv_detach_gated, d);
}

struct drv_channels_args {
	struct pie80211_drv *d;
	const struct pie80211_drv_chan *channels;
	size_t nchan;
	int error;
};

static void
drv_channels_gated(void *arg)
{
	struct drv_channels_args *a = arg;
	struct pie80211_drv *d = a->d;
	struct ieee80211com *ic = d->d_icp;
	uint8_t seen[howmany(IEEE80211_CHAN_MAX + 1, NBBY)] = { 0 };
	u_int i, channel, flags;
	int was_up;

	a->error = EINVAL;
	if (d->d_fmops != NULL) {
		a->error = EOPNOTSUPP;
		return;
	}
	if (a->channels == NULL || a->nchan == 0 || a->nchan > PIE80211_DRV_MAXCHAN)
		return;
	for (i = 0; i < a->nchan; i++) {
		const struct pie80211_drv_chan *c = &a->channels[i];

		if ((c->flags & ~(PIE80211_DRV_CHAN_2GHZ | PIE80211_DRV_CHAN_5GHZ |
		    PIE80211_DRV_CHAN_PASSIVE | PIE80211_DRV_CHAN_LISTEN)) != 0)
			return;
		flags = c->flags & (PIE80211_DRV_CHAN_2GHZ | PIE80211_DRV_CHAN_5GHZ);
		if (flags != PIE80211_DRV_CHAN_2GHZ && flags != PIE80211_DRV_CHAN_5GHZ)
			return;
		flags = flags == PIE80211_DRV_CHAN_2GHZ ? IEEE80211_CHAN_2GHZ : IEEE80211_CHAN_5GHZ;
		channel = ieee80211_mhz2ieee(c->freq, flags);
		if (channel == 0 || channel > IEEE80211_CHAN_MAX || isset(seen, channel) ||
		    ieee80211_ieee2mhz(channel, flags) != c->freq)
			return;
		setbit(seen, channel);
	}
	was_up = ISSET(ic->ic_if.if_flags, IFF_UP);
	pie80211_drv_down(d);
	task_del(systq, &d->d_state_task);
	task_del(systq, &d->d_start_task);
	task_del(systq, &d->d_rejoin_task);
	task_del(systq, &d->d_restart_task);
	task_del(systq, &d->d_fault_task);
	task_del(systq, &d->d_lost_task);
	task_del(systq, &d->d_refuse_task);
	task_del(systq, &d->d_key_task);
	task_del(systq, &d->d_txst_task);
	task_del(systq, &d->d_rate_task);
	pie80211_lock();
	d->d_eapol_lost = 0;
	pie80211_unlock();
	d->d_state_busy = d->d_state_again = 0;
	ieee80211_free_allnodes(ic, 0);
	memset(ic->ic_channels, 0, sizeof(ic->ic_channels));
	memset(d->d_listen, 0, sizeof(d->d_listen));
	ic->ic_modecaps = 0;
	ic->ic_curmode = IEEE80211_MODE_AUTO;
	ic->ic_ibss_chan = NULL;
	if (ic->ic_bss != NULL)
		ic->ic_bss->ni_chan = IEEE80211_CHAN_ANYC;
	for (i = 0; i < a->nchan; i++) {
		const struct pie80211_drv_chan *c = &a->channels[i];

		flags = ISSET(c->flags, PIE80211_DRV_CHAN_5GHZ) ? IEEE80211_CHAN_A :
		    IEEE80211_CHAN_B | IEEE80211_CHAN_G;
		channel = ieee80211_mhz2ieee(c->freq, flags);
		ic->ic_channels[channel].ic_freq = c->freq;
		ic->ic_channels[channel].ic_flags = flags;
		if (d->d_ht)
			SET(ic->ic_channels[channel].ic_flags, IEEE80211_CHAN_HT);
		if (ISSET(c->flags, PIE80211_DRV_CHAN_PASSIVE))
			SET(ic->ic_channels[channel].ic_flags, IEEE80211_CHAN_PASSIVE);
		if (ISSET(c->flags, PIE80211_DRV_CHAN_LISTEN))
			setbit(d->d_listen, channel);
	}
	ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
	ieee80211_channel_init(&ic->ic_if);
	ieee80211_setbasicrates(ic);
	(void)ieee80211_setmode(ic, IEEE80211_MODE_AUTO);
	a->error = was_up ? pie80211_drv_up(d) : 0;
}

int
pie80211_drv_channels(struct pie80211_drv *d, const struct pie80211_drv_chan *channels,
    size_t nchan)
{
	struct drv_channels_args args = { d, channels, nchan, EINVAL };

	if (d == NULL)
		return EINVAL;
	pie80211_gated(drv_channels_gated, &args);
	return args.error;
}

const uint8_t *
pie80211_drv_addr(struct pie80211_drv *d)
{
	return d->d_icp->ic_myaddr;
}

void
pie80211_drv_set_host(struct pie80211_drv *d, const struct pie80211_drv_host *host)
{
	d->d_host = *host;
}

static int
drv_up(struct pie80211_drv *d, void (*start)(void *))
{
	struct ifnet *ifp = &d->d_ic.ic_if;
	int faulted;

	if (ISSET(ifp->if_flags, IFF_UP))
		return 0;
	pie80211_lock();
	faulted = d->d_no_leave && d->d_faulted;
	if (!faulted) {
		if (++d->d_attempt == 0)
			++d->d_attempt;
		d->d_start_error = d->d_failure_error = 0;
		d->d_start_attempt = 0;
	}
	pie80211_unlock();
	if (faulted)
		return ENXIO;
	SET(ifp->if_flags, IFF_UP);
	start(d->d_softc);
	return 0;
}

int
pie80211_drv_up(struct pie80211_drv *d)
{
	if (d->d_fmops != NULL)
		return drv_fm_up(d);
	return drv_up(d, d->d_ops->start);
}

void
pie80211_drv_down(struct pie80211_drv *d)
{
	struct ieee80211com *ic = &d->d_ic;
	struct ifnet *ifp = &ic->ic_if;
	int running = ISSET(ifp->if_flags, IFF_RUNNING);
	int stopped = 0;

	task_del(systq, &d->d_fault_task);
	if (d->d_fmops != NULL) {
		drv_fm_down(d);
		d->d_nstate = IEEE80211_S_INIT;
		drv_settle(d);
		return;
	}
	if (ISSET(ifp->if_flags, IFF_UP) && running && ic->ic_state == IEEE80211_S_RUN &&
	    ic->ic_opmode == IEEE80211_M_STA && d->d_leave_cap && !d->d_no_leave) {
		d->d_leaving = 1;
		IEEE80211_SEND_MGMT(ic, ic->ic_bss, IEEE80211_FC0_SUBTYPE_DISASSOC,
		    IEEE80211_REASON_ASSOC_LEAVE);
		d->d_leaving = 0;
		d->d_ops->stop(d->d_softc);
		stopped = 1;
	}
	drv_ba_clear(d);
	d->d_port_deadline = 0;
	if (!ISSET(ifp->if_flags, IFF_UP))
		return;
	CLR(ifp->if_flags, IFF_UP | IFF_RUNNING);
	task_del(systq,&d->d_start_task);
	timeout_del(&d->d_scan_to);
	timeout_del(&d->d_wd_to);
	d->d_state_busy = d->d_state_again = 0;
	drv_drop_hwkey(d);
	if (running && ic->ic_state != IEEE80211_S_INIT)
		(void)d->d_newstate(ic, IEEE80211_S_INIT, -1);
	d->d_nstate = IEEE80211_S_INIT;
	drv_settle(d);
	pie80211_lock();
	d->d_tx_rate = 0;
	++d->d_attempt;
	pie80211_ml_purge(&d->d_rxq);
	pie80211_unlock();
	pie80211_ml_purge(&ifp->if_snd.q_pkts);
	d->d_rate_kbps = 0;
	if (!stopped)
		d->d_ops->stop(d->d_softc);
	task_del(systq, &d->d_start_task);
	task_del(systq, &d->d_state_task);
	task_del(systq, &d->d_fault_task);
}

int
pie80211_drv_output(struct pie80211_drv *d, struct pie80211_mbuf *m)
{
	struct ieee80211com *ic = d->d_icp;

	if (!ISSET(ic->ic_if.if_flags, IFF_RUNNING) || ic->ic_state != IEEE80211_S_RUN) {
		m_freem(m);
		return ENETDOWN;
	}
	return if_enqueue(&ic->ic_if, m);
}

static const struct {
	uint32_t cmd;
	uint32_t len;
	int set;
	int root;
} drv_cmds[] = {
	{ PIE80211_CMD_JOIN_ADD, sizeof(struct pie80211_join_req), 1, 1 },
	{ PIE80211_CMD_JOIN_STORED, sizeof(struct pie80211_join_req), 1, 1 },
	{ PIE80211_CMD_JOIN_DEL, sizeof(struct pie80211_join_req), 1, 1 },
	{ PIE80211_CMD_JOIN_FLUSH, 0, 1, 1 },
	{ PIE80211_CMD_JOIN_LIST, sizeof(struct pie80211_join_list), 0, 1 },
	{ PIE80211_CMD_SCAN, 0, 1, 1 },
	{ PIE80211_CMD_NODES, sizeof(struct pie80211_nodes), 0, 0 },
	{ PIE80211_CMD_STATUS, sizeof(struct pie80211_status), 0, 0 },
	{ PIE80211_CMD_COUNTRY, sizeof(struct pie80211_country), 1, 1 },
	{ PIE80211_CMD_WATCH, sizeof(struct pie80211_watch), 0, 1 },
	{ PIE80211_CMD_RECOVER, 0, 1, 1 },
	{ PIE80211_CMD_RECOVERY_STATUS, sizeof(struct pie80211_recovery_status), 0, 0 },
	{ PIE80211_CMD_ADDRESS, sizeof(struct pie80211_address), 0, 0 },
	{ PIE80211_CMD_SCAN_TIME, sizeof(uint32_t), 0, 0 },
};

int
pie80211_drv_cmdinfo(uint32_t cmd, size_t *len, int *set, int *root)
{
	size_t i;

	for (i = 0; i < nitems(drv_cmds); i++) {
		if (drv_cmds[i].cmd == cmd) {
			*len = drv_cmds[i].len;
			*set = drv_cmds[i].set;
			*root = drv_cmds[i].root;
			return 0;
		}
	}
	return EOPNOTSUPP;
}

int
pie80211_drv_ioctl(struct pie80211_drv *d, uint32_t cmd, void *data, size_t len)
{
	struct pie80211_watch *watch;
	struct pie80211_status *st;
	const struct pie80211_country *c;
	uint32_t rate;
	int8_t rssi;
	int error;

	if (cmd == PIE80211_CMD_RECOVERY_STATUS) {
		struct pie80211_recovery_status *recovery = data;
		if (len != sizeof(*recovery))
			return EINVAL;
		memset(recovery, 0, sizeof(*recovery));
		pie80211_lock();
		recovery->recoveries = d->d_recoveries;
		recovery->recovery_reason = d->d_recovery_reason;
		if (d->d_recoveries != 0)
			recovery->recovery_age = (uint32_t)((pie80211_nsecuptime() - d->d_recovery_ns) / 1000000000);
		pie80211_unlock();
		return 0;
	}
	if (cmd == PIE80211_CMD_ADDRESS) {
		if (len != sizeof(struct pie80211_address))
			return EINVAL;
		return d->d_fmops != NULL && d->d_fmops->made_address != NULL ?
		    d->d_fmops->made_address(d->d_softc, ((struct pie80211_address *)data)->bytes) :
		    EOPNOTSUPP;
	}
	if (cmd == PIE80211_CMD_SCAN_TIME) {
		if (d->d_fmops != NULL)
			return EOPNOTSUPP;
		if (len != sizeof(uint32_t))
			return EINVAL;
		*(uint32_t *)data = drv_scan_msec(d);
		return 0;
	}
	if (cmd == PIE80211_CMD_WATCH || cmd == PIE80211_CMD_RECOVER) {
		if (d->d_reset_start == NULL)
			return EOPNOTSUPP;
		if (TAILQ_EMPTY(&d->d_ic.ic_ess))
			return ENETDOWN;
		if (cmd == PIE80211_CMD_WATCH) {
			if (len != sizeof(*watch))
				return EINVAL;
			watch = data;
			watch->state = (uint32_t)d->d_ic.ic_state;
			watch->link_up = d->d_ic.ic_if.if_link_state == LINK_STATE_UP;
			pie80211_lock();
			watch->start_error = d->d_start_error;
			pie80211_unlock();
			return 0;
		}
		if (len != 0)
			return EINVAL;
		if (d->d_ic.ic_if.if_link_state == LINK_STATE_UP)
			return EISCONN;
		d->d_no_leave = 1;
		pie80211_drv_down(d);
		d->d_no_leave = 0;
		task_del(systq, &d->d_restart_task);
		task_del(systq, &d->d_rejoin_task);
		return drv_up(d, d->d_reset_start);
	}
	if (d->d_scan_only && (cmd == PIE80211_CMD_JOIN_ADD || cmd == PIE80211_CMD_JOIN_STORED))
		return EOPNOTSUPP;
	if (cmd == PIE80211_CMD_COUNTRY) {
		if (len != sizeof(*c))
			return EINVAL;
		c = data;
		if (d->d_fmops != NULL)
			return d->d_fmops->set_country != NULL ?
			    d->d_fmops->set_country(d->d_softc, c->code) : EOPNOTSUPP;
		return d->d_ops->set_country(d->d_softc, c->code);
	}
	error = pie80211_ioctl((struct pie80211_com *)d->d_icp, cmd, data, len);
	if (cmd == PIE80211_CMD_JOIN_ADD || cmd == PIE80211_CMD_JOIN_STORED ||
	    cmd == PIE80211_CMD_JOIN_DEL || cmd == PIE80211_CMD_JOIN_FLUSH)
		drv_check_good(d);
	if (error == ENETRESET) {
		if (ISSET(d->d_icp->ic_if.if_flags, IFF_RUNNING))
			task_add(systq, &d->d_rejoin_task);
		else
			drv_settle(d);
		error = 0;
	}
	if (error == 0 && cmd == PIE80211_CMD_STATUS) {
		st = data;
		if (d->d_fmops != NULL && d->d_fmops->link_info != NULL &&
		    st->state == PIE80211_STATE_RUN &&
		    d->d_fmops->link_info(d->d_softc, &rssi, &rate) == 0) {
			st->rssi = rssi;
			st->rate_kbps = rate;
		}
		if (d->d_fmops == NULL && st->state == PIE80211_STATE_RUN && d->d_rate_kbps != 0)
			st->rate_kbps = d->d_rate_kbps;
		st->problem = d->d_problem;
		st->problem_ssid.len = d->d_problem_len;
		memcpy(st->problem_ssid.bytes, d->d_problem_ssid, d->d_problem_len);
	}
	return error;
}

void
pie80211_drv_started(struct pie80211_drv *d, int error)
{
	pie80211_lock();
	d->d_start_error = error;
	d->d_start_attempt = d->d_attempt;
	pie80211_unlock();
	task_add(systq, &d->d_start_task);
}

uint64_t
pie80211_drv_start_token(struct pie80211_drv *d)
{
	pie80211_lock();
	uint64_t token = d->d_attempt;
	pie80211_unlock();
	return token;
}

void
pie80211_drv_started_token(struct pie80211_drv *d,uint64_t token,int error)
{
	pie80211_lock();
	int current = token != 0 && token == d->d_attempt;
	if (current) {
		d->d_start_error = error;
		d->d_start_attempt = token;
	}
	pie80211_unlock();
	if (current) task_add(systq,&d->d_start_task);
}

void
pie80211_drv_failed_token(struct pie80211_drv *d,uint64_t token,int error)
{
	if (d == NULL || d->d_fmops != NULL || error == 0) return;
	pie80211_lock();
	int current = token != 0 && token == d->d_attempt;
	if (current) {
		d->d_start_error = d->d_failure_error = error;
		d->d_failure_attempt = token;
	}
	pie80211_unlock();
	if (current) task_add(systq,&d->d_failure_task);
}

void
pie80211_drv_state_done(struct pie80211_drv *d)
{
	task_add(systq, &d->d_state_task);
}

void
pie80211_drv_state_failed(struct pie80211_drv *d, uint32_t problem)
{
	pie80211_lock();
	d->d_state_problem = problem;
	pie80211_unlock();
	task_add(systq, &d->d_state_task);
}

void
pie80211_drv_key_done_generation(struct pie80211_drv *d, uint64_t generation, int error)
{
	int queued = 0;

	pie80211_lock();
	if (generation != 0 && generation == d->d_key_generation) {
		d->d_key_completed = generation;
		d->d_key_error = error;
		queued = 1;
	}
	for (unsigned id = 0; id < 4; ++id) {
		if (generation != 0 && generation == d->d_group_generation[id]) {
			d->d_group_completed[id] = generation;
			d->d_group_error[id] = error;
			queued = 1;
		}
	}
	pie80211_unlock();
	if (queued)
		task_add(systq, &d->d_key_task);
}

void
pie80211_drv_key_done(struct pie80211_drv *d, int error)
{
	uint64_t generation;

	pie80211_lock();
	generation = d->d_key_generation;
	pie80211_unlock();
	pie80211_drv_key_done_generation(d, generation, error);
}

void
pie80211_drv_input(struct pie80211_drv *d, struct pie80211_mbuf *m, const struct pie80211_drv_rx *rx)
{
	int queued = 0;

	m->m_pkthdr.ph_rxflags = rx->flags;
	m->m_pkthdr.ph_key_generation = ISSET(rx->flags, PIE80211_DRV_RX_KEY_GENERATION) ?
	    rx->key_generation : 0;
	m->m_pkthdr.ph_freq = rx->freq;
	m->m_pkthdr.ph_rssi = rx->rssi;
	m->m_pkthdr.ph_tstamp = rx->tstamp;
	pie80211_lock();
	if (d->d_rxq.mh_count < DRV_RXQ_MAX) {
		pie80211_ml_enqueue(&d->d_rxq, m);
		queued = 1;
	}
	pie80211_unlock();
	if (queued)
		task_add(systq, &d->d_rx_task);
	else
		m_freem(m);
}

void
pie80211_drv_tx_done(struct pie80211_drv *d, uint32_t cookie, int acked)
{
	if (acked)
		return;
	pie80211_lock();
	d->d_eapol_lost++;
	pie80211_unlock();
	task_add(systq, &d->d_txst_task);
}

void
pie80211_drv_tx_rate(struct pie80211_drv *d, const uint8_t bssid[6], uint8_t rate)
{
	if (d->d_fmops != NULL)
		return;
	pie80211_lock();
	d->d_tx_rate = rate;
	memcpy(d->d_tx_rate_bssid, bssid, sizeof(d->d_tx_rate_bssid));
	pie80211_unlock();
	task_add(systq, &d->d_rate_task);
}

void
pie80211_drv_tx_flow(struct pie80211_drv *d, int full)
{
	int wake;

	pie80211_lock();
	wake = d->d_tx_full && !full;
	d->d_tx_full = full != 0;
	pie80211_unlock();
	if (wake)
		task_add(systq, &d->d_txwake_task);
}

int
pie80211_drv_tx_stopped(struct pie80211_drv *d)
{
	int full;

	pie80211_lock();
	full = d->d_tx_full;
	pie80211_unlock();
	return full;
}

void
pie80211_drv_lost(struct pie80211_drv *d)
{
	task_add(systq, &d->d_lost_task);
}

void
pie80211_drv_restart(struct pie80211_drv *d)
{
	task_add(systq, &d->d_restart_task);
}

static void
drv_record_recovery(struct pie80211_drv *d, uint32_t reason, int rejoin)
{
	static const char *const what[] = {
		[PIE80211_RECOVERY_BEACONS] = "no beacons",
		[PIE80211_RECOVERY_RECEIVE] = "nothing received",
		[PIE80211_RECOVERY_ANSWERS] = "no answers",
		[PIE80211_RECOVERY_FIRMWARE] = "the firmware stopped",
		[PIE80211_RECOVERY_DRIVER] = "a driver error",
		[PIE80211_RECOVERY_TRANSMIT] = "the access point does not hear the station",
		[PIE80211_RECOVERY_SWITCH] = "the access point changes its channel",
	};

	pie80211_lock();
	d->d_recoveries++;
	d->d_recovery_reason = reason;
	d->d_recovery_ns = pie80211_nsecuptime();
	pie80211_unlock();
	printf("%.15s: %s: %s\n", d->d_icp->ic_if.if_xname, reason < nitems(what) && what[reason] != NULL ?
	    what[reason] : "unknown", rejoin ? "joining again" : "restarting the radio");
}

void
pie80211_drv_recovery(struct pie80211_drv *d, uint32_t reason, int rejoin)
{
	drv_record_recovery(d, reason, rejoin);
	if (rejoin)
		task_add(systq, &d->d_rejoin_task);
}

void
pie80211_drv_fault(struct pie80211_drv *d, int faulted)
{
	pie80211_lock();
	d->d_faulted = faulted != 0;
	pie80211_unlock();
	if (faulted) {
		task_del(systq, &d->d_restart_task);
		task_add(systq, &d->d_fault_task);
	} else
		task_del(systq, &d->d_fault_task);
}

int
pie80211_drv_start_is_automatic(struct pie80211_drv *d)
{
	return d->d_no_leave != 0;
}

void
pie80211_drv_problem(struct pie80211_drv *d, uint32_t problem)
{
	drv_problem(d, problem, problem != PIE80211_PROBLEM_NONE ? d->d_icp->ic_bss : NULL);
}
