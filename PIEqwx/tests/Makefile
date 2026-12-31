# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# make -f PIEqwx/tests/Makefile [KERNEL_DEV=DIR] [O=DIR] [HOSTCC=cc]
#
# Run from the repository's root, as the top-level Makefile's check target
# does. Builds qwx, PIEqwx's glue, net80211 and the family's code for the
# build machine, with a fake chip and platform, and runs test_qwx in
# O/tests. <pie/pci.h> comes from KERNEL_DEV.

include common.mk
.DEFAULT_GOAL := check

HOSTCC ?= cc
T := PIEqwx/tests
FT := PIE80211Family/tests
TO := $(O)/tests
KERNEL_PRIVATE := $(KERNEL_DEV)/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders
QWX_HOST_CFLAGS := -std=gnu11 -O1 -g -fsanitize=address,undefined \
	-fno-sanitize=alignment,shift,nonnull-attribute -fno-sanitize-recover=all \
	-fno-omit-frame-pointer -Wall -Wno-unused-parameter -Wno-sign-compare -Wno-pointer-sign \
	-Wno-unused-but-set-variable -Wno-array-parameter -Wno-unused-variable -Wno-unused-function \
	-Wno-address-of-packed-member -Wno-unused-value -Wno-format -Wno-format-truncation -Wno-restrict \
	-DPIE80211_HOST -D_KERNEL -DIEEE80211_STA_ONLY -DPIE_PORT \
	-iquote PIEqwx/compat -iquote PIEqwx -iquote PIE80211Family/compat -IPIEqwx/compat \
	-I$(HOST_INCLUDE) -I$(FT)/fake -IPIE80211Family/private -IPIE80211Family/include -I$(PATCHED) \
	-I$(PATCHED)/sys -idirafter $(KERNEL_PRIVATE)
QWX_HOST_SRCS := $(addprefix $(PATCHED)/sys/net80211/,$(NET80211_SRCS)) \
	$(addprefix $(PATCHED)/sys/crypto/,$(OCRYPTO_SRCS)) $(PATCHED)/sys/kern/subr_tree.c \
	PIE80211Family/glue/pie80211_mbuf.c PIE80211Family/glue/pie80211_kern.c \
	PIE80211Family/glue/pie80211_nocipher.c PIE80211Family/glue/pie80211_ioctl.c \
	PIE80211Family/glue/pie80211_drv.c $(FT)/host.c \
	$(addprefix $(PATCHED)/sys/,$(QWX_SRCS)) PIEqwx/qwx_pie.c $(T)/test_qwx.c

qobj = $(TO)/qwx-obj/$(basename $(notdir $(1))).o
QWX_HOST_OBJS := $(foreach s,$(QWX_HOST_SRCS),$(call qobj,$(s)))

define qwx_compile
$(call qobj,$(1)): $(1) $(MAKEFILE_LIST) | $(PATCHED)/.stamp $(HOST_INCLUDE)/sys/queue.h
	@mkdir -p $$(dir $$@)
	$(HOSTCC) $(QWX_HOST_CFLAGS) -MMD -MP -c $$< -o $$@
endef
$(foreach s,$(QWX_HOST_SRCS),$(eval $(call qwx_compile,$(s))))
-include $(wildcard $(TO)/qwx-obj/*.d)
$(filter $(PATCHED)/%,$(QWX_HOST_SRCS)): $(PATCHED)/.stamp ;

$(TO)/test_qwx: $(QWX_HOST_OBJS)
	$(HOSTCC) $(QWX_HOST_CFLAGS) $^ -Wl,--wrap=ieee80211_node_lateattach -o $@

check: $(TO)/test_qwx
	$(TO)/test_qwx

.PHONY: check
