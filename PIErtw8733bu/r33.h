/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef PIE_R33_H
#define PIE_R33_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define R33_TABLE_MAX 131072U
#define R33_FW_MAX 262144U
#define R33_SECTION_COUNT 19U
#define R33_TXDESC 40U
#define R33_CHUNK 8192U
#define R33_PHYSICAL 512U
#define R33_LOGICAL 768U
#define R33_STATS_CAP 16384U
#define R33_RECEIVE_REGS 54U
#define R33_RECEIVE_COUNTERS 7U
#define R33_HEALTH_REGS 14U
#define R33_EFUSE_USABLE (R33_PHYSICAL - 124U)
#define R33_BIT(n) (UINT32_C(1) << (n))

struct r33_section {
	const uint8_t *bytes;
	uint32_t count;
	uint32_t length;
};
struct r33_tables {
	struct r33_section section[R33_SECTION_COUNT];
};
struct r33_segment {
	const uint8_t *bytes;
	uint32_t address;
	uint32_t length;
};
struct r33_firmware {
	uint16_t version;
	uint8_t subversion, subindex;
	struct r33_segment segment[2];
};
struct r33_io {
	void *context;
	int (*read)(void *, uint16_t, unsigned, uint32_t *);
	int (*write)(void *, uint16_t, unsigned, uint32_t);
	int (*send)(void *, const uint8_t *, size_t);
	uint64_t (*now_ms)(void *);
	void (*delay_us)(void *, unsigned);
};
struct r33_receive_reg {
	uint16_t address;
	uint8_t width;
	const char *name;
};
struct r33_receive_snapshot {
	uint32_t values[R33_RECEIVE_REGS];
	uint16_t frequency,failed_register;
	int error;
};
#define R33_FIRMWARE_READY UINT32_C(0xc078)
struct r33_health {
	uint64_t taken_ms;
	uint32_t values[R33_HEALTH_REGS];
	uint16_t failed_register;
	int error;
};
extern const struct r33_receive_reg r33_receive_registers[R33_RECEIVE_REGS];
extern const struct r33_receive_reg r33_health_registers[R33_HEALTH_REGS];
struct r33_channel_diagnostic {
	uint16_t frequency;
	uint8_t phase,attempts;
	int error,read_error;
	uint32_t initial_c5,last_c5,original18,expected18,a18,b18;
	uint32_t initial_mode,mode,wire,enable,rf0,rf5,a0,dd;
	uint32_t initial_a0,prepared_mode,prepared_a0;
	uint32_t clock,reset,sys,rf_control_a,rf_control_b;
};
struct r33_hw {
	struct r33_io io;
	struct r33_tables tables;
	struct r33_channel_diagnostic channel;
	uint32_t rf_a0_expected,rf_a0_loaded,rf_a0_ready,rf_wire;
	uint32_t rf_b1_expected,rf_b1_loaded;
	bool rf_a0_present,rf_b1_present;
	uint64_t deadline;
	int error;
	uint16_t failed_register;
	uint8_t cut, rom, rf_type, chip;
	uint8_t rfe, package, antenna, bulk_outs;
	uint16_t frequency;
	bool antenna_known, radio_ready, tx_enabled;
	uint8_t mailbox, tracking_mode, tx_rate;
	bool secure, test_chip, power_touched, powered, firmware_ready;
	uint8_t logical[R33_LOGICAL];
	uint8_t physical[R33_PHYSICAL];
	uint8_t packet[R33_TXDESC + R33_CHUNK + 8];
};

uint16_t r33_le16(const uint8_t *);
uint32_t r33_le32(const uint8_t *);
void r33_store16(uint8_t *, uint16_t);
void r33_store32(uint8_t *, uint32_t);
uint32_t r33_crc32(const uint8_t *, size_t);
void r33_sha256(const uint8_t *, size_t, size_t, size_t, uint8_t[32]);
int r33_tables_parse(const uint8_t *, size_t, struct r33_tables *);
int r33_firmware_parse(const uint8_t *, size_t, struct r33_firmware *);
int r33_firmware_validate(const uint8_t *, size_t, uint8_t, struct r33_firmware *);
int r33_efuse_decode(const uint8_t *, size_t, uint8_t *, size_t);
int r33_mac_valid(const uint8_t *);
int r33_tx_checksum(uint8_t *, size_t);
int r33_tx_packet(uint8_t *, size_t, const uint8_t *, size_t, size_t *);
int r33_identity(struct r33_hw *);
int r33_power(struct r33_hw *, bool);
int r33_download(struct r33_hw *, const struct r33_firmware *);
int r33_efuse_read(struct r33_hw *);
void r33_budget(struct r33_hw *, unsigned);
struct pie80211_drv;
uint32_t r33_read_reg(struct r33_hw *, uint16_t, unsigned);
void r33_write_reg(struct r33_hw *, uint16_t, unsigned, uint32_t);
void r33_change_reg(struct r33_hw *, uint16_t, unsigned, uint32_t, uint32_t);
int r33_wait_reg(struct r33_hw *, uint16_t, unsigned, uint32_t, uint32_t, unsigned);
int r33_program_validate(const uint8_t *, size_t, uint32_t);
int r33_stream_validate(unsigned, const uint8_t *, size_t);
int r33_condition(uint32_t, uint8_t, uint8_t, uint8_t);
int r33_stream(struct r33_hw *, unsigned);
int r33_program(struct r33_hw *, unsigned, unsigned);
int r33_radio_setup(struct r33_hw *);
int r33_radio_channel(struct r33_hw *, uint16_t, unsigned);
void r33_radio_snapshot(struct r33_hw *);
int r33_reference_dump(struct r33_hw *,char *,size_t,size_t *);
int r33_stats_append(char *,size_t,size_t *,const char *,uint64_t,bool);
int r33_health_read(struct r33_hw *,struct r33_health *);
int r33_receive_read(struct r33_hw *,struct r33_receive_snapshot *,bool);
int r33_receive_stats(char *,size_t,size_t *,const char *,const struct r33_receive_snapshot *,bool);
int r33_radio_rx(struct r33_hw *, bool);

#ifdef __cplusplus
}
#endif
#endif
