/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * The calls QWXPCI.cpp makes into PIEqwx's C glue. There is one qwx at a
 * time, as the family has one controller.
 *
 * qwx_pie_new() takes the chip's PCI function, the caller's host pointer
 * for the calls of qwx_pie_os.h, and BAR 0's mapping. qwx_pie_start()
 * loads the firmware, which takes seconds, and gives the driver handle for
 * attachDriver(), or NULL with *error set. The caller then passes it each
 * message of the chip with qwx_pie_intr() and runs qwx_pie_run_tasks() for
 * each kick of a queue, on a thread for each queue and one for messages.
 * All of these are called outside the gate.
 *
 * qwx_pie_detach() follows detachDriver(). After it the chip does no DMA
 * and sends no messages, and no task is queued. The caller then stops the
 * threads, and qwx_pie_delete() frees everything.
 */
#ifndef _QWX_PIE_KEXT_H
#define _QWX_PIE_KEXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QWX_PIE_VECTORS		32
#define QWX_PIE_QUEUES		2

struct qwx_pie;
struct pie_pci_device;
struct pie80211_drv;

struct qwx_pie *qwx_pie_new(struct pie_pci_device *pci, void *host, uintptr_t regs,
    uint64_t phys, uint64_t size);
struct pie80211_drv *qwx_pie_start(struct qwx_pie *p, int *error);
void qwx_pie_intr(struct qwx_pie *p, unsigned int vector);
void qwx_pie_run_tasks(struct qwx_pie *p, int queue);
void qwx_pie_detach(struct qwx_pie *p);
void qwx_pie_delete(struct qwx_pie *p);

#ifdef __cplusplus
}
#endif

#endif
