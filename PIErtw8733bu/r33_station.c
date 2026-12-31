/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <string.h>
#include "r33_station.h"

static unsigned
channel_number(uint16_t frequency)
{
	if (frequency == 2484) return 14;
	return frequency >= 2412 && frequency <= 2472 && (frequency-2412)%5 == 0 ?
	    1+(frequency-2412)/5 : 0;
}

static int
minimum(int a,int b)
{
	return a < b ? a : b;
}

static unsigned
channel_group(unsigned ch)
{
	return ch <= 2 ? 0 : ch <= 5 ? 1 : ch <= 8 ? 2 : ch <= 11 ? 3 : ch <= 13 ? 4 : 5;
}

static int
signed_nibble(unsigned value)
{
	return (value & 8) != 0 ? (int)(value & 15)-16 : (int)(value & 15);
}

static unsigned
domain(const struct r33_hw *h,const char code[2])
{
	const struct r33_section *s = &h->tables.section[18];
	for (size_t at = 0; at < s->length; at += 4)
		if (s->bytes[at] == (uint8_t)code[0] && s->bytes[at+1] == (uint8_t)code[1])
			return s->bytes[at+2];
	return 255;
}

static int
limit(const struct r33_hw *h,unsigned regd,unsigned channel,unsigned rate,int *out)
{
	const struct r33_section *s = &h->tables.section[h->rfe == 12 ? 10 : 9];
	int found = 128;
	for (size_t at = 0; at < s->length; at += 6) {
		const uint8_t *p = s->bytes+at;
		int value = (int8_t)p[5];
		if (value == -128 || value == 127) continue;
		if ((regd == 255 || p[0] == regd) && p[1] == 0 && p[2] == 0 &&
		    p[3] == rate && p[4] == channel) found = minimum(found,value);
	}
	if (found == 128) return ENOTSUP;
	*out = found;
	return 0;
}

static int
power_by_rate(const struct r33_hw *h,uint8_t out[2][20])
{
	const struct r33_section *s = &h->tables.section[h->rfe == 12 ? 8 : 7];
	unsigned seen[2] = {0,0};
	for (size_t at = 0; at < s->length; at += 24) {
		const uint8_t *p = s->bytes+at;
		unsigned path = r33_le32(p+4),addr = r33_le32(p+12);
		if (r33_le32(p) != 0) continue;
		if (path > 1 || r33_le32(p+8) != 0 || r33_le32(p+16) != UINT32_MAX) return EINVAL;
		unsigned base = 0xc20U+path*0x200U;
		if (addr < base || addr > base+16 || (addr-base)%4 != 0) return EINVAL;
		unsigned group = (addr-base)/4;
		if ((seen[path] & (1U << group)) != 0) return EINVAL;
		seen[path] |= 1U << group;
		memcpy(out[path]+group*4,p+20,4);
		for (unsigned i = 0; i < 4; ++i) if (p[20+i] > 127) return EINVAL;
	}
	return seen[0] == 31 && seen[1] == 31 ? 0 : EINVAL;
}

static const uint8_t *
curve(const struct r33_hw *h,unsigned id)
{
	const struct r33_section *s = &h->tables.section[12];
	for (size_t at = 0; at+4 <= s->length;) {
		unsigned rows = s->bytes[at+2],length = rows*30;
		if (length > s->length-at-4) return NULL;
		if (r33_le16(s->bytes+at) == id && rows == 1) return s->bytes+at+4;
		at += 4+length;
	}
	return NULL;
}

static int
factory_de(const struct r33_hw *h,unsigned path,unsigned ch,int *cck,int *ofdm)
{
	unsigned base = path == 0 ? 0x10 : 0x3a;
	bool erased = true;
	for (unsigned i = 0; i < 11; ++i) if (h->logical[base+i] != 255) erased = false;
	if (path == 0)
		for (unsigned i = 0x22; i <= 0x2f; ++i) if (h->logical[i] != 255) erased = false;
	unsigned trim_at = (ch <= 7 ? 0x1dd : 0x1db)-path;
	bool no_trim = true;
	for (unsigned i = 0x1d4; i <= 0x1dd; ++i) if (h->physical[i] != 255) no_trim = false;
	int trim = no_trim ? 0 : (int8_t)h->physical[trim_at];
	unsigned group = channel_group(ch);
	*cck = (erased ? 0 : (int8_t)h->logical[base+group])+trim;
	*ofdm = (erased ? 0 : (int8_t)h->logical[base+6+minimum((int)group,4)])+trim;
	return 0;
}

