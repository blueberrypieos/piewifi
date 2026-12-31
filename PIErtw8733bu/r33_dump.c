/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include <string.h>
#include "r33.h"

const struct r33_receive_reg r33_receive_registers[R33_RECEIVE_REGS] = {
	{0x100,2,"cr"}, {0x290,1,"rxdma_mode"}, {0x284,4,"rxpkt_num"},
	{0x280,4,"rx_aggregation"}, {0x10c,1,"pq_map"}, {0x608,4,"rcr"},
	{0x6a0,2,"mgmt_filter"}, {0x6a2,2,"control_filter"}, {0x6a4,2,"data_filter"},
	{0x1800,4,"rfe_mode"}, {0x1884,4,"rfe_route"}, {0x1d70,4,"rx_gain"},
	{0x11c,4,"rx_fifo"}, {0x288,1,"rxdma_status"},
	{0x104,4,"page_size"}, {0x114,4,"trx_boundary"}, {0x200,4,"tx_pages"},
	{0x204,4,"tx_pages_extra"}, {0x209,1,"reserved_page"}, {0x224,4,"llt"},
	{0x1c3c,4,"bb_enable"}, {0x1c24,4,"bb_clock"}, {0x1c64,4,"bb_reset"},
	{0x1c68,4,"ofdm_cca_gate"}, {0x2a24,4,"cck_cca_gate"},
	{0x1e24,4,"rx_path_enable"}, {0x1e28,4,"rx_path_select"},
	{0x180c,4,"rf_wire"}, {0x73,1,"grant_control"}, {0x765,1,"bt_grant"},
	{0x3c00,4,"rf_a_mode"}, {0x4c00,4,"rf_b_mode"},
	{0x3c14,4,"rf_a_control"}, {0x4c14,4,"rf_b_control"},
	{0x2aa0,4,"cck_cca"}, {0x2aac,4,"cck_crc"},
	{0x2c08,4,"ofdm_cca"}, {0x2c14,4,"ofdm_crc"},
	{0x1610,4,"rxpsf"}, {0x7d4,4,"rx_option"},
	{0x664,4,"mac_rx_report"}, {0x1690,4,"mac_rx_abort"}, {0x1694,4,"mac_plcp"},
	{0x2aa8,4,"cck_false_alarm"}, {0x2a34,4,"cck_rx_control"},
	{0x2a38,4,"cck_barker_sco"}, {0x2a3c,4,"cck_sco"}, {0x18ac,4,"agc_table"},
	{0x1100,4,"phy_request"}, {0x668,4,"rx_protocol"}, {0x60c,4,"rx_limit"},
	{0x1614,4,"rxpsf_types"}, {0x1a20,4,"cck_cs"}, {0x1a30,4,"cck_pd"}
};
const struct r33_receive_reg r33_health_registers[R33_HEALTH_REGS] = {
	{0x80,2,"fw_control"}, {0x100,2,"cr"}, {0x1cc,1,"mailbox"}, {0x210,4,"txdma_status"},
	{0x288,1,"rxdma_status"}, {0x284,4,"rxpkt_num"}, {0x11c,4,"rx_fifo"}, {0x41a,2,"tx_empty"},
	{0x522,1,"tx_pause"}, {0x550,1,"beacon_control"}, {0x560,4,"tsf"}, {0x608,4,"rcr"}, {0x204,4,"tx_pages"},
	{0x3d08,4,"thermal"}
};
static const unsigned receive_counters[R33_RECEIVE_COUNTERS] = {34,35,36,37,40,41,43};

int
r33_health_read(struct r33_hw *h,struct r33_health *out)
{
	if (h == NULL || out == NULL) return EINVAL;
	int saved_error = h->error;
	uint16_t saved_register = h->failed_register;
	uint64_t saved_deadline = h->deadline;
	memset(out,0,sizeof(*out));
	r33_budget(h,100);
	for (unsigned i = 0; i < R33_HEALTH_REGS && h->error == 0; ++i)
		out->values[i] = r33_read_reg(h,r33_health_registers[i].address,r33_health_registers[i].width);
	out->error = h->error; out->failed_register = h->failed_register;
	out->taken_ms = h->io.now_ms(h->io.context);
	h->error = saved_error; h->failed_register = saved_register; h->deadline = saved_deadline;
	return out->error;
}

