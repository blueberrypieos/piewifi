/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_STATION_H
#define PIE_R33_STATION_H
#include "r33.h"
#include <pie80211/driver.h>
#define R33_PARAMETERS 128U
#ifdef __cplusplus
extern "C" {
#endif
int r33_station_program_validate(const uint8_t *,size_t,uint32_t);
int r33_station_program(struct r33_hw *,unsigned,uint32_t[R33_PARAMETERS]);
int r33_station_constant(const struct r33_hw *,unsigned,int32_t *);
int r33_station_setup(struct r33_hw *);
int r33_station_trim(struct r33_hw *);
int r33_station_quiet(struct r33_hw *);
int r33_station_power(struct r33_hw *,const char[2],const char[2],int);
int r33_station_rate(const struct pie80211_drv_state *,uint8_t *);
int r33_station_state(struct r33_hw *,const struct pie80211_drv_state *,uint8_t *);
int r33_station_transmit(struct r33_hw *,bool);
unsigned r33_station_pipe(const struct r33_hw *,uint8_t);
#ifdef __cplusplus
}
#endif
#endif