int
r33_station_power(struct r33_hw *h,const char country[2],const char factory[2],int ceiling)
{
	uint8_t pg[2][20];
	int limits[3],target[2][20],index[2][20];
	uint32_t params[R33_PARAMETERS] = {0};
	int32_t constants[7];
	unsigned ch = channel_number(h->frequency),group = channel_group(ch);
	if (ch == 0 || ch == 14 || h->tx_enabled || h->tables.section[18].bytes == NULL) return ENOTSUP;
	int error = power_by_rate(h,pg);
	if (error != 0) return error;
	for (unsigned i = 0; i < 7; ++i) {
		error = r33_station_constant(h,i,&constants[i]);
		if (error != 0) return error;
	}
	if (constants[0] < 0 || constants[0] > 127 || constants[1] < -128 || constants[1] > 0 ||
	    constants[2] < 0 || constants[2] > 255 || constants[3] != 42 || constants[4] != 127 ||
	    constants[5] != 2 || constants[6] < 0 || constants[6] > 127 || ceiling < -128 || ceiling > 127) return EINVAL;
	unsigned requested = domain(h,country);
	unsigned board = domain(h,factory);
	if (factory[0] == '0' && factory[1] == '0' && h->logical[0xb8] != 255) {
		char plan[2] = {0,(char)(h->logical[0xb8] & 127)};
		board = domain(h,plan);
	}
	for (unsigned section = 0; section < 3; ++section) {
		int a,b;
		if ((error = limit(h,requested,ch,section,&a)) != 0 ||
		    (error = limit(h,board,ch,section,&b)) != 0) return error;
		limits[section] = minimum(ceiling,minimum(a,b));
	}
	unsigned mode = h->logical[0xc8] >> 4;
	if (mode > 7) return ENOTSUP;
	h->tracking_mode = (uint8_t)mode;
	for (unsigned path = 0; path < 2; ++path) {
		unsigned base = 0x10+path*(unsigned)constants[3];
		if (mode <= 3 && (h->logical[base+group] > 127 ||
		    h->logical[base+6+minimum((int)group,4)] > 127 || h->logical[base+11] == 255)) return EINVAL;
		for (unsigned rate = 0; rate < 20; ++rate) {
			unsigned section = rate < 4 ? 0 : rate < 12 ? 1 : 2;
			unsigned reference = section == 0 ? 3 : section == 1 ? 11 : 19;
			target[path][rate] = minimum(pg[path][rate],limits[section]);
			if (mode <= 3) {
				int power = section == 0 ? h->logical[base+group] :
				    h->logical[base+6+minimum((int)group,4)] + constants[5]*
				    signed_nibble(section == 1 ? h->logical[base+11] : h->logical[base+11] >> 4);
				power += target[path][rate]-pg[path][reference];
				if (power < 0) return ERANGE;
				index[path][rate] = power > constants[4] ? constants[4] : power;
			}
		}
	}
	if (mode >= 4) {
		const uint8_t *down = curve(h,h->tx_rate <= 3 ? 10 : 6),*up = curve(h,h->tx_rate <= 3 ? 11 : 7);
		if (down == NULL || up == NULL) return EINVAL;
		if (minimum(target[0][19],target[1][19])-constants[0] < constants[1]) return ENOTSUP;
		for (unsigned rate = 0; rate < 20; ++rate) {
			int value = minimum(target[0][rate],target[1][rate])-constants[0];
			if (value < -128 || value > 127) return ERANGE;
			params[rate/4] |= (uint32_t)(uint8_t)value << (8*(rate%4));
		}
		for (unsigned i = 0; i < 64; ++i) {
			int value = i < 32 ? -(int)down[minimum((int)i,29)] : up[minimum(64-(int)i,29)];
			params[16+i/4] |= (uint32_t)(uint8_t)value << (8*(i%4));
		}
		int cck,ofdm;
		(void)factory_de(h,0,ch,&cck,&ofdm);
		params[33] = (uint8_t)cck; params[34] = (uint8_t)ofdm; params[40] = (uint8_t)(ofdm-constants[6]);
		(void)factory_de(h,1,ch,&cck,&ofdm);
		params[35] = (uint8_t)cck; params[36] = (uint8_t)ofdm; params[42] = (uint8_t)(ofdm-constants[6]);
		params[37] = h->logical[0xba] == 255 ? (unsigned)constants[2] : h->logical[0xba];
		if ((error = r33_station_program(h,7,NULL)) == 0) error = r33_station_program(h,8,params);
		if (error == 0) error = r33_station_program(h,9,params);
	} else {
		for (unsigned path = 0; path < 2; ++path) {
			params[32] |= (uint32_t)index[path][3] << (16*path);
			params[32] |= (uint32_t)index[path][19] << (16*path+8);
		}
		for (unsigned rate = 0; rate < 20; ++rate) {
			unsigned reference = rate < 4 ? 3 : 19;
			int difference = minimum(index[0][rate]-index[0][reference],index[1][rate]-index[1][reference]);
			if (difference < -64 || difference > 63) return ERANGE;
			params[rate/4] |= (uint32_t)(uint8_t)difference << (8*(rate%4));
		}
		if ((error = r33_station_program(h,7,NULL)) == 0) error = r33_station_program(h,10,params);
	}
	if (error == 0 && (h->physical[0x1e7] != 255 || h->physical[0x1e6] != 255)) {
		if (h->physical[0x1e7] == 255 || h->physical[0x1e6] == 255) return EINVAL;
		params[43] = h->physical[0x1e7] & 15;
		params[44] = h->physical[0x1e6] & 15;
		error = r33_station_program(h,11,params);
	}
	return error;
}

