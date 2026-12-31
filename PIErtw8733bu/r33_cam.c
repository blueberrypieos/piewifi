/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2018-2019 Realtek Corporation
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 * Modified 2026-12-04: Bounded native CAM updates and temporary-key erasure for PIE.
 */
#include <errno.h>
#include <string.h>
#include "r33_tx.h"

int
r33_cam_words(uint32_t out[8], const uint8_t addr[6], const uint8_t key[16], unsigned id, bool group)
{
	if (out == NULL || addr == NULL || key == NULL || id > 3) return EINVAL;
	memset(out,0,8*sizeof(*out));
	out[0] = id | (4U << 2) | R33_BIT(15) | (uint32_t)addr[0] << 16 | (uint32_t)addr[1] << 24;
	if (group) out[0] |= R33_BIT(6);
	out[1] = r33_le32(addr+2);
	for (unsigned word = 0; word < 4; ++word) out[2+word] = r33_le32(key+word*4);
	return 0;
}

static int
cam_word(struct r33_hw *h, unsigned slot, unsigned word, uint32_t value)
{
	r33_write_reg(h,0x674,4,value);
	r33_write_reg(h,0x670,4,R33_BIT(31) | R33_BIT(16) | (slot << 3) | word);
	return r33_wait_reg(h,0x670,4,R33_BIT(31),0,100);
}

int
r33_cam_clear(struct r33_hw *h, unsigned slot)
{
	if (slot >= 32) return EINVAL;
	for (unsigned word = 0; word < 8 && h->error == 0; ++word)
		(void)cam_word(h,slot,word,0);
	return h->error;
}

int
r33_cam_set(struct r33_hw *h, unsigned slot, const uint8_t addr[6], const uint8_t key[16],
    unsigned id, bool group)
{
	uint32_t content[8];
	if (slot >= 32 || (group && slot != id) || (!group && slot < 4)) return EINVAL;
	int error = r33_cam_words(content,addr,key,id,group);
	if (error != 0) return error;
	error = r33_cam_clear(h,slot);
	for (unsigned n = 8; n != 0 && error == 0; --n)
		error = cam_word(h,slot,n-1,content[n-1]);
	for (unsigned n = 0; n < 8; ++n) ((volatile uint32_t *)content)[n] = 0;
	return error;
}