int
r33_receive_read(struct r33_hw *h,struct r33_receive_snapshot *out,bool counters_only)
{
	if (h == NULL || out == NULL) return EINVAL;
	int saved_error = h->error;
	uint16_t saved_register = h->failed_register;
	uint64_t saved_deadline = h->deadline;
	memset(out,0,sizeof(*out)); out->frequency = h->frequency;
	r33_budget(h,100);
	unsigned count = counters_only ? R33_RECEIVE_COUNTERS : R33_RECEIVE_REGS;
	for (unsigned at = 0; at < count && h->error == 0; ++at) {
		unsigned i = counters_only ? receive_counters[at] : at;
		out->values[i] = r33_read_reg(h,r33_receive_registers[i].address,r33_receive_registers[i].width);
	}
	out->error = h->error; out->failed_register = h->failed_register;
	h->error = saved_error; h->failed_register = saved_register; h->deadline = saved_deadline;
	return out->error;
}

int
r33_stats_append(char *out,size_t capacity,size_t *used,const char *name,uint64_t value,bool hex)
{
	char digits[20];
	static const char alphabet[] = "0123456789abcdef";
	unsigned n = 0,base = hex ? 16 : 10;
	if (out == NULL || used == NULL || name == NULL || *used >= capacity) return EINVAL;
	size_t length = strlen(name);
	do { digits[n++] = alphabet[value%base]; value /= base; } while (value != 0);
	size_t size = length+1+n+(hex ? 2U : 0U)+1;
	if (size >= capacity-*used) return ENOSPC;
	memcpy(out+*used,name,length); *used += length;
	out[(*used)++] = '=';
	if (hex) { out[(*used)++] = '0'; out[(*used)++] = 'x'; }
	while (n != 0) out[(*used)++] = digits[--n];
	out[(*used)++] = '\n'; out[*used] = 0;
	return 0;
}

int
r33_receive_stats(char *out,size_t capacity,size_t *used,const char *prefix,const struct r33_receive_snapshot *sample,bool counters_only)
{
	if (prefix == NULL || sample == NULL) return EINVAL;
	char key[48];
	size_t base = strlen(prefix);
	unsigned count = counters_only ? R33_RECEIVE_COUNTERS : R33_RECEIVE_REGS;
	for (unsigned at = 0; at < count; ++at) {
		unsigned i = counters_only ? receive_counters[at] : at;
		size_t length = strlen(r33_receive_registers[i].name);
		if (base >= sizeof(key) || length >= sizeof(key)-base) return ENOSPC;
		memcpy(key,prefix,base); memcpy(key+base,r33_receive_registers[i].name,length+1);
		int error = r33_stats_append(out,capacity,used,key,sample->values[i],true);
		if (error != 0) return error;
	}
	return 0;
}

int
r33_reference_dump(struct r33_hw *h,char *out,size_t capacity,size_t *length)
{
	static const char *const blocks[16] = {"MAC_SYS","MAC_DMA","MAC_TX","MAC_RESP",
	    "MAC_TIMING","MAC_RX","MAC_PORT","MAC_EXT","BB_PHY","BB_CCK","BB_RFE",
	    "BB_CAL","BB_POWER","COEX","RF_A","RF_B"};
	static const char hex[] = "0123456789abcdef";
	const struct r33_section *s = &h->tables.section[17];
	size_t used = 0;
	if (out == NULL || length == NULL || s->bytes == NULL || s->count != 2032 || s->length != 2032*4)
		return EINVAL;
	*length = 0;
	for (size_t at = 0; at < s->length; at += 4) {
		const uint8_t *p = s->bytes+at;
		unsigned block = p[0],width = p[1],address = r33_le16(p+2);
		if (block >= 16 || (width != 1 && width != 2 && width != 4)) return EINVAL;
		unsigned port = block < 14 ? address : 0x3c00+(block-14)*0x1000+address*4;
		uint32_t value = r33_read_reg(h,(uint16_t)port,width);
		if (h->error != 0) return h->error;
		size_t name = strlen(blocks[block]);
		if (name+18 >= capacity-used) return ENOSPC;
		memcpy(out+used,blocks[block],name); used += name; out[used++] = ' ';
		for (int i = 3; i >= 0; --i) out[used++] = hex[(address >> (4*i))&15];
		out[used++] = ' '; out[used++] = (char)('0'+width); out[used++] = ' ';
		for (int i = 7; i >= 0; --i) out[used++] = hex[(value >> (4*i))&15];
		out[used++] = '\n';
	}
	out[used] = 0; *length = used+1;
	return 0;
}