static int
mailbox(struct r33_hw *h,const uint8_t command[8])
{
	unsigned box = h->mailbox & 3;
	int error = r33_wait_reg(h,0x1cc,1,1U << box,0,100);
	if (error != 0) return error;
	r33_write_reg(h,(uint16_t)(0x1f0+box*4),4,r33_le32(command+4));
	r33_write_reg(h,(uint16_t)(0x1d0+box*4),4,r33_le32(command));
	if (h->error == 0) h->mailbox = (uint8_t)((box+1)&3);
	return h->error;
}

int
r33_station_setup(struct r33_hw *h)
{
	int error = r33_station_program_validate(h->tables.section[16].bytes,
	    h->tables.section[16].length,h->tables.section[16].count);
	if (error == 0) {
		r33_write_reg(h,0x670,4,R33_BIT(31)|R33_BIT(30));
		error = r33_wait_reg(h,0x670,4,R33_BIT(31),0,1000);
	}
	if (error == 0) error = r33_station_program(h,1,NULL);
	if (error == 0) error = r33_station_program(h,12,NULL);
	if (error == 0) error = r33_station_trim(h);
	return error;
}

int
r33_station_trim(struct r33_hw *h)
{
	uint32_t params[R33_PARAMETERS] = {0};
	if (h->physical[0x1e3] == 255 && h->physical[0x1e2] == 255) return 0;
	if (h->physical[0x1e3] == 255 || h->physical[0x1e2] == 255) return EINVAL;
	params[45] = h->physical[0x1e3] & 63;
	params[46] = h->physical[0x1e2] & 63;
	return r33_station_program(h,13,params);
}

int
r33_station_quiet(struct r33_hw *h)
{
	h->tx_enabled = false;
	int error = r33_wait_reg(h,0x41a,2,0x7ff,0x7ff,4000);
	int pause = r33_station_program(h,6,NULL);
	return error != 0 ? error : pause;
}

int
r33_station_transmit(struct r33_hw *h,bool on)
{
	int error = r33_station_program(h,on ? 5 : 6,NULL);
	h->tx_enabled = on && error == 0;
	return error;
}

int
r33_station_rate(const struct pie80211_drv_state *state,uint8_t *rate)
{
	static const uint8_t rates[12] = {2,4,11,22,12,18,24,36,48,72,96,108};
	unsigned smallest = 255,selected = 0;
	bool basic = false,found = false;
	if (rate == NULL || state->ht || state->nrates > PIE80211_DRV_MAXRATES) return ENOTSUP;
	for (unsigned i = 0; i < state->nrates; ++i) if ((state->rates[i]&128) != 0) basic = true;
	for (unsigned i = 0; i < state->nrates; ++i)
		for (unsigned n = 0; n < 12; ++n)
			if ((state->rates[i]&127) == rates[n] && (!basic || (state->rates[i]&128) != 0) && rates[n] < smallest) {
				smallest = rates[n]; selected = n; found = true;
			}
	if (!found) return ENOTSUP;
	*rate = (uint8_t)selected;
	return 0;
}

