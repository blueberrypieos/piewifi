/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * OpenBSD's qwx on PIE: the calls of qwx_pie.h on the platform of
 * qwx_pie_os.h, the firmware it may load, and its attach to
 * PIE80211Family.
 */
#include "qwx_pie.h"
#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_radiotap.h>
#include "crypto/sha2.h"

/* What qwx's headers expect of the file that includes them. */
#define BITS_PER_LONG		64
#define BIT(x)			(1UL << (x))
#include <dev/ic/qwxreg.h>
#include <dev/ic/qwxvar.h>
#include <pie/pci.h>
#include <pie80211/driver.h>
#include <pie80211/fullmac.h>
#include "qwx_pie_kext.h"
#include "qwx_pie_os.h"

#define QWX_PIE_TXPOWER_DBM	10
#define QWX_PIE_FWDIR		"/usr/share/firmware/ath11k/QCA6390/hw2.0/"
#define QWX_PIE_PORT_SEC	10
#define QWX_PIE_SILENT_LINES	10
#define QWX_PIE_SLAB		(256 * 1024)
#define QWX_PIE_BOUNCE_MIN	2048
/* Covers the descriptor the chip writes in front of a received frame. */
#define QWX_PIE_RX_CLEAR	512

/* Packet buffers of one size, a power of two, aligned to it. */
struct qwx_pie_bounce {
	struct qwx_pie_bounce *next;
	char *kva;
	uint64_t phys;
	size_t size;
};

struct qwx_pie_slab {
	struct qwx_pie_slab *next;
	struct qwx_pie_os_dma dma;
	unsigned int count;
	struct qwx_pie_bounce bufs[];
};

struct qwx_pie_dmamem {
	struct qwx_pie_dmamem *next;
	struct qwx_pie_os_dma dma;
	size_t size;
	size_t align;
	int busy;
};

struct qwx_pie {
	struct pie_pci_device *pci;
	void *host;
	uintptr_t regs;
	uint64_t regs_phys;
	uint64_t regs_size;

	struct qwx_softc *sc;
	struct pie80211_drv *drv;
	int attached;		/* net80211 has the ic */
	int in_intr;		/* a message's handler runs */
	int stopping;

	struct {
		int (*fn)(void *);
		void *arg;
	} intr[QWX_PIE_VECTORS];

	struct qwx_pie_bounce *bounces;
	struct qwx_pie_slab *slabs;
	struct qwx_pie_dmamem *mems;
	struct qwx_pie_dmamap *maps;

	struct device *mount_dev;
	void (*mount_fn)(struct device *);
	int (*newstate)(struct ieee80211com *, enum ieee80211_state, int);
	struct timeout port_to;
	u_int silent;		/* no answers since the start or the last join */
};

static const struct {
	const char *name;
	const char *file;
	size_t size;
	uint8_t sha256[SHA256_DIGEST_LENGTH];
} qwx_pie_fw[] = {
	{ "qwx-qca6390-hw2.0-amss", "amss.bin", 3628672, {
	    0x8a, 0xb2, 0xa0, 0x64, 0x22, 0xe3, 0x98, 0x90, 0x12, 0xdf, 0x42, 0x3b, 0xb6, 0xa1, 0x56, 0xfd,
	    0xe2, 0xc3, 0xfe, 0xb4, 0xcd, 0x5d, 0xb4, 0xc5, 0xd3, 0x58, 0x8f, 0x67, 0x4d, 0xc8, 0x72, 0xff } },
	{ "qwx-qca6390-hw2.0-m3", "m3.bin", 266684, {
	    0x19, 0x21, 0xd2, 0x5e, 0xdb, 0x52, 0xf9, 0x0a, 0x7a, 0x0a, 0xcc, 0x72, 0x75, 0x86, 0x1e, 0x14,
	    0x39, 0x9f, 0x90, 0x4d, 0x57, 0x9a, 0xae, 0x9f, 0x7a, 0xb1, 0xc4, 0xd2, 0x85, 0x33, 0xfa, 0xd6 } },
	{ "qwx-qca6390-hw2.0-board-2", "board-2.bin", 231980, {
	    0x4a, 0xa9, 0xf0, 0xfe, 0x15, 0xe9, 0xe2, 0xb6, 0xf9, 0xbb, 0x13, 0xb7, 0x18, 0x7e, 0xd8, 0xce,
	    0x03, 0x5d, 0x9d, 0x46, 0xfb, 0x65, 0xfa, 0xc5, 0xd5, 0xeb, 0xa2, 0xc4, 0xe7, 0xed, 0xc0, 0x91 } },
};

extern const struct cfattach qwx_pci_ca;
int qwx_pie_bring_up(struct ifnet *ifp);
void qwx_stop(struct ifnet *ifp);
void qwx_watchdog(struct ifnet *ifp);
void qwx_free_firmware(struct qwx_softc *sc);
void ieee80211_try_another_bss(struct ieee80211com *ic);

const uint8_t qwx_pie_etheranyaddr[ETHER_ADDR_LEN];
struct taskq qwx_pie_systq = { NULL, &qwx_pie_systq.tq_first, 0 };
struct taskq qwx_pie_nswq = { NULL, &qwx_pie_nswq.tq_first, 1 };
static struct qwx_pie *qwx_pie_one;

/* Memory, time and sleeping. */

void *
qwx_pie_malloc(size_t size, int type, int flags)
{
	void *p;

	while ((p = pie80211_malloc(size, type, flags)) == NULL && !ISSET(flags, M_NOWAIT))
		qwx_pie_delay(10000);
	return p;
}

