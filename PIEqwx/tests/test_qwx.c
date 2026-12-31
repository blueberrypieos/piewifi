/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * PIEqwx on the build machine: the packet buffer calls, the DMA maps and
 * their copies, the memory that is kept for the next use, the locks, the
 * tasks, the chip's messages, the firmware allowlist, and an attach that
 * fails at each step in turn and gives back all it took. The chip is a
 * block of memory that never answers, so no attach succeeds here.
 *
 * With QWX_FIRMWARE set to a directory that holds the three firmware files,
 * the attach also gets past the check of their hashes.
 */
#include "qwx_pie.h"
#include <pie/pci.h>
#include <pie80211/driver.h>
#include "../qwx_pie_kext.h"
#include "../qwx_pie_os.h"
#include "../../PIE80211Family/tests/host.h"

#define REGS_SIZE	(4 * 1024 * 1024)
#define HOST		((void *)(uintptr_t)0x4001)
#define PCI		((struct pie_pci_device *)(uintptr_t)0x4002)
#define PHYS_STEP	0x1000000
#define CAP_PM		0x40
#define CAP_MSI		0x50
#define CAP_PCIE	0x70
#define SOC_VERSION	0x0224

static uint32_t config[1024];
static uint32_t *regs;
static long dma_live, dma_made, dma_fail = -1;
static uint64_t next_phys = 0x80000000;
static int kicks[QWX_PIE_QUEUES];
static int wakes;
static const volatile void *woken;
static void (*on_sleep)(const volatile void *chan);
static const char *fw_dir;
static int reads;
static long polls;

/* The platform. */

int
qwx_pie_os_dma_alloc(size_t size, size_t align, struct qwx_pie_os_dma *d)
{
	size_t room = (size + align - 1) & ~(align - 1);

	if (dma_fail == 0) {
		dma_fail = -1;
		return ENOMEM;
	}
	if (dma_fail > 0)
		dma_fail--;
	CHECK((align & (align - 1)) == 0);
	d->cookie = d->kva = aligned_alloc(align < 16 ? 16 : align, room < 16 ? 16 : room);
	memset(d->kva, 0xa5, size);
	next_phys = (next_phys + align - 1) & ~((uint64_t)align - 1);
	d->phys = next_phys;
	next_phys += (size + PHYS_STEP - 1) & ~((uint64_t)PHYS_STEP - 1);
	if (next_phys > 0xf0000000)
		next_phys = 0x80000000;
	dma_live++;
	dma_made++;
	return 0;
}

void
qwx_pie_os_dma_free(struct qwx_pie_os_dma *d)
{
	(free)(d->cookie);
	dma_live--;
}

int
qwx_pie_os_sleep(void *host, const volatile void *chan, uint64_t nsec)
{
	CHECK(host == HOST);
	polls++;
	woken = NULL;
	if (on_sleep != NULL)
		on_sleep(chan);
	if (woken == chan)
		return 0;
	if (nsec == UINT64_MAX) {
		fprintf(stderr, "a sleep that nothing ends\n");
		abort();
	}
	host_advance(nsec);
	return 1;
}

void
qwx_pie_os_wakeup(void *host, const volatile void *chan)
{
	CHECK(host == HOST);
	woken = chan;
	wakes++;
}

void
qwx_pie_os_delay(unsigned int us)
{
	host_advance((uint64_t)us * 1000);
}

void
qwx_pie_os_kick(void *host, int queue)
{
	kicks[queue]++;
}

static const char *mac_text;

