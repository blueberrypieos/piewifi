/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef _PIE80211_IOCTL_H
#define _PIE80211_IOCTL_H

#include <stdint.h>

#define PIE80211_CMD_JOIN_ADD		0x50570001
#define PIE80211_CMD_JOIN_DEL		0x50570002
#define PIE80211_CMD_JOIN_FLUSH		0x50570003
#define PIE80211_CMD_JOIN_LIST		0x50570004
#define PIE80211_CMD_SCAN		0x50570005
#define PIE80211_CMD_NODES		0x50570006
#define PIE80211_CMD_STATUS		0x50570007
#define PIE80211_CMD_COUNTRY		0x50570008
#define PIE80211_CMD_WATCH		0x50570009
#define PIE80211_CMD_RECOVER		0x5057000a
#define PIE80211_CMD_RECOVERY_STATUS	0x5057000b
#define PIE80211_CMD_ADDRESS		0x5057000c
/* As JOIN_ADD, but a link to another network stays up. */
#define PIE80211_CMD_JOIN_STORED	0x5057000d
/* usage: the time in ms, a uint32_t, in which a scan listens on each channel once. */
#define PIE80211_CMD_SCAN_TIME		0x5057000e

#define PIE80211_SSID_MAX		32
#define PIE80211_PSK_LEN		32
#define PIE80211_JOIN_MAX		16
#define PIE80211_NODES_MAX		64

#define PIE80211_SEC_OPEN		0
#define PIE80211_SEC_WPA2_PSK		1
#define PIE80211_SEC_OTHER		2

#define PIE80211_STATE_INIT		0
#define PIE80211_STATE_SCAN		1
#define PIE80211_STATE_AUTH		2
#define PIE80211_STATE_ASSOC		3
#define PIE80211_STATE_RUN		4

#define PIE80211_PROBLEM_NONE		0
#define PIE80211_PROBLEM_GROUP_CIPHER	1
#define PIE80211_PROBLEM_PAIRWISE_CIPHER 2
#define PIE80211_PROBLEM_KEY_INSTALL	3
#define PIE80211_PROBLEM_EAPOL_NOACK	4
#define PIE80211_PROBLEM_HANDSHAKE	5
#define PIE80211_PROBLEM_HANDSHAKE_TIMEOUT	6
#define PIE80211_PROBLEM_HARDWARE_TIMEOUT	7
#define PIE80211_PROBLEM_DRIVER		8
#define PIE80211_PROBLEM_CHANNEL		9
#define PIE80211_PROBLEM_ASSOCIATION	10
#define PIE80211_PROBLEM_HANDSHAKE_KNOWN	11

#define PIE80211_RECOVERY_NONE		0
#define PIE80211_RECOVERY_BEACONS	1
#define PIE80211_RECOVERY_RECEIVE	2
#define PIE80211_RECOVERY_ANSWERS	3
#define PIE80211_RECOVERY_FIRMWARE	4
#define PIE80211_RECOVERY_DRIVER	5
#define PIE80211_RECOVERY_TRANSMIT	6
#define PIE80211_RECOVERY_SWITCH	7

struct pie80211_ssid {
	uint8_t len;
	uint8_t bytes[PIE80211_SSID_MAX];
};

struct pie80211_join_req {
	struct pie80211_ssid ssid;
	uint8_t security;
	uint8_t priority;
	uint8_t psk[PIE80211_PSK_LEN];
};

struct pie80211_join_entry {
	struct pie80211_ssid ssid;
	uint8_t security;
	uint8_t priority;
};

struct pie80211_join_list {
	uint32_t count;
	struct pie80211_join_entry entries[PIE80211_JOIN_MAX];
};

struct pie80211_node_info {
	uint8_t bssid[6];
	uint8_t channel;
	uint8_t security;
	int8_t rssi;
	struct pie80211_ssid ssid;
};

struct pie80211_nodes {
	uint32_t count;
	struct pie80211_node_info nodes[PIE80211_NODES_MAX];
};

struct pie80211_status {
	uint32_t state;
	uint32_t link_up;
	uint32_t rate_kbps;
	uint8_t bssid[6];
	uint8_t channel;
	int8_t rssi;
	struct pie80211_ssid ssid;
	uint16_t rx_ba_tids;
	uint32_t problem;
	struct pie80211_ssid problem_ssid;
	uint16_t tx_ba_tids;
};

struct pie80211_recovery_status {
	uint32_t recoveries;
	uint32_t recovery_reason;
	uint32_t recovery_age;
};

struct pie80211_country {
	char code[2];
};

/* usage: the address a driver made up and asks to store. */
struct pie80211_address {
	uint8_t bytes[6];
};

struct pie80211_watch {
	uint32_t state;
	uint32_t link_up;
	int32_t start_error;
};

#endif