void *
qwx_pie_mallocarray(size_t n, size_t size, int type, int flags)
{
	size_t total;

	if (__builtin_mul_overflow(n, size, &total))
		return NULL;
	return malloc(total, type, flags);
}

void
qwx_pie_delay(unsigned int us)
{
	qwx_pie_os_delay(us);
}

uint32_t
qwx_pie_random_below(uint32_t n)
{
	uint32_t r, skip;

	if (n < 2)
		return 0;
	skip = -n % n;
	do
		r = arc4random();
	while (r < skip);
	return r % n;
}

/*
 * The address made up at an earlier start. pie-wifi watch stores it, as
 * "02:00:00:00:00:01\n", so that the network knows the board again.
 */
static int
qwx_pie_stored_mac(uint8_t mac[ETHER_ADDR_LEN])
{
	unsigned char *text;
	unsigned int v;
	int i, j, ok = 1;

	if (qwx_pie_os_readfile(QWX_PIE_MACFILE, QWX_PIE_MACLEN, &text) != 0)
		return 0;
	for (i = 0; i < ETHER_ADDR_LEN; i++) {
		for (v = 0, j = 0; j < 2; j++) {
			unsigned char d = text[i * 3 + j];

			if (d >= '0' && d <= '9')
				v = v << 4 | (d - '0');
			else if (d >= 'a' && d <= 'f')
				v = v << 4 | (d - 'a' + 10);
			else
				ok = 0;
		}
		if (text[i * 3 + 2] != (i < ETHER_ADDR_LEN - 1 ? ':' : '\n'))
			ok = 0;
		mac[i] = (uint8_t)v;
	}
	free(text, M_DEVBUF, QWX_PIE_MACLEN);
	return ok && (mac[0] & 3) == 2;
}

/*
 * A chip whose fuses hold no address reports one under Atheros's 00:03:7f,
 * the same on every such board. Two of them could not share a network.
 */
void
qwx_pie_choose_mac(uint8_t mac[ETHER_ADDR_LEN], const uint8_t chip[ETHER_ADDR_LEN])
{
	int i, stored;

	memcpy(mac, chip, ETHER_ADDR_LEN);
	if (!ETHER_IS_MULTICAST(mac) && !ETHER_IS_EQ(mac, etheranyaddr) &&
	    !(mac[0] == 0x00 && mac[1] == 0x03 && mac[2] == 0x7f))
		return;
	stored = qwx_pie_stored_mac(mac);
	if (!stored) {
		for (i = 0; i < ETHER_ADDR_LEN; i++)
			mac[i] = (uint8_t)qwx_pie_random_below(256);
		mac[0] = (mac[0] & 0xfc) | 0x02;
	}
	printf("qwx0: the chip has no address of its own; using %s, %s\n", ether_sprintf(mac),
	    stored ? "made up earlier" : "made up now");
}

/*
 * A handler does not let the gate go: what would end its sleep may come on
 * its own thread, and a stop would free the rings it works on.
 */
int
qwx_pie_sleep(const volatile void *chan, const char *wmesg, uint64_t nsec)
{
	if (qwx_pie_one->in_intr)
		return EWOULDBLOCK;
	return qwx_pie_os_sleep(qwx_pie_one->host, chan, nsec) != 0 ? EWOULDBLOCK : 0;
}

void
qwx_pie_wakeup(const volatile void *chan)
{
	qwx_pie_os_wakeup(qwx_pie_one->host, chan);
}

void
refcnt_init(struct refcnt *r)
{
	r->r_refs = 1;
}

void
refcnt_take(struct refcnt *r)
{
	r->r_refs++;
}

int
refcnt_rele(struct refcnt *r)
{
	KASSERT(r->r_refs > 0);
	return --r->r_refs == 0;
}

void
refcnt_rele_wake(struct refcnt *r)
{
	if (refcnt_rele(r))
		qwx_pie_wakeup(r);
}

void
refcnt_finalize(struct refcnt *r, const char *wmesg)
{
	(void)refcnt_rele(r);
	while (r->r_refs > 0)
		(void)qwx_pie_sleep(r, wmesg, INFSLP);
}

void
qwx_pie_rw_init(struct rwlock *rw, const char *name)
{
	*rw = (struct rwlock){ .rw_name = name };
}

int
qwx_pie_rw_enter(struct rwlock *rw, int flags)
{
	while (rw->rw_held) {
		if (ISSET(flags, RW_NOSLEEP))
			return EBUSY;
		rw->rw_waiters++;
		(void)qwx_pie_sleep(rw, rw->rw_name, INFSLP);
		rw->rw_waiters--;
	}
	rw->rw_held = 1;
	return 0;
}

void
qwx_pie_rw_exit(struct rwlock *rw)
{
	KASSERT(rw->rw_held);
	rw->rw_held = 0;
	if (rw->rw_waiters > 0)
		qwx_pie_wakeup(rw);
}

/* Tasks. The gate covers the queues. */

int
qwx_pie_task_add(struct taskq *tq, struct task *t)
{
	if (qwx_pie_one == NULL || qwx_pie_one->stopping || t->tk_queued)
		return 0;
	t->tk_next = NULL;
	t->tk_link = tq->tq_last;
	*tq->tq_last = t;
	tq->tq_last = &t->tk_next;
	t->tk_queued = 1;
	qwx_pie_os_kick(qwx_pie_one->host, tq->tq_id);
	return 1;
}

