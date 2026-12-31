/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_WORKER_H
#define PIE_R33_WORKER_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
struct r33_start {
	uint64_t due_ms;
	unsigned attempts;
	bool done;
};

static inline bool
r33_start_ready(struct r33_start *s,uint64_t now)
{
	if (s->done || now < s->due_ms) return false;
	++s->attempts;
	return true;
}

static inline void
r33_start_result(struct r33_start *s,int error,uint64_t now)
{
	s->done = error == 0 || s->attempts >= 4 ||
	    (error != EIO && error != ETIMEDOUT && error != EAGAIN && error != ENOMEM);
	if (!s->done) s->due_ms = now+(1000U << (s->attempts-1));
}
class R33Worker : public OSObject {
	OSDeclareDefaultStructors(R33Worker);
	IOWorkLoop *fLoop;
	IOInterruptEventSource *fEvent;
	IOTimerEventSource *fTimer;
	void (*fRun)(void *);
	void *fContext;
	uint32_t fStopped;
	unsigned fInterval;
	bool fAdded, fTimerAdded;
	static void action(OSObject *,IOInterruptEventSource *,int);
	static void timer(OSObject *,IOTimerEventSource *);
	static IOReturn halt(OSObject *,void *,void *,void *,void *);
public:
	static R33Worker *create(void (*)(void *),void *);
	void kick(void);
	void stop(void);
	void setInterval(unsigned);
	virtual void free(void) override;
};
OSDefineMetaClassAndStructors(R33Worker,OSObject);

R33Worker *
R33Worker::create(void (*fn)(void *),void *ctx)
{
	R33Worker *w = new R33Worker;
	if (w == NULL) return NULL;
	w->fLoop = NULL; w->fEvent = NULL; w->fTimer = NULL; w->fStopped = 0; w->fInterval = 1000;
	w->fAdded = w->fTimerAdded = false;
	if (!w->init()) { w->release(); return NULL; }
	w->fRun = fn; w->fContext = ctx;
	w->fLoop = IOWorkLoop::workLoop();
	if (w->fLoop != NULL) w->fEvent = IOInterruptEventSource::interruptEventSource(w,action);
	if (w->fEvent != NULL && w->fLoop->addEventSource(w->fEvent) == kIOReturnSuccess) w->fAdded = true;
	if (w->fAdded) w->fTimer = IOTimerEventSource::timerEventSource(w,timer);
	if (w->fTimer != NULL && w->fLoop->addEventSource(w->fTimer) == kIOReturnSuccess) w->fTimerAdded = true;
	if (!w->fAdded || !w->fTimerAdded) { w->release(); return NULL; }
	w->fTimer->setTimeoutMS(w->fInterval);
	return w;
}

void
R33Worker::action(OSObject *owner,IOInterruptEventSource *,int)
{
	R33Worker *w = static_cast<R33Worker *>(owner);
	if (!__atomic_load_n(&w->fStopped,__ATOMIC_ACQUIRE)) w->fRun(w->fContext);
}

void
R33Worker::timer(OSObject *owner,IOTimerEventSource *)
{
	R33Worker *w = static_cast<R33Worker *>(owner);
	if (__atomic_load_n(&w->fStopped,__ATOMIC_ACQUIRE)) return;
	w->fRun(w->fContext);
	w->fTimer->setTimeoutMS(w->fInterval);
}

void
R33Worker::setInterval(unsigned ms)
{
	if (ms < fInterval) fTimer->setTimeoutMS(ms);
	fInterval = ms;
}

void
R33Worker::kick(void)
{
	if (!__atomic_load_n(&fStopped,__ATOMIC_ACQUIRE)) fEvent->interruptOccurred(NULL,NULL,0);
}

IOReturn
R33Worker::halt(OSObject *owner,void *,void *,void *,void *)
{
	R33Worker *w = static_cast<R33Worker *>(owner);
	__atomic_store_n(&w->fStopped,1,__ATOMIC_RELEASE);
	if (w->fTimerAdded) w->fTimer->cancelTimeout();
	return kIOReturnSuccess;
}

void
R33Worker::stop(void)
{
	if (fLoop != NULL) (void)fLoop->runAction(halt,this);
	else __atomic_store_n(&fStopped,1,__ATOMIC_RELEASE);
}

void
R33Worker::free(void)
{
	stop();
	if (fTimerAdded) { fLoop->removeEventSource(fTimer); fTimerAdded = false; }
	if (fAdded) { fLoop->removeEventSource(fEvent); fAdded = false; }
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fEvent);
	OSSafeReleaseNULL(fLoop);
	OSObject::free();
}

#endif