int
qwx_pie_os_readfile(const char *path, size_t size, unsigned char **bufp)
{
	unsigned char *buf;
	char name[512];
	FILE *f = NULL;

	if (strcmp(path, QWX_PIE_MACFILE) == 0) {
		if (mac_text == NULL)
			return ENOENT;
		if (strlen(mac_text) != size)
			return EFBIG;
		buf = malloc(size, M_DEVBUF, M_ZERO);
		if (buf == NULL)
			return ENOMEM;
		memcpy(buf, mac_text, size);
		*bufp = buf;
		return 0;
	}
	reads++;
	CHECK(strncmp(path, "/usr/share/firmware/ath11k/QCA6390/hw2.0/", 41) == 0);
	if (fw_dir != NULL) {
		snprintf(name, sizeof(name), "%s/%s", fw_dir, path + 41);
		f = fopen(name, "rb");
		CHECK(f != NULL);
	}
	buf = malloc(size, M_DEVBUF, M_ZERO);
	if (buf == NULL) {
		if (f != NULL)
			fclose(f);
		return ENOMEM;
	}
	if (f != NULL) {
		CHECK(fread(buf, 1, size, f) == size);
		fclose(f);
	}
	*bufp = buf;
	return 0;
}

/* The chip's configuration space. */

uint32_t
pie_pci_read32(struct pie_pci_device *d, uint16_t offset)
{
	CHECK(d == PCI && (offset & 3) == 0);
	return config[offset / 4];
}

void
pie_pci_write32(struct pie_pci_device *d, uint16_t offset, uint32_t value)
{
	CHECK(d == PCI && (offset & 3) == 0);
	config[offset / 4] = value;
}

uint8_t
pie_pci_find_capability(struct pie_pci_device *d, uint8_t id)
{
	return id == PCI_CAP_PWRMGMT ? CAP_PM : id == PCI_CAP_MSI ? CAP_MSI :
	    id == PCI_CAP_PCIEXPRESS ? CAP_PCIE : 0;
}

int
pie_pci_memory_index(struct pie_pci_device *d, unsigned int bar)
{
	return 0;
}

int
pie_pci_msi(struct pie_pci_device *d, uint64_t *address, unsigned int *vectors)
{
	*address = 0x17a00040;
	*vectors = 32;
	return 0;
}

static struct qwx_pie *
new_chip(void)
{
	memset(config, 0, sizeof(config));
	memset(regs, 0, REGS_SIZE);
	config[0] = 0x110117cb;
	config[1] = 0xf9000006;
	config[CAP_PM / 4 + 1] = PCI_PMCSR_STATE_D3;
	config[CAP_MSI / 4] = PCI_MSI_MC_C64 | 5 << PCI_MSI_MC_MMC_SHIFT | PCI_CAP_MSI;
	regs[SOC_VERSION / 4] = 0x200;
	return qwx_pie_new(PCI, HOST, (uintptr_t)regs, 0x60400000, REGS_SIZE);
}

/* Packet buffers. */

static struct mbuf *
packet(int first, int second, int lead)
{
	struct mbuf *m = m_gethdr(M_NOWAIT, MT_DATA), *n;
	int i;

	m->m_data += lead;
	m->m_len = (u_int)first;
	for (i = 0; i < first; i++)
		m->m_data[i] = (char)i;
	if (second > 0) {
		n = m_get(M_NOWAIT, MT_DATA);
		n->m_len = (u_int)second;
		for (i = 0; i < second; i++)
			n->m_data[i] = (char)(first + i);
		m->m_next = n;
	}
	m->m_pkthdr.len = first + second;
	return m;
}

static void
check_space(int first, int second, int lead, int skip, int hlen)
{
	struct mbuf *m = packet(first, second, lead), *at;
	char mark[MLEN], out[3 * MLEN];
	int off = -1, i, len = first + second;

	at = m_makespace(m, skip, hlen, &off);
	CHECK(at != NULL);
	if (at != NULL) {
		CHECK(off + hlen <= (int)at->m_len);
		CHECK(skip != 0 || at == m);
		memset(mark, 0x77, sizeof(mark));
		memcpy(at->m_data + off, mark, (size_t)hlen);
		CHECK(m->m_pkthdr.len == len + hlen);
		CHECK(pie80211_m_tobuf(m, out, sizeof(out)) == m->m_pkthdr.len);
		for (i = 0; i < skip; i++)
			CHECK(out[i] == (char)i);
		for (i = 0; i < hlen; i++)
			CHECK(out[skip + i] == 0x77);
		for (i = skip; i < len; i++)
			CHECK(out[hlen + i] == (char)i);
	}
	m_freem(m);
}