int
qwx_pie_task_del(struct taskq *tq, struct task *t)
{
	if (!t->tk_queued)
		return 0;
	if (t->tk_next != NULL)
		t->tk_next->tk_link = t->tk_link;
	else
		tq->tq_last = t->tk_link;
	*t->tk_link = t->tk_next;
	t->tk_next = NULL;
	t->tk_link = NULL;
	t->tk_queued = 0;
	return 1;
}

static void
qwx_pie_run_queue(void *arg)
{
	struct taskq *tq = arg;
	struct task *t;

	while ((t = tq->tq_first) != NULL) {
		(void)qwx_pie_task_del(tq, t);
		t->tk_fn(t->tk_arg);
	}
}

void
qwx_pie_run_tasks(struct qwx_pie *p, int queue)
{
	pie80211_gated(qwx_pie_run_queue, queue == 0 ? &qwx_pie_systq : &qwx_pie_nswq);
}

/* Packet buffers. */

/*
 * Make room for hlen bytes at skip bytes into the packet, and give the
 * mbuf the room is in and its offset there. The room at the front of a
 * packet stays in its first mbuf. NULL leaves the packet as it was.
 */
struct mbuf *
qwx_pie_m_makespace(struct mbuf *m0, int skip, int hlen, int *off)
{
	struct mbuf *m = m0, *tail = NULL, *room = NULL;
	int at = skip, rest;

	if (skip < 0 || hlen < 0 || hlen > MLEN)
		return NULL;
	while (m != NULL && at > (int)m->m_len) {
		at -= (int)m->m_len;
		m = m->m_next;
	}
	if (m == NULL)
		return NULL;
	if (at == 0 && pie80211_m_leadingspace(m) >= hlen) {
		m->m_data -= hlen;
		m->m_len += (u_int)hlen;
		goto done;
	}
	rest = (int)m->m_len - at;
	if (m_trailingspace(m) >= hlen) {
		memmove(m->m_data + at + hlen, m->m_data + at, (size_t)rest);
		m->m_len += (u_int)hlen;
		goto done;
	}
	if (rest > 0) {
		tail = m_get(M_DONTWAIT, MT_DATA);
		if (tail == NULL)
			return NULL;
		if (rest > MLEN && MCLGETL(tail, M_DONTWAIT, (u_int)rest) == NULL) {
			m_free(tail);
			return NULL;
		}
	}
	/* Room for hlen in m once its tail is gone, or in an mbuf of its own. */
	if (at > 0 && m_trailingspace(m) + rest < hlen) {
		room = m_get(M_DONTWAIT, MT_DATA);
		if (room == NULL) {
			m_free(tail);
			return NULL;
		}
	}
	if (tail != NULL) {
		memcpy(tail->m_data, m->m_data + at, (size_t)rest);
		tail->m_len = (u_int)rest;
		tail->m_next = m->m_next;
		m->m_next = tail;
		m->m_len = (u_int)at;
	}
	if (room != NULL) {
		room->m_next = m->m_next;
		m->m_next = room;
		m = room;
		at = 0;
	} else if (at == 0)
		m->m_data = ISSET(m->m_flags, M_EXT) ? m->m_ext.ext_buf : m->m_dat;
	m->m_len = (u_int)(at + hlen);
done:
	if (ISSET(m0->m_flags, M_PKTHDR))
		m0->m_pkthdr.len += hlen;
	*off = at;
	return m;
}

/* Write len bytes at off into the packet, which grows as far as it must. */
int
qwx_pie_m_copyback(struct mbuf *m0, int off, int len, const void *p)
{
	const char *from = p;
	struct mbuf *m, *last, *more;
	int have = 0, need, n;

	if (off < 0 || len < 0 || len > INT32_MAX - off)
		return EINVAL;
	for (m = last = m0; m != NULL; m = m->m_next) {
		have += (int)m->m_len;
		last = m;
	}
	for (need = off + len - have; need > 0; need -= n) {
		n = MIN(need, m_trailingspace(last));
		if (n == 0) {
			more = m_get(M_DONTWAIT, MT_DATA);
			if (more == NULL)
				return ENOBUFS;
			if (need > MLEN && MCLGETL(more, M_DONTWAIT, MCLBYTES) == NULL) {
				m_free(more);
				return ENOBUFS;
			}
			last->m_next = more;
			last = more;
			continue;
		}
		memset(last->m_data + last->m_len, 0, (size_t)n);
		last->m_len += (u_int)n;
		if (ISSET(m0->m_flags, M_PKTHDR))
			m0->m_pkthdr.len += n;
	}
	for (m = m0; len > 0; m = m->m_next) {
		if (off >= (int)m->m_len) {
			off -= (int)m->m_len;
			continue;
		}
		n = MIN(len, (int)m->m_len - off);
		memcpy(m->m_data + off, from, (size_t)n);
		from += n;
		len -= n;
		off = 0;
	}
	return 0;
}

/* DMA. */

