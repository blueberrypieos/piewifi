# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: make -f PIErtw8733bu/Makefile [KERNEL_DEV=DIR] [O=DIR]
include common.mk
KEXT := PIErtw8733bu
KEXT_PLIST := PIErtw8733bu/Info.plist
KEXT_OBJ := $(O)/PIErtw8733bu
KEXT_LIBDIRS := $(O)/PIE80211Family $(IONETWORKING_KEXT_DIR)
REG := $(O)/rtw8733bu-regulatory
$(REG)/r33_regulatory_data.h: PIErtw8733bu/gen_regulatory.py regulatory/generate.py regulatory/upstream.json src/wireless-regdb/LICENSE src/wireless-regdb/db.txt
	mkdir -p $(@D)
	python3 PIErtw8733bu/gen_regulatory.py $@
KEXT_SOURCES := PIErtw8733bu/r33_stats.c PIErtw8733bu/r33_dump.c PIErtw8733bu/r33_program.c PIErtw8733bu/r33_station.c PIErtw8733bu/r33_hash.c PIErtw8733bu/r33_data.c PIErtw8733bu/r33_radio.c \
	PIErtw8733bu/r33_efuse.c PIErtw8733bu/r33_chip.c PIErtw8733bu/r33_stage2.c \
	PIErtw8733bu/r33_link.c PIErtw8733bu/r33_tx.c PIErtw8733bu/r33_cam.c PIErtw8733bu/r33_rx.c PIErtw8733bu/r33_regulatory.c PIErtw8733bu/r33_xnu.c PIErtw8733bu/RTW8733USB.cpp
KEXT_CFLAGS := -I$(CURDIR)/PIErtw8733bu -I$(CURDIR)/PIE80211Family/include \
	-I$(abspath $(REG)) -D_KERNEL -Wall -Wextra -Werror -Wno-unused-parameter
KEXT_CXXFLAGS := $(IONETWORKING_CXXFLAGS) -I$(CURDIR)/PIErtw8733bu -Wall -Wextra -Werror \
	-Wno-unused-parameter -Wno-inconsistent-missing-override
include $(PIETOOLCHAIN)/toolchain/kernel/kext.mk
$(KEXT_OBJS): | $(SDKDIR)/.stamp $(REG)/r33_regulatory_data.h