int
r33_station_state(struct r33_hw *h,const struct pie80211_drv_state *state,uint8_t *rate)
{
	static const uint8_t rates[12] = {2,4,11,22,12,18,24,36,48,72,96,108};
	uint32_t supported = 0,basic = 0;
	unsigned lowest = 255,selected = 0;
	if (state->ht || state->nrates > PIE80211_DRV_MAXRATES || rate == NULL) return ENOTSUP;
	if (state->state == PIE80211_DRV_S_INIT || state->state == PIE80211_DRV_S_SCAN) {
		uint8_t disconnect[8] = {1,0,0,0,0,0,0,0};
		r33_change_reg(h,0x102,1,3,0);
		r33_change_reg(h,0x550,1,R33_BIT(4),R33_BIT(4));
		int error = mailbox(h,disconnect);
		if (error == 0) error = r33_station_program(h,3,NULL);
		return error;
	}
	if (state->state < PIE80211_DRV_S_AUTH || state->state > PIE80211_DRV_S_RUN ||
	    (state->bssid[0] & 1) != 0 || !r33_mac_valid(state->bssid)) return EINVAL;
	if (state->state == PIE80211_DRV_S_RUN &&
	    (state->aid == 0 || (state->aid & ~0x7ff) != 0 || state->beacon_int == 0)) return EINVAL;
	for (unsigned i = 0; i < state->nrates; ++i)
		for (unsigned n = 0; n < 12; ++n)
			if ((state->rates[i] & 127) == rates[n]) {
				supported |= 1U << n;
				if ((state->rates[i] & 128) != 0) basic |= 1U << n;
			}
	if (supported == 0) return ENOTSUP;
	if (basic == 0) basic = supported;
	for (unsigned n = 0; n < 12; ++n)
		if ((basic & (1U << n)) != 0 && rates[n] < lowest) { lowest = rates[n]; selected = n; }
	*rate = h->tx_rate = (uint8_t)selected;
	for (unsigned i = 0; i < 6; ++i) r33_write_reg(h,(uint16_t)(0x618+i),1,state->bssid[i]);
	r33_change_reg(h,0x102,1,3,2);
	r33_change_reg(h,0x440,4,0xfff,basic);
	r33_write_reg(h,0x51b,1,(state->erp & PIE80211_DRV_ERP_SHORT_SLOT) != 0 ? 9 : 20);
	r33_change_reg(h,0x66a,1,R33_BIT(1),(state->erp & PIE80211_DRV_ERP_SHORT_PREAMBLE) != 0 ? R33_BIT(1) : 0);
	int error = r33_station_program(h,4,NULL);
	if (error != 0) return error;
	if (state->state == PIE80211_DRV_S_RUN) {
		r33_write_reg(h,0x6a8,2,0xf800U|state->aid);
		r33_write_reg(h,0x554,2,state->beacon_int);
		r33_change_reg(h,0x550,1,R33_BIT(4),0);
		uint8_t mask[8] = {0x40,0,0,0xc0,0,0,0,0};
		r33_store32(mask+4,supported);
		error = mailbox(h,mask);
		uint8_t media[8] = {1,0x11,0,0,0,0,0,0};
		if (error == 0) error = mailbox(h,media);
	}
	return error != 0 ? error : h->error;
}

unsigned
r33_station_pipe(const struct r33_hw *h,uint8_t qsel)
{
	if (qsel > 7 && qsel != 16 && qsel != 17 && qsel != 18) return 4;
	unsigned shift = qsel == 0 || qsel == 3 ? 8 : qsel == 1 || qsel == 2 ? 10 :
	    qsel == 4 || qsel == 5 ? 6 : qsel == 6 || qsel == 7 ? 4 : qsel == 18 ? 12 : 14;
	const struct r33_section *s = &h->tables.section[15];
	for (size_t at = 0; at < s->length; at += 24) {
		const uint8_t *p = s->bytes+at;
		if (p[1] == 14 && r33_le16(p+4) == 0x10c && r33_le16(p+6) == h->bulk_outs+32U) {
			unsigned dma = (r33_le32(p+12) >> shift)&3;
			return dma == 3 ? 0 : dma == 2 ? 1 : dma == 1 ? 2 : 3;
		}
	}
	return 4;
}