static struct qwx_pie_bounce *
qwx_pie_bounce_get(struct qwx_pie *p, size_t want)
{
	struct qwx_pie_bounce **link, *b;
	struct qwx_pie_slab *slab;
	size_t size = QWX_PIE_BOUNCE_MIN, total;
	unsigned int i, count;

	while (size < want)
		size *= 2;
	for (link = &p->bounces; (b = *link) != NULL; link = &b->next) {
		if (b->size == size) {
			*link = b->next;
			b->next = NULL;
			return b;
		}
	}
	total = MAX(size, QWX_PIE_SLAB);
	count = (unsigned int)(total / size);
	slab = malloc(sizeof(*slab) + count * sizeof(slab->bufs[0]), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (slab == NULL)
		return NULL;
	if (qwx_pie_os_dma_alloc(total, size, &slab->dma) != 0) {
		free(slab, M_DEVBUF, sizeof(*slab) + count * sizeof(slab->bufs[0]));
		return NULL;
	}
	slab->count = count;
	slab->next = p->slabs;
	p->slabs = slab;
	for (i = 0; i < count; i++) {
		b = &slab->bufs[i];
		b->kva = (char *)slab->dma.kva + i * size;
		b->phys = slab->dma.phys + i * size;
		b->size = size;
		if (i > 0) {
			b->next = p->bounces;
			p->bounces = b;
		}
	}
	return &slab->bufs[0];
}

int
bus_dmamap_create(bus_dma_tag_t t, bus_size_t size, int nsegs, bus_size_t maxseg,
    bus_size_t boundary, int flags, bus_dmamap_t *mapp)
{
	struct qwx_pie_dmamap *map;

	*mapp = NULL;
	if (size == 0 || size > UINT32_MAX || maxseg < size || boundary != 0)
		return EINVAL;
	map = malloc(sizeof(*map), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (map == NULL)
		return ENOMEM;
	map->pm_size = size;
	map->pm_next = t->maps;
	if (map->pm_next != NULL)
		map->pm_next->pm_link = &map->pm_next;
	map->pm_link = &t->maps;
	t->maps = map;
	*mapp = map;
	return 0;
}

void
bus_dmamap_destroy(bus_dma_tag_t t, bus_dmamap_t map)
{
	if (map == NULL)
		return;
	/* The mbuf may be gone, so what is loaded is dropped, not copied. */
	if (map->pm_bounce != NULL) {
		map->pm_bounce->next = t->bounces;
		t->bounces = map->pm_bounce;
	}
	if (map->pm_next != NULL)
		map->pm_next->pm_link = map->pm_link;
	*map->pm_link = map->pm_next;
	free(map, M_DEVBUF, sizeof(*map));
}

static int
qwx_pie_gather(void *arg, const void *data, size_t len)
{
	char **to = arg;

	memcpy(*to, data, len);
	*to += len;
	return 0;
}

static int
qwx_pie_bounce_fill(struct qwx_pie_dmamap *map)
{
	char *to = map->pm_bounce->kva;

	return pie80211_m_foreach(map->pm_mbuf, qwx_pie_gather, &to);
}

int
bus_dmamap_load_mbuf(bus_dma_tag_t t, bus_dmamap_t map, struct mbuf *m, int flags)
{
	size_t len = pie80211_m_pktlen(m);
	int read = ISSET(flags, BUS_DMA_READ);

	if (len == 0)
		return EINVAL;
	/* The chip fills one buffer, so a chain cannot take what it writes. */
	if (len > map->pm_size || (read && len > m->m_len))
		return EFBIG;
	if (map->pm_bounce == NULL) {
		map->pm_bounce = qwx_pie_bounce_get(t, map->pm_size);
		if (map->pm_bounce == NULL)
			return ENOMEM;
	}
	map->pm_mbuf = m;
	map->pm_read = read;
	map->pm_copied = 0;
	if (read) {
		map->pm_data = m->m_data;
		/* No mark of the last frame may pass for one of the next. */
		memset(map->pm_bounce->kva, 0, MIN(len, QWX_PIE_RX_CLEAR));
	} else if (qwx_pie_bounce_fill(map) != 0) {
		map->pm_mbuf = NULL;
		return EINVAL;
	}
	qwx_pie_wmb();
	map->dm_mapsize = len;
	map->dm_nsegs = 1;
	map->dm_segs[0].ds_addr = map->pm_bounce->phys;
	map->dm_segs[0].ds_len = len;
	return 0;
}

int
bus_dmamap_load_raw(bus_dma_tag_t t, bus_dmamap_t map, bus_dma_segment_t *segs, int nsegs,
    bus_size_t size, int flags)
{
	if (nsegs != 1 || size > map->pm_size || size > segs[0].ds_len)
		return EINVAL;
	map->pm_mbuf = NULL;
	map->dm_mapsize = size;
	map->dm_nsegs = 1;
	map->dm_segs[0] = segs[0];
	map->dm_segs[0].ds_len = size;
	return 0;
}

static void
qwx_pie_bounce_out(struct qwx_pie_dmamap *map)
{
	qwx_pie_rmb();
	memcpy(map->pm_data, map->pm_bounce->kva, map->dm_mapsize);
	map->pm_copied = 1;
}

void
bus_dmamap_unload(bus_dma_tag_t t, bus_dmamap_t map)
{
	if (map->pm_mbuf != NULL && map->pm_read && !map->pm_copied)
		qwx_pie_bounce_out(map);
	map->pm_mbuf = NULL;
	map->pm_data = NULL;
	map->dm_mapsize = 0;
	map->dm_nsegs = 0;
}

void
bus_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t map, bus_addr_t off, bus_size_t len, int ops)
{
	if (ISSET(ops, BUS_DMASYNC_POSTREAD))
		qwx_pie_rmb();
	if (map->pm_mbuf != NULL && map->pm_read) {
		if (ISSET(ops, BUS_DMASYNC_POSTREAD))
			qwx_pie_bounce_out(map);
		if (ISSET(ops, BUS_DMASYNC_PREREAD))
			map->pm_copied = 0;
	} else if (map->pm_mbuf != NULL && ISSET(ops, BUS_DMASYNC_PREWRITE) &&
	    pie80211_m_pktlen(map->pm_mbuf) == map->dm_mapsize)
		(void)qwx_pie_bounce_fill(map);
	if (ISSET(ops, BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE | BUS_DMASYNC_POSTWRITE))
		qwx_pie_wmb();
}

/*
 * The firmware's memory is up to megabytes long, and qwx frees and
 * allocates it each time the interface comes up. What is freed is kept for
 * the next request of its size, as so much contiguous memory may not be
 * found again later.
 */
int
bus_dmamem_alloc_range(bus_dma_tag_t t, bus_size_t size, bus_size_t align, bus_size_t boundary,
    bus_dma_segment_t *segs, int nsegs, int *rsegs, int flags, bus_addr_t low, bus_addr_t high)
{
	struct qwx_pie_dmamem *mem;

	*rsegs = 0;
	if (align == 0)
		align = 16;
	if (size == 0 || size > UINT32_MAX || nsegs < 1 || boundary != 0 || low != 0 ||
	    high < 0xffffffff || (align & (align - 1)) != 0)
		return EINVAL;
	for (mem = t->mems; mem != NULL; mem = mem->next) {
		if (!mem->busy && mem->size == size && mem->align == align)
			break;
	}
	if (mem == NULL) {
		mem = malloc(sizeof(*mem), M_DEVBUF, M_NOWAIT | M_ZERO);
		if (mem == NULL)
			return ENOMEM;
		if (qwx_pie_os_dma_alloc(size, align, &mem->dma) != 0) {
			free(mem, M_DEVBUF, sizeof(*mem));
			return ENOMEM;
		}
		mem->size = size;
		mem->align = align;
		mem->next = t->mems;
		t->mems = mem;
	}
	mem->busy = 1;
	memset(mem->dma.kva, 0, size);
	segs[0] = (bus_dma_segment_t){ .ds_addr = mem->dma.phys, .ds_len = size, .ds_mem = mem };
	*rsegs = 1;
	return 0;
}

void
bus_dmamem_free(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs)
{
	segs[0].ds_mem->busy = 0;
}

int
bus_dmamem_map(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs, size_t size, caddr_t *kvap,
    int flags)
{
	*kvap = segs[0].ds_mem->dma.kva;
	return 0;
}

static void
qwx_pie_dma_free_all(struct qwx_pie *p)
{
	struct qwx_pie_slab *slab;
	struct qwx_pie_dmamem *mem;

	while (p->maps != NULL)
		bus_dmamap_destroy(p, p->maps);
	p->bounces = NULL;
	while ((slab = p->slabs) != NULL) {
		p->slabs = slab->next;
		qwx_pie_os_dma_free(&slab->dma);
		free(slab, M_DEVBUF, sizeof(*slab) + slab->count * sizeof(slab->bufs[0]));
	}
	while ((mem = p->mems) != NULL) {
		p->mems = mem->next;
		qwx_pie_os_dma_free(&mem->dma);
		free(mem, M_DEVBUF, sizeof(*mem));
	}
}

/* PCI. */

int
qwx_pie_matchbyid(struct pci_attach_args *pa, const struct pci_matchid *ids, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		if (PCI_VENDOR(pa->pa_id) == ids[i].pm_vid && PCI_PRODUCT(pa->pa_id) == ids[i].pm_pid)
			return 1;
	}
	return 0;
}

