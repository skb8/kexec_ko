# SPDX-License-Identifier: GPL-2.0-only
KDIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= arm64
LLVM ?= 1
HOSTCC ?= cc
HOSTCFLAGS ?= -O2 -Wall -Wextra -Werror

ifeq ($(VIVO_VERMAGIC),1)
override CFLAGS_MODULE += -include $(CURDIR)/include/kexec_ko_vivo_vermagic.h
endif

.PHONY: all module tools clean

all: module tools

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) LLVM=$(LLVM) \
		CFLAGS_MODULE="$(CFLAGS_MODULE)" modules

tools: tools/kexec-ko

tools/kexec-ko: tools/kexec-ko.c include/kexec_ko_ioctl.h
	$(HOSTCC) $(HOSTCFLAGS) -Iinclude -o $@ $< $(HOSTLDFLAGS)

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) LLVM=$(LLVM) clean
	$(RM) tools/kexec-ko
