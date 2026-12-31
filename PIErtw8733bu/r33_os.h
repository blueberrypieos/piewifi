/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_OS_H
#define PIE_R33_OS_H
#include "r33.h"
#ifdef __cplusplus
extern "C" {
#endif
int r33_file_read(const char *, size_t, uint8_t **, size_t *);
uint64_t r33_now_ms(void);
#ifdef __cplusplus
}
#endif
#endif
