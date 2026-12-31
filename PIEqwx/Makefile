# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# make -f PIEqwx/Makefile [KERNEL_DEV=DIR] [O=DIR] [QWX_DEBUG=MASK]
#
# Run from the repository's root, as the top-level Makefile does. Builds
# O/PIEqwx/PIEqwx.kext: OpenBSD's qwx for the QCA6390 on PCI Express, on
# PIE80211Family and the kernel's PCI interface. QWX_DEBUG logs what the mask
# of qwxvar.h's QWX_D_ values says, for development.

include common.mk

QWX_GLUE := PIEqwx/qwx_pie.c PIEqwx/qwx_pie_xnu.c PIEqwx/QWXPCI.cpp
QWX_UPSTREAM := $(addprefix $(PATCHED)/sys/,$(QWX_SRCS))

KEXT := PIEqwx
KEXT_PLIST := PIEqwx/Info.plist
KEXT_OBJ := $(O)/PIEqwx
# H700 has no PCI, so its kernel does not have <pie/pci.h>'s calls.
KEXT_SOCS := sm8250 bcm2711 bcm2712 rk3566
KEXT_LIBDIRS := $(O)/PIE80211Family $(IONETWORKING_KEXT_DIR)
KEXT_SOURCES := $(QWX_UPSTREAM) $(QWX_GLUE)
KEXT_CFLAGS := -iquote $(CURDIR)/PIEqwx/compat -iquote $(CURDIR)/PIEqwx \
	-iquote $(CURDIR)/PIE80211Family/compat -I$(CURDIR)/PIEqwx/compat \
	-I$(CURDIR)/PIE80211Family/private -I$(CURDIR)/PIE80211Family/include -I$(PATCHED) \
	-I$(PATCHED)/sys -include $(KEXT_SDK)/System/Library/Frameworks/Kernel.framework/PrivateHeaders/sys/param.h \
	-D_KERNEL -DIEEE80211_STA_ONLY -DPIE_PORT \
	-fno-strict-aliasing -Wall -Wno-unused-parameter -Wno-sign-compare -Wno-pointer-sign \
	-Wno-unused-but-set-variable -Wno-unused-variable -Wno-unused-function \
	-Wno-address-of-packed-member $(if $(QWX_DEBUG),-DQWX_DEBUG=$(QWX_DEBUG))
KEXT_CXXFLAGS := $(IONETWORKING_CXXFLAGS) -Wall -Werror -Wno-unused-parameter \
	-Wno-inconsistent-missing-override
include $(PIETOOLCHAIN)/toolchain/kernel/kext.mk

$(QWX_UPSTREAM): $(PATCHED)/.stamp ;
$(KEXT_OBJS): | $(SDKDIR)/.stamp $(PATCHED)/.stamp
$(KEXT_OBJ)/qwx_pie_xnu.o: KEXT_CFLAGS := -Wall -Wno-unused-parameter
