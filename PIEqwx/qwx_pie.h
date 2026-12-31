/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * What OpenBSD's qwx and its PCI glue need beyond PIE80211Family's compat
 * headers, on PIE. The headers in PIEqwx/compat stand in for OpenBSD's
 * sys/device.h, sys/rwlock.h, sys/refcnt.h, machine/bus.h, dev/pci's
 * headers and others; each includes this one.
 *
 * Threads: all of qwx runs in the family's gate, which stands in for
 * splnet(). A sleep lets the gate go and takes it again, as tsleep() lets
 * the interrupt level go. qwx's tasks run on two threads of their own, so
 * a task may sleep without holding up the family's tasks and timeouts, and
 * the "qwxns" queue runs beside systq as it does on OpenBSD. Interrupts
 * run on another thread, which enters the gate for each handler. A sleep
 * there ends at once, as if its time were up.
 *
 * DMA: every buffer the chip sees is below 4 GiB, contiguous and mapped
 * without caching. An mbuf is never given to the chip: each packet map has
 * a buffer of its own that data is copied to and from. bus_dmamap_sync()
 * and bus_dmamap_unload() copy, and order the CPU's accesses.
 */
#ifndef _QWX_PIE_H
#define _QWX_PIE_H

#include <pie80211/compat.h>
#include <pie80211/ioctl.h>

struct qwx_pie;
struct qwx_softc;

#define M_WAITOK		0
#define M_TEMP			M_DEVBUF
#define PCATCH			0x100
#define INFSLP			UINT64_MAX
#define SEC_TO_NSEC(s)		((uint64_t)(s) * 1000000000ULL)
#define MSEC_TO_NSEC(ms)	((uint64_t)(ms) * 1000000ULL)

#define IFF_BROADCAST		0x0100
#define IFF_MULTICAST		0x0200

#ifndef le16toh
#define le16toh(x)		letoh16(x)
#define le32toh(x)		letoh32(x)
#define le64toh(x)		letoh64(x)
#endif
#ifndef be16toh
#define be16toh(x)		betoh16(x)
#define be32toh(x)		betoh32(x)
#endif

#define ml_init(ml)		(*(ml) = (struct mbuf_list)MBUF_LIST_INITIALIZER())
#define ml_empty(ml)		((ml)->mh_count == 0)

#if defined(PIE80211_HOST) && !defined(PAGE_SIZE)
#define PAGE_SIZE		16384	/* qwx aligns DMA memory to it */
#endif

/* The number of the highest bit set, from 1, or 0. */
#undef fls
#define fls(x)			qwx_pie_fls(x)
static inline int
qwx_pie_fls(int x)
{
	return x == 0 ? 0 : 32 - __builtin_clz((unsigned int)x);
}

/* Memory. Without M_NOWAIT, malloc() waits until there is some, as OpenBSD's does. */
#undef malloc
#define malloc(size, type, flags)	qwx_pie_malloc(size, type, flags)
void *qwx_pie_malloc(size_t size, int type, int flags);
#define mallocarray(n, size, type, flags)	qwx_pie_mallocarray(n, size, type, flags)
void *qwx_pie_mallocarray(size_t n, size_t size, int type, int flags);

/* Time. */
#undef DELAY
#undef delay
#define DELAY(us)		qwx_pie_delay(us)
#define delay(us)		qwx_pie_delay(us)
void qwx_pie_delay(unsigned int us);
#define timeout_set_proc(to, fn, arg)	timeout_set(to, fn, arg)
/* OpenBSD's tick is 10 ms. */
#define timeout_add(to, ticks)	pie80211_timeout_add_nsec(to, (uint64_t)(ticks) * 10000000ULL)

#define getnsecuptime()		pie80211_nsecuptime()
#define arc4random_uniform(n)	qwx_pie_random_below(n)
uint32_t qwx_pie_random_below(uint32_t n);

/* Sleeping, in the gate. */
#undef tsleep_nsec
#undef wakeup
#define tsleep_nsec(chan, prio, wmesg, nsec)	qwx_pie_sleep(chan, wmesg, nsec)
#define wakeup			qwx_pie_wakeup	/* qwx also names a member so */
int qwx_pie_sleep(const volatile void *chan, const char *wmesg, uint64_t nsec);
void qwx_pie_wakeup(const volatile void *chan);

struct refcnt {
	unsigned int r_refs;
};
void refcnt_init(struct refcnt *r);
void refcnt_take(struct refcnt *r);
int refcnt_rele(struct refcnt *r);
void refcnt_rele_wake(struct refcnt *r);
void refcnt_finalize(struct refcnt *r, const char *wmesg);