static void
test_makespace(void)
{
	static const int skips[] = { 0, 1, 24, 60, 100, 160 };
	static const int hlens[] = { 0, 2, 8, 26, 100, MLEN };
	static const int leads[] = { 0, 30, 64 };
	struct mbuf *m;
	size_t s, h, l;
	int off, n;

	for (s = 0; s < nitems(skips); s++)
		for (h = 0; h < nitems(hlens); h++)
			for (l = 0; l < nitems(leads); l++) {
				check_space(160, 0, leads[l], skips[s], hlens[h]);
				check_space(60, 100, leads[l], skips[s], hlens[h]);
				check_space(100, 60, leads[l], skips[s], hlens[h]);
			}
	check_space(MLEN, MLEN, 0, 10, MLEN);
	check_space(MLEN, MLEN, 0, 0, MLEN);
	/* A failure leaves the packet whole. */
	for (n = 0; n < 2; n++) {
		m = packet(MLEN, 0, 0);
		host_fail_after(n);
		CHECK(m_makespace(m, 200, MLEN, &off) == NULL);
		host_fail_after(-1);
		CHECK(m->m_pkthdr.len == MLEN && m->m_len == MLEN && m->m_next == NULL);
		m_freem(m);
	}
	m = packet(10, 0, 0);
	CHECK(m_makespace(m, 11, 1, &off) == NULL);
	CHECK(m_makespace(m, 0, MLEN + 1, &off) == NULL);
	m_freem(m);
}

static void
test_copyback(void)
{
	struct mbuf *m = packet(20, 20, 0);
	static char big[5000], out[6000];
	size_t i;

	CHECK(m_copyback(m, 15, 10, "abcdefghij", M_NOWAIT) == 0);
	CHECK(m->m_pkthdr.len == 40);
	CHECK(pie80211_m_tobuf(m, out, sizeof(out)) == m->m_pkthdr.len);
	CHECK(memcmp(out + 15, "abcdefghij", 10) == 0 && out[14] == 14 && out[25] == 25);
	for (i = 0; i < sizeof(big); i++)
		big[i] = (char)(i * 7);
	CHECK(m_copyback(m, 50, sizeof(big), big, M_NOWAIT) == 0);
	CHECK(m->m_pkthdr.len == 50 + (int)sizeof(big));
	CHECK(pie80211_m_tobuf(m, out, sizeof(out)) == m->m_pkthdr.len);
	CHECK(memcmp(out + 50, big, sizeof(big)) == 0 && out[40] == 0 && out[49] == 0);
	CHECK(m_copyback(m, -1, 4, big, M_NOWAIT) == EINVAL);
	m_freem(m);
}

/* DMA. The chip's side of a buffer is found by its bus address. */