pcireg_t
qwx_pie_conf_read(pcitag_t tag, int reg)
{
	return pie_pci_read32(tag->pci, (uint16_t)reg);
}

void
qwx_pie_conf_write(pcitag_t tag, int reg, pcireg_t v)
{
	pie_pci_write32(tag->pci, (uint16_t)reg, v);
}

int
qwx_pie_get_capability(pcitag_t tag, int id, int *off, pcireg_t *val)
{
	uint8_t at = pie_pci_find_capability(tag->pci, (uint8_t)id);

	if (at == 0)
		return 0;
	if (off != NULL)
		*off = at;
	if (val != NULL)
		*val = qwx_pie_conf_read(tag, at);
	return 1;
}

int
qwx_pie_mapreg_map(struct pci_attach_args *pa, int reg, bus_space_tag_t *st,
    bus_space_handle_t *sh, bus_addr_t *base, bus_size_t *size)
{
	struct qwx_pie *p = pa->pa_tag;

	if (reg != PCI_MAPREG_START || p->regs == 0)
		return ENXIO;
	*st = p;
	*sh = p->regs;
	*base = p->regs_phys;
	*size = p->regs_size;
	return 0;
}

void
qwx_pie_set_powerstate(pcitag_t tag, int state)
{
	pcireg_t v;
	int off;

	if (!qwx_pie_get_capability(tag, PCI_CAP_PWRMGMT, &off, NULL))
		return;
	v = qwx_pie_conf_read(tag, off + PCI_PMCSR);
	if ((int)(v & PCI_PMCSR_STATE_MASK) == state)
		return;
	qwx_pie_conf_write(tag, off + PCI_PMCSR, (v & ~PCI_PMCSR_STATE_MASK) | (pcireg_t)state);
	qwx_pie_delay(10000);
}

