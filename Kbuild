# SPDX-License-Identifier: GPL-2.0-only
obj-m += kexec_ko.o
kexec_ko-y := core.o prepare.o fdt-local.o
ccflags-y += -I$(src)/include -I$(srctree)/scripts/dtc/libfdt