#define RW_WRITE		0x0001
#define RW_INTR			0x0010
#define RW_NOSLEEP		0x0040
struct rwlock {
	int rw_held;
	int rw_waiters;
	const char *rw_name;
};
#undef rw_init
#undef rw_enter
#undef rw_exit
#define rw_init(rw, name)	qwx_pie_rw_init(rw, name)
#define rw_enter(rw, flags)	qwx_pie_rw_enter(rw, flags)
#define rw_enter_write(rw)	((void)qwx_pie_rw_enter(rw, RW_WRITE))
#define rw_exit(rw)		qwx_pie_rw_exit(rw)
#define rw_assert_wrlock(rw)	KASSERT((rw)->rw_held)
void qwx_pie_rw_init(struct rwlock *rw, const char *name);
int qwx_pie_rw_enter(struct rwlock *rw, int flags);
void qwx_pie_rw_exit(struct rwlock *rw);

/* Tasks. systq and the queue taskq_create() gives are qwx's own. */
#undef systq
#undef task_add
#undef task_del
struct taskq {
	struct task *tq_first;
	struct task **tq_last;
	int tq_id;
};
extern struct taskq qwx_pie_systq;
extern struct taskq qwx_pie_nswq;
#define systq			(&qwx_pie_systq)
#define taskq_create(name, nthreads, ipl, flags)	(&qwx_pie_nswq)
#define task_add(tq, t)		qwx_pie_task_add(tq, t)
#define task_del(tq, t)		qwx_pie_task_del(tq, t)
int qwx_pie_task_add(struct taskq *tq, struct task *t);
int qwx_pie_task_del(struct taskq *tq, struct task *t);

/* Packet buffers. */
#define MCLGETL(m, how, size)	pie80211_m_clget(m, how, size)
#define m_makespace(m, skip, hlen, off)	qwx_pie_m_makespace(m, skip, hlen, off)
#define m_copyback(m, off, len, p, how)	qwx_pie_m_copyback(m, off, len, p)
#define m_defrag(m, how)	((void)(m), 0)	/* packet maps take any chain */
struct mbuf *qwx_pie_m_makespace(struct mbuf *m0, int skip, int hlen, int *off);
int qwx_pie_m_copyback(struct mbuf *m, int off, int len, const void *p);

#define ifq_dequeue(q)		pie80211_ifq_dequeue(q)
#define ifq_is_oactive(q)	((q)->q_oactive != 0)
#define ifq_set_oactive(q)	((q)->q_oactive = 1)
#define ifq_clr_oactive(q)	((q)->q_oactive = 0)
extern const uint8_t qwx_pie_etheranyaddr[ETHER_ADDR_LEN];
#define etheranyaddr		qwx_pie_etheranyaddr
#define if_setlladdr(ifp, addr)	\
	(memcpy(((struct arpcom *)(ifp))->ac_enaddr, (addr), ETHER_ADDR_LEN), 0)

/* Devices. */
struct device {
	char dv_xname[16];
	struct device *dv_parent;
};
struct cfdriver {
	void *cd_devs;
	const char *cd_name;
	int cd_class;
};
#define DV_IFNET		1
struct cfattach {
	size_t ca_devsize;
	int (*ca_match)(struct device *, void *, void *);
	void (*ca_attach)(struct device *, struct device *, void *);
	int (*ca_detach)(struct device *, int);
	int (*ca_activate)(struct device *, int);
};
#define DVACT_QUIESCE		2
#define DVACT_RESUME		4
#define DVACT_WAKEUP		5
#define config_mountroot(dev, fn)	qwx_pie_mountroot(dev, fn)
void qwx_pie_mountroot(struct device *dev, void (*fn)(struct device *));

#define loadfirmware(name, bufp, lenp)	qwx_pie_loadfirmware(name, bufp, lenp)
int qwx_pie_loadfirmware(const char *name, unsigned char **bufp, size_t *lenp);

/* DMA. */
typedef uint64_t bus_addr_t;
typedef uint64_t bus_size_t;
typedef struct qwx_pie *bus_dma_tag_t;

typedef struct {
	bus_addr_t ds_addr;
	bus_size_t ds_len;
	struct qwx_pie_dmamem *ds_mem;
} bus_dma_segment_t;

struct qwx_pie_dmamap {
	bus_size_t dm_mapsize;
	int dm_nsegs;
	bus_dma_segment_t dm_segs[1];