/* The chip's rings get the address and the data that its MSI capability has. */
int
qwx_pie_enable_msivec(pcitag_t tag, int n)
{
	pcireg_t v;
	int error;

	if (n != QWX_PIE_VECTORS)
		return ENOTSUP;
	error = pie_pci_enable_messages(tag->pci, QWX_PIE_VECTORS);
	if (error == 0 && (!qwx_pie_get_capability(tag, PCI_CAP_MSI, NULL, &v) ||
	    !ISSET(v, PCI_MSI_MC_MSIE)))
		return ENOTSUP;
	return error;
}

void *
qwx_pie_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int (*fn)(void *), void *arg)
{
	if (ih < 0 || ih >= QWX_PIE_VECTORS || pc->intr[ih].fn != NULL)
		return NULL;
	pc->intr[ih].arg = arg;
	pc->intr[ih].fn = fn;
	return &pc->intr[ih];
}

void
qwx_pie_intr_disestablish(pci_chipset_tag_t pc, void *cookie)
{
	int i;

	for (i = 0; i < QWX_PIE_VECTORS; i++) {
		if (cookie == &pc->intr[i])
			pc->intr[i].fn = NULL;
	}
}

struct qwx_pie_message {
	struct qwx_pie *p;
	unsigned int vector;
};

static void
qwx_pie_intr_gated(void *arg)
{
	struct qwx_pie_message *msg = arg;
	struct qwx_pie *p = msg->p;

	if (p->intr[msg->vector].fn == NULL)
		return;
	p->in_intr = 1;
	(void)p->intr[msg->vector].fn(p->intr[msg->vector].arg);
	p->in_intr = 0;
}

void
qwx_pie_intr(struct qwx_pie *p, unsigned int vector)
{
	struct qwx_pie_message msg = { p, vector };

	if (vector < QWX_PIE_VECTORS)
		pie80211_gated(qwx_pie_intr_gated, &msg);
}

/* The firmware. */

int
qwx_pie_loadfirmware(const char *name, unsigned char **bufp, size_t *lenp)
{
	uint8_t digest[SHA256_DIGEST_LENGTH];
	unsigned char *buf;
	char path[128];
	SHA2_CTX ctx;
	size_t i;
	int error;

	*bufp = NULL;
	*lenp = 0;
	for (i = 0; i < nitems(qwx_pie_fw) && strcmp(name, qwx_pie_fw[i].name) != 0; i++)
		;
	if (i == nitems(qwx_pie_fw))
		return ENOENT;
	snprintf(path, sizeof(path), "%s%s", QWX_PIE_FWDIR, qwx_pie_fw[i].file);
	error = qwx_pie_os_readfile(path, qwx_pie_fw[i].size, &buf);
	if (error == 0) {
		SHA256Init(&ctx);
		SHA256Update(&ctx, buf, qwx_pie_fw[i].size);
		SHA256Final(digest, &ctx);
		if (memcmp(digest, qwx_pie_fw[i].sha256, sizeof(digest)) != 0) {
			free(buf, M_DEVBUF, qwx_pie_fw[i].size);
			error = EFBIG;
		}
	}
	if (error == EFBIG) {
		printf("qwx: %s is not the file this driver knows; not used\n", path);
		return EINVAL;
	}
	if (error != 0)
		return error;
	*bufp = buf;
	*lenp = qwx_pie_fw[i].size;
	return 0;
}

void
qwx_pie_mountroot(struct device *dev, void (*fn)(struct device *))
{
	qwx_pie_one->mount_dev = dev;
	qwx_pie_one->mount_fn = fn;
}

int
qwx_pie_txpower_dbm(void)
{
	return QWX_PIE_TXPOWER_DBM;
}

/* The link, in the gate. */

void
qwx_pie_problem(struct ifnet *ifp, uint32_t problem)
{
	if (ifp->if_pie_arg != NULL)
		pie80211_drv_problem(ifp->if_pie_arg, problem);
}

void
qwx_pie_recovery(struct ifnet *ifp, uint32_t reason, int rejoin)
{
	if (ifp->if_pie_arg != NULL)
		pie80211_drv_recovery(ifp->if_pie_arg, reason, rejoin);
}

/*
 * qwx forgets all access points before it scans, so that net80211 would choose
 * the silent one again. Take the next one of the last scan, if there is one.
 */
static int
qwx_pie_next_ap(struct qwx_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	uint8_t last[IEEE80211_ADDR_LEN];

	do {
		IEEE80211_ADDR_COPY(last, ic->ic_bss->ni_macaddr);
		ieee80211_try_another_bss(ic);
		if (IEEE80211_ADDR_EQ(last, ic->ic_bss->ni_macaddr))
			return 0;
		/* The family has refused it if no change of state has begun. */
	} while (sc->task_refs.r_refs == 1);
	/* From an association, net80211 would send nothing. */
	sc->ns_arg = IEEE80211_FC0_SUBTYPE_AUTH;
	return 1;
}

/* The first ten: an access point may stay silent for hours. */
static void
qwx_pie_log_silent(struct ieee80211com *ic)
{
	if (qwx_pie_one->silent >= QWX_PIE_SILENT_LINES)
		return;
	qwx_pie_one->silent++;
	printf("%s: the access point on channel %u, %d dBm, does not answer the %s\n",
	    ic->ic_if.if_xname, ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan),
	    (int8_t)ic->ic_bss->ni_rssi,
	    ic->ic_state == IEEE80211_S_AUTH ? "authentication" : "association");
}