static void
test_dma(void)
{
	struct qwx_pie *p = new_chip();
	bus_dmamap_t map[200], raw, small;
	bus_dma_segment_t seg, seg2;
	struct mbuf *m, *chain;
	caddr_t kva, kva2;
	char *chip;
	long made;
	int i, j, n;

	/* Two bus addresses never share a buffer, and each is aligned. */
	for (i = 0; i < 200; i++) {
		CHECK(bus_dmamap_create(p, 2048, 1, 2048, 0, 0, &map[i]) == 0);
		m = packet(100, 0, 0);
		CHECK(bus_dmamap_load_mbuf(p, map[i], m, BUS_DMA_WRITE) == 0);
		CHECK((map[i]->dm_segs[0].ds_addr & 2047) == 0);
		CHECK(map[i]->dm_mapsize == 100 && map[i]->dm_segs[0].ds_len == 100);
		for (j = 0; j < i; j++)
			CHECK(map[i]->dm_segs[0].ds_addr != map[j]->dm_segs[0].ds_addr);
		bus_dmamap_unload(p, map[i]);
		CHECK(map[i]->dm_nsegs == 0);
		m_freem(m);
	}
	CHECK(dma_live == 2);
	made = dma_made;

	/* What is sent is the whole chain, and what changed before the sync. */
	chain = packet(100, 60, 10);
	CHECK(bus_dmamap_load_mbuf(p, map[0], chain, BUS_DMA_WRITE) == 0);
	chip = *(char **)map[0]->pm_bounce + 0;
	chip = (char *)((void **)map[0]->pm_bounce)[1];
	for (i = 0; i < 160; i++)
		CHECK(chip[i] == (char)i);
	chain->m_data[5] = 99;
	bus_dmamap_sync(p, map[0], 0, 160, BUS_DMASYNC_PREWRITE);
	CHECK(chip[5] == 99);
	bus_dmamap_unload(p, map[0]);
	m_freem(chain);

	/* What the chip wrote is in the mbuf after a sync, or the unload. */
	m = m_gethdr(M_NOWAIT, MT_DATA);
	MCLGET(m, M_NOWAIT);
	m->m_len = m->m_pkthdr.len = 2048;
	memset(m->m_data, 1, 2048);
	memset(chip, 0xee, 2048);
	CHECK(bus_dmamap_load_mbuf(p, map[0], m, BUS_DMA_READ) == 0);
	for (i = 0; i < 512; i++)
		CHECK(chip[i] == 0);
	memset(chip, 0x42, 2048);
	bus_dmamap_sync(p, map[0], 0, 2048, BUS_DMASYNC_POSTREAD);
	CHECK(m->m_data[0] == 0x42 && m->m_data[2047] == 0x42);
	/* A driver that has synced may write to the mbuf before the unload. */
	m->m_data[3] = 7;
	bus_dmamap_unload(p, map[0]);
	CHECK(m->m_data[3] == 7);
	CHECK(bus_dmamap_load_mbuf(p, map[0], m, BUS_DMA_READ) == 0);
	bus_dmamap_sync(p, map[0], 0, 2048, BUS_DMASYNC_POSTREAD);
	bus_dmamap_sync(p, map[0], 0, 2048, BUS_DMASYNC_PREREAD);
	memset(chip, 0x43, 2048);
	bus_dmamap_unload(p, map[0]);
	CHECK(m->m_data[0] == 0x43 && m->m_data[2047] == 0x43);

	/* What does not fit is refused. */
	CHECK(bus_dmamap_create(p, 256, 1, 256, 0, 0, &small) == 0);
	CHECK(bus_dmamap_load_mbuf(p, small, m, BUS_DMA_WRITE) == EFBIG);
	m_freem(m);
	chain = packet(100, 60, 0);
	CHECK(bus_dmamap_load_mbuf(p, small, chain, BUS_DMA_READ) == EFBIG);
	m_freem(chain);
	CHECK(bus_dmamap_create(p, 0, 1, 0, 0, 0, &raw) != 0);
	CHECK(dma_made == made);

	/* Memory freed is found again, zeroed, and only by its own size. */
	CHECK(bus_dmamem_alloc_range(p, 1 << 20, 4096, 0, &seg, 1, &n, 0, 0, 0xffffffff) == 0);
	CHECK(n == 1 && (seg.ds_addr & 4095) == 0);
	CHECK(bus_dmamem_map(p, &seg, 1, 1 << 20, &kva, 0) == 0);
	CHECK(kva[0] == 0 && kva[(1 << 20) - 1] == 0);
	kva[9] = 9;
	CHECK(bus_dmamap_create(p, 1 << 20, 1, 1 << 20, 0, 0, &raw) == 0);
	CHECK(bus_dmamap_load_raw(p, raw, &seg, 1, 1 << 20, 0) == 0);
	CHECK(raw->dm_segs[0].ds_addr == seg.ds_addr);
	bus_dmamap_sync(p, raw, 0, 1 << 20, BUS_DMASYNC_PREWRITE | BUS_DMASYNC_POSTREAD);
	CHECK(kva[9] == 9);
	bus_dmamap_unload(p, raw);
	bus_dmamap_destroy(p, raw);
	made = dma_made;
	CHECK(bus_dmamem_alloc_range(p, 1 << 20, 4096, 0, &seg2, 1, &n, 0, 0, 0xffffffff) == 0);
	CHECK(seg2.ds_addr != seg.ds_addr && dma_made == made + 1);
	bus_dmamem_free(p, &seg, 1);
	bus_dmamem_free(p, &seg2, 1);
	CHECK(bus_dmamem_alloc_range(p, 1 << 20, 4096, 0, &seg, 1, &n, 0, 0, 0xffffffff) == 0);
	CHECK(bus_dmamem_map(p, &seg, 1, 1 << 20, &kva2, 0) == 0);
	CHECK(dma_made == made + 1 && kva2[9] == 0);
	CHECK(bus_dmamem_alloc_range(p, 1 << 19, 4096, 0, &seg2, 1, &n, 0, 0, 0xffffffff) == 0);
	CHECK(dma_made == made + 2);
	CHECK(bus_dmamem_alloc_range(p, 64, 3, 0, &seg2, 1, &n, 0, 0, 0xffffffff) == EINVAL);
	dma_fail = 0;
	CHECK(bus_dmamem_alloc_range(p, 77, 0, 0, &seg2, 1, &n, 0, 0, 0xffffffff) == ENOMEM);

	/* A map's buffer goes to the next map, and delete frees what is left. */
	made = dma_made;
	for (i = 0; i < 100; i++)
		bus_dmamap_destroy(p, map[i]);
	m = packet(1, 0, 0);
	CHECK(bus_dmamap_load_mbuf(p, small, m, BUS_DMA_WRITE) == 0);
	CHECK(dma_made == made);
	m_freem(m);
	qwx_pie_delete(p);
	CHECK(dma_live == 0);
}

