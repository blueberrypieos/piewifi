/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * QWXPCI: the QCA6390 of the Mangmi Air X Pro on PCI Express, OpenBSD's qwx
 * on PIE80211Family. The boot-arg pie_wifi=0 leaves it out.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <pexpert/pexpert.h>
#include <pie/pci.h>
#include <sys/errno.h>
#include <pie80211/PIE80211Controller.h>
#include "qwx_pie_kext.h"
#include "qwx_pie_os.h"

#define QWX_PIE_PAGE	16384

class QWXPCI : public PIE80211Controller {
	OSDeclareDefaultStructors(QWXPCI);

	struct qwx_pie *fPie;
	IOMemoryMap *fRegs;
	struct pie_pci_device *fMessages;

	/* One loop for the chip's messages, and one for each queue of tasks. */
	IOWorkLoop *fIntrLoop;
	IOInterruptEventSource *fIntr[QWX_PIE_VECTORS];
	IOWorkLoop *fTaskLoop[QWX_PIE_QUEUES];
	IOInterruptEventSource *fTask[QWX_PIE_QUEUES];

	static void message(OSObject *owner, IOInterruptEventSource *source, int count);
	static void tasks(OSObject *owner, IOInterruptEventSource *source, int count);
	static IOInterruptEventSource *addSource(IOWorkLoop *loop, IOInterruptEventSource *source);
	static void dropSource(IOWorkLoop *loop, IOInterruptEventSource **source);
	bool startThreads(IOService *provider);
	void stopThreads(void);
	void cleanup(void);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void kick(int queue);
};

OSDefineMetaClassAndStructors(QWXPCI, PIE80211Controller);

void
QWXPCI::message(OSObject *owner, IOInterruptEventSource *source, int count)
{
	QWXPCI *self = static_cast<QWXPCI *>(owner);

	for (unsigned int i = 0; i < QWX_PIE_VECTORS; i++) {
		if (self->fIntr[i] == source)
			qwx_pie_intr(self->fPie, i);
	}
}

void
QWXPCI::tasks(OSObject *owner, IOInterruptEventSource *source, int count)
{
	QWXPCI *self = static_cast<QWXPCI *>(owner);

	for (int i = 0; i < QWX_PIE_QUEUES; i++) {
		if (self->fTask[i] == source)
			qwx_pie_run_tasks(self->fPie, i);
	}
}

void
QWXPCI::kick(int queue)
{
	if (fTask[queue] != NULL)
		fTask[queue]->interruptOccurred(NULL, NULL, 0);
}

IOInterruptEventSource *
QWXPCI::addSource(IOWorkLoop *loop, IOInterruptEventSource *source)
{
	if (source != NULL && loop->addEventSource(source) != kIOReturnSuccess)
		OSSafeReleaseNULL(source);
	return source;
}

void
QWXPCI::dropSource(IOWorkLoop *loop, IOInterruptEventSource **source)
{
	if (*source == NULL)
		return;
	(*source)->disable();
	(void)loop->removeEventSource(*source);
	OSSafeReleaseNULL(*source);
}

bool
QWXPCI::startThreads(IOService *provider)
{
	fIntrLoop = IOWorkLoop::workLoop();
	if (fIntrLoop == NULL)
		return false;
	for (int i = 0; i < QWX_PIE_QUEUES; i++) {
		fTaskLoop[i] = IOWorkLoop::workLoop();
		if (fTaskLoop[i] == NULL)
			return false;
		fTask[i] = addSource(fTaskLoop[i],
		    IOInterruptEventSource::interruptEventSource(this, tasks));
		if (fTask[i] == NULL)
			return false;
	}
	/* The nub's interrupt 0 is the pin; vector n is its interrupt n + 1. */
	for (int i = 0; i < QWX_PIE_VECTORS; i++) {
		fIntr[i] = addSource(fIntrLoop,
		    IOInterruptEventSource::interruptEventSource(this, message, provider, i + 1));
		if (fIntr[i] == NULL)
			return false;
		fIntr[i]->enable();
	}
	return true;
}

void
QWXPCI::stopThreads(void)
{
	for (int i = 0; i < QWX_PIE_VECTORS; i++)
		dropSource(fIntrLoop, &fIntr[i]);
	OSSafeReleaseNULL(fIntrLoop);
	for (int i = 0; i < QWX_PIE_QUEUES; i++) {
		dropSource(fTaskLoop[i], &fTask[i]);
		OSSafeReleaseNULL(fTaskLoop[i]);
	}
}

void
QWXPCI::cleanup(void)
{
	if (fPie != NULL)
		qwx_pie_detach(fPie);
	stopThreads();
	if (fMessages != NULL) {
		pie_pci_disable_messages(fMessages);
		fMessages = NULL;
	}
	if (fPie != NULL)
		qwx_pie_delete(fPie);
	fPie = NULL;
	OSSafeReleaseNULL(fRegs);
}