/* An access point that is not heard has not answered the probe request either. */
static void
qwx_pie_watchdog(struct ifnet *ifp)
{
	struct qwx_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;

	if (ic->ic_state == IEEE80211_S_RUN && sc->ns_nstate == IEEE80211_S_RUN &&
	    ic->ic_mgt_timer == 1) {
		ic->ic_mgt_timer = 0;
		qwx_pie_recovery(ifp, PIE80211_RECOVERY_BEACONS, 1);
	}
	/* A change of state is under way: it sets the timer anew, or ends it. */
	if ((ic->ic_state == IEEE80211_S_AUTH || ic->ic_state == IEEE80211_S_ASSOC) &&
	    sc->ns_nstate != ic->ic_state && ic->ic_mgt_timer == 1)
		ic->ic_mgt_timer = 2;
	/* One reference: no change of state is under way. */
	if ((ic->ic_state == IEEE80211_S_AUTH || ic->ic_state == IEEE80211_S_ASSOC) &&
	    sc->ns_nstate == ic->ic_state && ic->ic_mgt_timer == 1 &&
	    sc->task_refs.r_refs == 1) {
		qwx_pie_log_silent(ic);
		if (qwx_pie_next_ap(sc))
			ic->ic_mgt_timer = 0;
	}
	qwx_watchdog(ifp);
}

static int
qwx_pie_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct qwx_pie *p = qwx_pie_one;
	int error = p->newstate(ic, nstate, arg);

	if (ic->ic_state == IEEE80211_S_RUN)
		p->silent = 0;
	if (ic->ic_state == IEEE80211_S_RUN && ISSET(ic->ic_flags, IEEE80211_F_RSNON))
		timeout_add_sec(&p->port_to, QWX_PIE_PORT_SEC);
	else
		timeout_del(&p->port_to);
	return error;
}

static void
qwx_pie_port_timeout(void *arg)
{
	struct qwx_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;

	if (ic->ic_state != IEEE80211_S_RUN || sc->ns_nstate != IEEE80211_S_RUN ||
	    ic->ic_bss->ni_port_valid)
		return;
	qwx_pie_problem(&ic->ic_if, PIE80211_PROBLEM_HANDSHAKE_TIMEOUT);
	ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
}

/* Tell the access point, and give the frame time to go out. */
static void
qwx_pie_leave(struct qwx_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;

	if (ic->ic_state != IEEE80211_S_RUN || sc->ns_nstate != IEEE80211_S_RUN ||
	    ISSET(sc->sc_flags, BIT(ATH11K_FLAG_CRASH_FLUSH)))
		return;
	ic->ic_xflags |= IEEE80211_F_TX_MGMT_ONLY;
	if (IEEE80211_SEND_MGMT(ic, ic->ic_bss, IEEE80211_FC0_SUBTYPE_DISASSOC,
	    IEEE80211_REASON_ASSOC_LEAVE) == 0 && sc->sc_vif.txmgmt.queued > 0)
		(void)tsleep_nsec(&sc->sc_vif.txmgmt.queued, 0, "qwxlv", MSEC_TO_NSEC(500));
}

/* The family's operations, in the gate. */

static void
qwx_pie_init(void *softc)
{
	struct qwx_softc *sc = softc;
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	rw_enter_write(&sc->ioctl_rwl);
	if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) == IFF_UP) {
		qwx_free_firmware(sc);
		qwx_pie_one->silent = 0;
		(void)qwx_pie_bring_up(ifp);
	}
	rw_exit(&sc->ioctl_rwl);
}

static void
qwx_pie_stop(void *softc)
{
	struct qwx_softc *sc = softc;
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	rw_enter_write(&sc->ioctl_rwl);
	if (ISSET(ifp->if_flags, IFF_RUNNING)) {
		qwx_pie_leave(sc);
		qwx_stop(ifp);
	}
	rw_exit(&sc->ioctl_rwl);
}

/*
 * The firmware takes a country as it starts, so a running one starts again,
 * and so does one that failed. A start on its way takes the new country itself,
 * also while it is undone.
 */
static int
qwx_pie_set_country(void *softc, const char code[2])
{
	struct qwx_softc *sc = softc;

	if (memcmp(sc->sc_country, code, sizeof(sc->sc_country)) == 0)
		return 0;
	memcpy(sc->sc_country, code, sizeof(sc->sc_country));
	sc->sc_country_new = 1;
	if (ISSET(sc->sc_ic.ic_if.if_flags, IFF_RUNNING) ||
	    (ISSET(sc->sc_ic.ic_if.if_flags, IFF_UP) && !sc->ioctl_rwl.rw_held))
		(void)task_add(systq, &sc->init_task);
	return 0;
}

static int
qwx_pie_link_info(void *softc, int8_t *rssi, uint32_t *rate_kbps)
{
	struct ieee80211com *ic = &((struct qwx_softc *)softc)->sc_ic;

	if (ic->ic_state != IEEE80211_S_RUN || ic->ic_bss == NULL)
		return ENXIO;
	*rssi = (int8_t)ic->ic_bss->ni_rssi;
	*rate_kbps = 0;		/* the firmware picks the rate and does not say it */
	return 0;
}

static int
qwx_pie_made_address(void *softc, uint8_t addr[ETHER_ADDR_LEN])
{
	struct qwx_softc *sc = softc;

	if (IEEE80211_ADDR_EQ(sc->sc_ic.ic_myaddr, sc->mac_addr))
		return ENXIO;
	IEEE80211_ADDR_COPY(addr, sc->sc_ic.ic_myaddr);
	return 0;
}