/* Locks and tasks. */

static struct rwlock lock;
static struct refcnt refs;
static int ran, order[8];
static struct task first, second, again;
static struct qwx_pie *chip;

static void
release_lock(const volatile void *chan)
{
	CHECK(chan == &lock);
	rw_exit(&lock);
}

static void
release_ref(const volatile void *chan)
{
	CHECK(chan == &refs);
	refcnt_rele_wake(&refs);
}

static void
task_first(void *arg)
{
	order[ran++] = 1;
}

static void
task_second(void *arg)
{
	order[ran++] = 2;
	if (ran < 5) {
		CHECK(task_add(systq, &second) == 1);
		CHECK(task_del(systq, &again) == 1);
	}
}

static void
test_tasks(void)
{
	uint32_t r;
	int i;

	chip = new_chip();
	CHECK(qwx_pie_new(PCI, HOST, 0, 0, 0) == NULL);

	rw_init(&lock, "lock");
	CHECK(rw_enter(&lock, RW_WRITE) == 0);
	CHECK(rw_enter(&lock, RW_WRITE | RW_NOSLEEP) == EBUSY);
	on_sleep = release_lock;
	CHECK(rw_enter(&lock, RW_WRITE) == 0);
	rw_exit(&lock);

	refcnt_init(&refs);
	refcnt_finalize(&refs, "none");
	refcnt_init(&refs);
	refcnt_take(&refs);
	refcnt_take(&refs);
	on_sleep = release_ref;
	wakes = 0;
	(void)refcnt_rele(&refs);
	refcnt_finalize(&refs, "one");
	CHECK(wakes == 1 && refs.r_refs == 0);
	on_sleep = NULL;
	CHECK(tsleep_nsec(&refs, 0, "time", 1000) == EWOULDBLOCK);

	/* Each queue has its own thread, and a task may queue itself again. */
	task_set(&first, task_first, NULL);
	task_set(&second, task_second, NULL);
	task_set(&again, task_first, NULL);
	memset(kicks, 0, sizeof(kicks));
	CHECK(task_add(systq, &first) == 1);
	CHECK(task_add(systq, &first) == 0);
	CHECK(task_add(systq, &second) == 1);
	CHECK(task_add(systq, &again) == 1);
	CHECK(kicks[0] == 3 && kicks[1] == 0);
	CHECK(task_del(systq, &first) == 1);
	CHECK(task_del(systq, &first) == 0);
	CHECK(task_add(systq, &first) == 1);
	ran = 3;
	qwx_pie_run_tasks(chip, 1);
	CHECK(ran == 3);
	on_sleep = NULL;
	qwx_pie_run_tasks(chip, 0);
	CHECK(ran == 6 && order[3] == 2 && order[4] == 1 && order[5] == 2);
	CHECK(task_add(taskq_create("ns", 1, 0, 0), &first) == 1 && kicks[1] == 1);
	qwx_pie_run_tasks(chip, 1);
	CHECK(ran == 7 && order[6] == 1);

	for (i = 0; i < 1000; i++) {
		r = arc4random_uniform(7);
		CHECK(r < 7);
	}
	CHECK(arc4random_uniform(1) == 0);
	CHECK(fls(0) == 0 && fls(1) == 1 && fls(0x80) == 8 && fls(-1) == 32);
	CHECK(mallocarray(SIZE_MAX / 2, 4, M_DEVBUF, 0) == NULL);

	/* After the detach, nothing is queued and the chip is quiet. */
	CHECK(task_add(systq, &first) == 1);
	qwx_pie_detach(chip);
	CHECK(!first.tk_queued && task_add(systq, &first) == 0);
	CHECK((config[1] & PCI_COMMAND_MASTER_ENABLE) == 0 && (config[1] & 2) != 0);
	CHECK((config[1] >> 16) == 0);
	qwx_pie_delete(chip);
}

