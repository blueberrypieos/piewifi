/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-03: Bounded read-only logical eFuse decoding for PIE.
 */
#include <errno.h>
#include <string.h>
#include "r33.h"

int
r33_efuse_decode(const uint8_t *physical, size_t available, uint8_t *logical, size_t capacity)
{
	size_t cursor = 0;
	if (physical == NULL || logical == NULL || available == 0 || capacity == 0 ||
	    available > R33_EFUSE_USABLE || capacity > R33_LOGICAL)
		return EINVAL;
	memset(logical, 0xff, capacity);
	while (cursor < available) {
		uint8_t first = physical[cursor++], enabled;
		unsigned block;
		if (first == 255)
			return 0;
		if ((first & 31) == 15) {
			uint8_t second;
			if (cursor == available)
				return EINVAL;
			second = physical[cursor++];
			if (second == 255)
				return 0;
			block = ((unsigned)(second & 240) >> 1) | (first >> 5);
			enabled = second & 15;
		} else {
			block = first >> 4;
			enabled = first & 15;
		}
		for (unsigned word = 0; word < 4; ++word) {
			size_t destination;
			if ((enabled & (1U << word)) != 0)
				continue;
			destination = block * 8U + word * 2U;
			if (available - cursor < 2 || destination >= capacity || capacity - destination < 2)
				return EINVAL;
			memcpy(logical + destination, physical + cursor, 2);
			cursor += 2;
		}
	}
	return 0;
}
