/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * The platform under PIEqwx's glue, in plain C types: qwx_pie_xnu.c and
 * QWXPCI.cpp in the kext, fakes in the host tests. host is the pointer
 * given to qwx_pie_new().
 *
 * sleep is called in the gate. It lets the gate go while it waits for a
 * wakeup of chan, and returns nonzero if nsec passed first; UINT64_MAX
 * waits for as long as it takes. kick has the queue's thread call
 * qwx_pie_run_tasks() once for a series of kicks, and does nothing once
 * the thread is stopped.
 *
 * dma_alloc gives memory that is contiguous, below 4 GiB, aligned to at
 * least align, a power of two, and mapped without caching. readfile gives
 * a file of exactly size bytes in a buffer of the family's malloc, and
 * EFBIG for one of another size.
 */
#ifndef _QWX_PIE_OS_H
#define _QWX_PIE_OS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct qwx_pie_os_dma {
	void *kva;
	uint64_t phys;
	void *cookie;
};

int qwx_pie_os_dma_alloc(size_t size, size_t align, struct qwx_pie_os_dma *d);
void qwx_pie_os_dma_free(struct qwx_pie_os_dma *d);
int qwx_pie_os_sleep(void *host, const volatile void *chan, uint64_t nsec);
void qwx_pie_os_wakeup(void *host, const volatile void *chan);
void qwx_pie_os_delay(unsigned int us);
void qwx_pie_os_kick(void *host, int queue);
int qwx_pie_os_readfile(const char *path, size_t size, unsigned char **bufp);

#ifdef __cplusplus
}
#endif

#endif