/* PCI and the firmware. */

static int vector_ran;

static int
vector(void *arg)
{
	vector_ran += *(int *)arg;
	return 1;
}

static void
test_pci(void)
{
	struct qwx_pie *p = new_chip();
	struct pci_attach_args pa = { p, p, p, config[0] };
	unsigned char *buf;
	void *one, *two;
	size_t len;
	int a = 1, b = 10;

	CHECK(pci_intr_enable_msivec(&pa, 32) == 0);
	CHECK(config[CAP_MSI / 4 + 1] == 0x17a00040 && config[CAP_MSI / 4 + 2] == 0);
	CHECK(config[CAP_MSI / 4 + 3] == 0);
	CHECK((config[CAP_MSI / 4] & PCI_MSI_MC_MME_MASK) >> PCI_MSI_MC_MME_SHIFT == 5);
	CHECK((config[CAP_MSI / 4] & PCI_MSI_MC_MSIE) == 0);
	config[CAP_MSI / 4] = PCI_MSI_MC_C64 | 4 << PCI_MSI_MC_MMC_SHIFT | PCI_CAP_MSI;
	CHECK(pci_intr_enable_msivec(&pa, 32) == ENOTSUP);
	pci_set_powerstate(p, p, PCI_PMCSR_STATE_D0);
	CHECK((config[CAP_PM / 4 + 1] & PCI_PMCSR_STATE_MASK) == PCI_PMCSR_STATE_D0);

	qwx_pie_intr(p, 3);
	one = pci_intr_establish(p, 3, 0, vector, &a, "a");
	two = pci_intr_establish(p, 31, 0, vector, &b, "b");
	CHECK(one != NULL && two != NULL);
	CHECK(pci_intr_establish(p, 3, 0, vector, &a, "a") == NULL);
	CHECK(pci_intr_establish(p, 32, 0, vector, &a, "a") == NULL);
	qwx_pie_intr(p, 3);
	qwx_pie_intr(p, 31);
	qwx_pie_intr(p, 32);
	CHECK(vector_ran == 11);
	pci_intr_disestablish(p, one);
	qwx_pie_intr(p, 3);
	CHECK(vector_ran == 11);

	/* A file of another name is not read, and one of other contents not used. */
	fw_dir = NULL;
	reads = 0;
	CHECK(loadfirmware("qwx-qca6390-hw2.0-regdb", &buf, &len) == ENOENT && reads == 0);
	CHECK(loadfirmware("qwx-qca6390-hw2.0-m3", &buf, &len) == EINVAL && reads == 1);
	CHECK(buf == NULL && len == 0);
	qwx_pie_detach(p);
	qwx_pie_delete(p);
}