	struct qwx_pie_dmamap *pm_next;
	struct qwx_pie_dmamap **pm_link;
	bus_size_t pm_size;		/* the largest load */
	struct qwx_pie_bounce *pm_bounce;	/* the map's own buffer, from its first load on */
	struct mbuf *pm_mbuf;		/* the chain loaded, or NULL */
	void *pm_data;			/* where a read load's data goes */
	int pm_read;			/* the chip writes to it */
	int pm_copied;			/* and the CPU has its data */
};
typedef struct qwx_pie_dmamap *bus_dmamap_t;

#define BUS_DMA_WAITOK		0x0000
#define BUS_DMA_NOWAIT		0x0001
#define BUS_DMA_ALLOCNOW	0x0002
#define BUS_DMA_COHERENT	0x0004
#define BUS_DMA_ZERO		0x0008
#define BUS_DMA_READ		0x0010
#define BUS_DMA_WRITE		0x0020
#define BUS_DMASYNC_PREREAD	0x01
#define BUS_DMASYNC_POSTREAD	0x02
#define BUS_DMASYNC_PREWRITE	0x04
#define BUS_DMASYNC_POSTWRITE	0x08

int bus_dmamap_create(bus_dma_tag_t t, bus_size_t size, int nsegs, bus_size_t maxseg,
    bus_size_t boundary, int flags, bus_dmamap_t *mapp);
void bus_dmamap_destroy(bus_dma_tag_t t, bus_dmamap_t map);
int bus_dmamap_load_mbuf(bus_dma_tag_t t, bus_dmamap_t map, struct mbuf *m, int flags);
int bus_dmamap_load_raw(bus_dma_tag_t t, bus_dmamap_t map, bus_dma_segment_t *segs, int nsegs,
    bus_size_t size, int flags);
void bus_dmamap_unload(bus_dma_tag_t t, bus_dmamap_t map);
void bus_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t map, bus_addr_t off, bus_size_t len, int ops);
int bus_dmamem_alloc_range(bus_dma_tag_t t, bus_size_t size, bus_size_t align,
    bus_size_t boundary, bus_dma_segment_t *segs, int nsegs, int *rsegs, int flags,
    bus_addr_t low, bus_addr_t high);
#define bus_dmamem_alloc(t, size, align, boundary, segs, nsegs, rsegs, flags) \
	bus_dmamem_alloc_range(t, size, align, boundary, segs, nsegs, rsegs, flags, 0, 0xffffffff)
void bus_dmamem_free(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs);
int bus_dmamem_map(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs, size_t size,
    caddr_t *kvap, int flags);
#define bus_dmamem_unmap(t, kva, size)	((void)(t), (void)(kva), (void)(size))

/* The chip's registers. */
typedef struct qwx_pie *bus_space_tag_t;
typedef uintptr_t bus_space_handle_t;
#define bus_space_read_4(t, h, o)	qwx_pie_read32(h, o)
#define bus_space_write_4(t, h, o, v)	qwx_pie_write32(h, o, v)

/*
 * OpenBSD's arm64 orders normal memory against device memory in these: a
 * write is seen after all earlier writes to a ring, and what follows a read
 * is read after it.
 */