bool
QWXPCI::start(IOService *provider)
{
	struct pie_pci_device *pci = reinterpret_cast<struct pie_pci_device *>(provider);
	struct pie80211_drv *drv = NULL;
	int bar, error = ENOMEM;
	uint32_t on = 1;

	fPie = NULL;
	fRegs = NULL;
	fMessages = NULL;
	fIntrLoop = NULL;
	memset(fIntr, 0, sizeof(fIntr));
	memset(fTaskLoop, 0, sizeof(fTaskLoop));
	memset(fTask, 0, sizeof(fTask));
	if (PE_parse_boot_argn("pie_wifi", &on, sizeof(on)) && on == 0) {
		IOLog("QWXPCI: off by pie_wifi=0\n");
		return false;
	}
	if (!PIE80211Controller::start(provider))
		return false;
	bar = pie_pci_memory_index(pci, 0);
	if (bar >= 0)
		fRegs = provider->mapDeviceMemoryWithIndex((unsigned int)bar);
	if (fRegs == NULL) {
		IOLog("QWXPCI: cannot map BAR 0\n");
	} else if ((error = pie_pci_enable_messages(pci, QWX_PIE_VECTORS)) != 0) {
		IOLog("QWXPCI: cannot enable 32 messages: %d\n", error);
	} else {
		fMessages = pci;
		fPie = qwx_pie_new(pci, this, (uintptr_t)fRegs->getVirtualAddress(),
		    fRegs->getPhysicalAddress(), fRegs->getLength());
		if (fPie == NULL || !startThreads(provider)) {
			IOLog("QWXPCI: cannot start message and task threads\n");
		} else {
			IOLog("QWXPCI: 32 messages enabled\n");
			drv = qwx_pie_start(fPie, &error);
			if (drv == NULL)
				IOLog("QWXPCI: attach failed: %d\n", error);
		}
	}
	if (drv == NULL) {
		cleanup();
		PIE80211Controller::stop(provider);
		return false;
	}
	if (!attachDriver(drv)) {
		IOLog("QWXPCI: the network interface did not attach\n");
		cleanup();
		PIE80211Controller::stop(provider);
		return false;
	}
	return true;
}

void
QWXPCI::stop(IOService *provider)
{
	detachDriver();
	cleanup();
	PIE80211Controller::stop(provider);
}

/* qwx_pie_os.h */

extern "C" int
qwx_pie_os_dma_alloc(size_t size, size_t align, struct qwx_pie_os_dma *d)
{
	const IOOptionBits options = kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMapWriteCombineCache;
	IOBufferMemoryDescriptor *mem;
	IOMemoryMap *map;
	IOByteCount len = 0;
	uint64_t phys;

	if (align < QWX_PIE_PAGE)
		align = QWX_PIE_PAGE;
	size = (size + QWX_PIE_PAGE - 1) & ~(size_t)(QWX_PIE_PAGE - 1);
	mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, size,
	    0xffffffffULL & ~(uint64_t)(align - 1));
	if (mem == NULL)
		return ENOMEM;
	map = NULL;
	if (mem->performOperation(kIOMemoryIncoherentIOFlush, 0, size) == kIOReturnSuccess)
		map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
	phys = mem->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
	if (map == NULL || map->getLength() < size || len < size || (phys & (align - 1)) != 0 ||
	    phys + size > (1ULL << 32)) {
		OSSafeReleaseNULL(map);
		mem->release();
		return ENOMEM;
	}
	/* The mapping keeps the memory. */
	mem->release();
	d->kva = (void *)(uintptr_t)map->getVirtualAddress();
	d->phys = phys;
	d->cookie = map;
	return 0;
}

extern "C" void
qwx_pie_os_dma_free(struct qwx_pie_os_dma *d)
{
	static_cast<IOMemoryMap *>(d->cookie)->release();
	*d = {};
}

extern "C" int
qwx_pie_os_sleep(void *host, const volatile void *chan, uint64_t nsec)
{
	IOCommandGate *gate = static_cast<QWXPCI *>(host)->getCommandGate();
	void *event = const_cast<void *>(chan);
	AbsoluteTime deadline;

	if (nsec == UINT64_MAX)
		return gate->commandSleep(event, THREAD_UNINT) != THREAD_AWAKENED;
	nanoseconds_to_absolutetime(nsec, &deadline);
	clock_absolutetime_interval_to_deadline(deadline, &deadline);
	return gate->commandSleep(event, deadline, THREAD_UNINT) != THREAD_AWAKENED;
}

extern "C" void
qwx_pie_os_wakeup(void *host, const volatile void *chan)
{
	static_cast<QWXPCI *>(host)->getCommandGate()->commandWakeup(const_cast<void *>(chan), false);
}

extern "C" void
qwx_pie_os_delay(unsigned int us)
{
	if (us >= 1000)
		IOSleep((us + 999) / 1000);
	else
		IODelay(us);
}

extern "C" void
qwx_pie_os_kick(void *host, int queue)
{
	static_cast<QWXPCI *>(host)->kick(queue);
}
