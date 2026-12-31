/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_REGULATORY_H
#define PIE_R33_REGULATORY_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int r33_country_decode(const uint8_t[2], char[2]);
int r33_domain_channels(const char[2], const char[2], uint16_t[14], size_t *);
int r33_domain_transmit(const char[2],const char[2],uint16_t,int *);
int r33_domain_permits(const char[2], const char[2], uint16_t);
#ifdef __cplusplus
}
#endif
#endif