static const struct pie80211_fullmac_ops qwx_pie_fmops = {
	.init = qwx_pie_init,
	.stop = qwx_pie_stop,
	.set_country = qwx_pie_set_country,
	.link_info = qwx_pie_link_info,
	.made_address = qwx_pie_made_address,
};

static void
qwx_pie_attach_gated(void *arg)
{
	struct qwx_pie *p = arg;
	struct qwx_softc *sc = p->sc;
	struct pci_attach_args pa = { p, p, p, pie_pci_read32(p->pci, 0) };

	if (!qwx_pci_ca.ca_match(NULL, NULL, &pa)) {
		printf("qwx0: unexpected PCI ID %08x\n", pa.pa_id);
		return;
	}
	qwx_pci_ca.ca_attach(NULL, &sc->sc_dev, &pa);
	if (p->mount_fn == NULL)
		return;
	p->attached = 1;
	timeout_set(&p->port_to, qwx_pie_port_timeout, sc);
	p->newstate = sc->sc_newstate;
	sc->sc_newstate = qwx_pie_newstate;
	sc->sc_ic.ic_if.if_watchdog = qwx_pie_watchdog;
	p->mount_fn(p->mount_dev);
	if (!sc->attached) {
		rw_enter_write(&sc->ioctl_rwl);
		qwx_stop(&sc->sc_ic.ic_if);
		rw_exit(&sc->ioctl_rwl);
	}
}

static void
qwx_pie_detach_gated(void *arg)
{
	struct qwx_pie *p = arg;
	struct qwx_softc *sc = p->sc;
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	pcireg_t v;
	int i;

	if (p->attached) {
		rw_enter_write(&sc->ioctl_rwl);
		if (ISSET(ifp->if_flags, IFF_RUNNING))
			qwx_stop(ifp);
		rw_exit(&sc->ioctl_rwl);
	}
	p->stopping = 1;
	/* The status half is left alone: writing its ones back clears them. */
	v = qwx_pie_conf_read(p, PCI_COMMAND_STATUS_REG) & 0xffff;
	qwx_pie_conf_write(p, PCI_COMMAND_STATUS_REG, v & ~PCI_COMMAND_MASTER_ENABLE);
	(void)qwx_pie_conf_read(p, PCI_COMMAND_STATUS_REG);
	for (i = 0; i < QWX_PIE_VECTORS; i++)
		p->intr[i].fn = NULL;
	while (qwx_pie_systq.tq_first != NULL)
		(void)qwx_pie_task_del(&qwx_pie_systq, qwx_pie_systq.tq_first);
	while (qwx_pie_nswq.tq_first != NULL)
		(void)qwx_pie_task_del(&qwx_pie_nswq, qwx_pie_nswq.tq_first);
	if (p->attached) {
		timeout_del(&p->port_to);
		timeout_del(&sc->scan.timeout);
		timeout_del(&sc->mon_reap_timer);
		ieee80211_ifdetach(ifp);
		if_detach(ifp);
		(void)qwx_pci_ca.ca_detach(&sc->sc_dev, 0);
	}
	p->attached = 0;
}

struct qwx_pie *
qwx_pie_new(struct pie_pci_device *pci, void *host, uintptr_t regs, uint64_t phys, uint64_t size)
{
	struct qwx_pie *p;

	if (qwx_pie_one != NULL)
		return NULL;
	p = malloc(sizeof(*p), M_DEVBUF, M_WAITOK | M_ZERO);
	if (p == NULL)
		return NULL;
	p->sc = malloc(qwx_pci_ca.ca_devsize, M_DEVBUF, M_WAITOK | M_ZERO);
	if (p->sc == NULL) {
		free(p, M_DEVBUF, sizeof(*p));
		return NULL;
	}
	strlcpy(p->sc->sc_dev.dv_xname, "qwx0", sizeof(p->sc->sc_dev.dv_xname));
	p->pci = pci;
	p->host = host;
	p->regs = regs;
	p->regs_phys = phys;
	p->regs_size = size;
	qwx_pie_one = p;
	return p;
}

struct pie80211_drv *
qwx_pie_start(struct qwx_pie *p, int *error)
{
	const uint8_t *mac = p->sc->sc_ic.ic_myaddr;

	pie80211_gated(qwx_pie_attach_gated, p);
	*error = EIO;
	if (!p->attached || !p->sc->attached)
		return NULL;
	if (ETHER_IS_MULTICAST(mac) || ETHER_IS_EQ(mac, etheranyaddr)) {
		printf("%s: the chip has no valid MAC address\n", p->sc->sc_dev.dv_xname);
		return NULL;
	}
	printf("%s: chip ready\n", p->sc->sc_dev.dv_xname);
	p->drv = pie80211_drv_attach_ic(&p->sc->sc_ic, &qwx_pie_fmops, p->sc, error);
	return p->drv;
}

void
qwx_pie_detach(struct qwx_pie *p)
{
	if (p->drv != NULL)
		pie80211_drv_detach(p->drv);
	p->drv = NULL;
	pie80211_gated(qwx_pie_detach_gated, p);
}

void
qwx_pie_delete(struct qwx_pie *p)
{
	qwx_pie_dma_free_all(p);
	free(p->sc, M_DEVBUF, qwx_pci_ca.ca_devsize);
	free(p, M_DEVBUF, sizeof(*p));
	qwx_pie_one = NULL;
}