/* net80211 panics if it gets no memory here, so it always does. */
void __real_ieee80211_node_lateattach(struct ifnet *);
void
__wrap_ieee80211_node_lateattach(struct ifnet *ifp)
{
	long n = host_fail_pause();

	__real_ieee80211_node_lateattach(ifp);
	host_fail_after(n);
}

/* An attach with the n-th allocation failing, until none does. */

static void
test_attach(void)
{
	long before = host_live(), n, deepest = 0;
	struct pie80211_drv *drv;
	struct qwx_pie *p;
	int error, dma;

	for (dma = 0; dma < 2; dma++) {
		for (n = 0; n < 4000; n += n < 40 ? 1 : 37) {
			p = new_chip();
			if (dma)
				dma_fail = n;
			else
				host_fail_after(n);
			error = 0;
			polls = 0;
			drv = qwx_pie_start(p, &error);
			CHECK(drv == NULL && error == EIO);
			if (polls > deepest)
				deepest = polls;
			qwx_pie_detach(p);
			CHECK((config[1] & PCI_COMMAND_MASTER_ENABLE) == 0);
			CHECK((config[CAP_MSI / 4] & PCI_MSI_MC_MSIE) == 0);
			qwx_pie_delete(p);
			host_fail_after(-1);
			dma_fail = -1;
			if (host_live() != before || dma_live != 0) {
				fprintf(stderr, "%s allocation %ld: %ld and %ld left\n",
				    dma ? "DMA" : "heap", n, host_live() - before, dma_live);
				host_failures++;
				return;
			}
		}
	}
	/* It came as far as waiting for the chip to run its boot loader. */
	CHECK(fw_dir == NULL || deepest > 0);
}

static void
test_mac(void)
{
	static const uint8_t own[6] = { 0x3c, 0x01, 0xef, 1, 2, 3 };
	static const uint8_t local[6] = { 0x02, 0x03, 0x7f, 1, 2, 3 };
	static const uint8_t bad[3][6] = {
		{ 0 }, { 0x00, 0x03, 0x7f, 0x12, 0x34, 0x56 }, { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
	};
	static const uint8_t stored[6] = { 0x16, 0x5c, 0x00, 0xab, 0xcd, 0xef };
	static const char *const junk[] = {
		"16:5c:00:ab:cd:e\n", "16:5c:00:ab:cd:ef ", "16:5c:00:ab:cd:eg\n",
		"16:5c:00:ab:cd-ef\n", "14:5c:00:ab:cd:ef\n", "17:5c:00:ab:cd:ef\n", "",
	};
	uint8_t a[6], b[6];
	long before = host_live();
	unsigned int n;
	int i;

	mac_text = "16:5c:00:ab:cd:ef\n";
	qwx_pie_choose_mac(a, own);
	CHECK(memcmp(a, own, 6) == 0);
	for (i = 0; i < 3; i++) {
		qwx_pie_choose_mac(a, bad[i]);
		CHECK(memcmp(a, stored, 6) == 0);
	}
	for (n = 0; n < sizeof(junk) / sizeof(junk[0]); n++) {
		mac_text = junk[n];
		qwx_pie_choose_mac(a, bad[1]);
		CHECK((a[0] & 3) == 2 && memcmp(a, stored, 6) != 0);
	}
	mac_text = NULL;
	CHECK(host_live() == before);
	qwx_pie_choose_mac(a, own);
	CHECK(memcmp(a, own, 6) == 0);
	qwx_pie_choose_mac(a, local);
	CHECK(memcmp(a, local, 6) == 0);
	for (i = 0; i < 3; i++) {
		qwx_pie_choose_mac(a, bad[i]);
		qwx_pie_choose_mac(b, bad[i]);
		CHECK((a[0] & 3) == 2 && (b[0] & 3) == 2);
		CHECK(memcmp(a, bad[i], 6) != 0 && memcmp(a, b, 6) != 0);
	}
}

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	regs = calloc(1, REGS_SIZE);
	test_makespace();
	test_copyback();
	test_dma();
	test_tasks();
	test_pci();
	test_mac();
	fw_dir = getenv("QWX_FIRMWARE");
	test_attach();
	(free)(regs);
	return host_report("test_qwx");
}