static inline void
qwx_pie_wmb(void)
{
#ifdef __aarch64__
	__asm__ __volatile__("dsb st" : : : "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void
qwx_pie_rmb(void)
{
#ifdef __aarch64__
	__asm__ __volatile__("dsb ld" : : : "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void
qwx_pie_mb(void)
{
#ifdef __aarch64__
	__asm__ __volatile__("dsb sy" : : : "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline uint32_t
qwx_pie_read32(bus_space_handle_t h, bus_size_t o)
{
	uint32_t v = *(volatile uint32_t *)(h + o);

	qwx_pie_rmb();
	return v;
}

static inline void
qwx_pie_write32(bus_space_handle_t h, bus_size_t o, uint32_t v)
{
	qwx_pie_wmb();
	*(volatile uint32_t *)(h + o) = v;
}

/* The most qwx transmits with, in dBm, whatever the country allows. */
int qwx_pie_txpower_dbm(void);
/* Report to the family, once the interface is attached to it. */
void qwx_pie_problem(struct ifnet *ifp, uint32_t problem);
void qwx_pie_recovery(struct ifnet *ifp, uint32_t reason, int rejoin);
/*
 * The interface's address: the chip's, or, if that is no board's own, the
 * stored one, or a random one.
 */
#define QWX_PIE_MACFILE			"/private/var/db/wifi/address"
#define QWX_PIE_MACLEN			18
void qwx_pie_choose_mac(uint8_t mac[6], const uint8_t chip[6]);

/* PCI: one function, whose tag is the qwx_pie. */
typedef struct qwx_pie *pci_chipset_tag_t;
typedef struct qwx_pie *pcitag_t;
typedef uint32_t pcireg_t;
typedef int pci_intr_handle_t;
struct pci_attach_args {
	bus_dma_tag_t pa_dmat;
	pci_chipset_tag_t pa_pc;
	pcitag_t pa_tag;
	pcireg_t pa_id;
};
struct pci_matchid {
	uint16_t pm_vid;
	uint16_t pm_pid;
};
#define PCI_VENDOR(id)			((id) & 0xffff)
#define PCI_PRODUCT(id)			(((id) >> 16) & 0xffff)
#define PCI_COMMAND_STATUS_REG		0x04
#define PCI_COMMAND_MASTER_ENABLE	0x00000004
#define PCI_MAPREG_START		0x10
#define PCI_SUBSYS_ID_REG		0x2c
#define PCI_CAP_PWRMGMT			0x01
#define PCI_CAP_MSI			0x05
#define PCI_CAP_PCIEXPRESS		0x10
#define PCI_PCIE_LCSR			0x10
#define PCI_PCIE_LCSR_ASPM_L0S		0x00000001
#define PCI_PCIE_LCSR_ASPM_L1		0x00000002
#define PCI_MSI_MC			0x00
#define PCI_MSI_MC_C64			0x00800000
#define PCI_MSI_MC_MSIE			0x00010000
#define PCI_MSI_MC_MME_MASK		0x00700000
#define PCI_MSI_MC_MME_SHIFT		20
#define PCI_MSI_MC_MMC_MASK		0x000e0000
#define PCI_MSI_MC_MMC_SHIFT		17
#define PCI_MSI_MA			0x04
#define PCI_MSI_MAU32			0x08
#define PCI_MSI_MD32			0x08
#define PCI_MSI_MD64			0x0c
#define PCI_PMCSR			0x04
#define PCI_PMCSR_STATE_MASK		0x03
#define PCI_PMCSR_STATE_D0		0x00
#define PCI_PMCSR_STATE_D3		0x03
#define PCI_VENDOR_QUALCOMM		0x17cb
#define PCI_PRODUCT_QUALCOMM_QCA6390	0x1101
#define PCI_PRODUCT_QUALCOMM_QCNFA765	0x1103
#define PCI_PRODUCT_QUALCOMM_QCN9074	0x1104

#define pci_matchbyid(pa, ids, n)	qwx_pie_matchbyid(pa, ids, n)
#define pci_conf_read(pc, tag, reg)	qwx_pie_conf_read(tag, reg)
#define pci_conf_write(pc, tag, reg, v)	qwx_pie_conf_write(tag, reg, v)
#define pci_get_capability(pc, tag, id, off, val)	qwx_pie_get_capability(tag, id, off, val)
#define pci_mapreg_type(pc, tag, reg)	0
#define pci_mapreg_map(pa, reg, type, flags, st, sh, base, size, max) \
	qwx_pie_mapreg_map(pa, reg, st, sh, base, size)
#define pci_set_powerstate(pc, tag, state)	qwx_pie_set_powerstate(tag, state)
#define pci_intr_enable_msivec(pa, n)	qwx_pie_enable_msivec((pa)->pa_tag, n)
#define pci_intr_map_msivec(pa, vec, ihp)	(*(ihp) = (vec), 0)
#define pci_intr_map_msi(pa, ihp)	((void)(pa), (void)(ihp), ENOTSUP)
#define pci_intr_map(pa, ihp)		pci_intr_map_msi(pa, ihp)
#define pci_intr_string(pc, ih)		"msi"
#define pci_intr_establish(pc, ih, ipl, fn, arg, name)	qwx_pie_intr_establish(pc, ih, fn, arg)
#define pci_intr_disestablish(pc, cookie)	qwx_pie_intr_disestablish(pc, cookie)
int qwx_pie_matchbyid(struct pci_attach_args *pa, const struct pci_matchid *ids, int n);
pcireg_t qwx_pie_conf_read(pcitag_t tag, int reg);
void qwx_pie_conf_write(pcitag_t tag, int reg, pcireg_t v);
int qwx_pie_get_capability(pcitag_t tag, int id, int *off, pcireg_t *val);
int qwx_pie_mapreg_map(struct pci_attach_args *pa, int reg, bus_space_tag_t *st,
    bus_space_handle_t *sh, bus_addr_t *base, bus_size_t *size);
void qwx_pie_set_powerstate(pcitag_t tag, int state);
int qwx_pie_enable_msivec(pcitag_t tag, int n);
void *qwx_pie_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int (*fn)(void *),
    void *arg);
void qwx_pie_intr_disestablish(pci_chipset_tag_t pc, void *cookie);

#endif
