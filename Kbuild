# SPDX-License-Identifier: GPL-2.0-only
obj-m += kexec_ko.o
kexec_ko-y := core.o prepare.o fdt-local.o el1-plan.o el1-handoff.o psci.o restart.o
ccflags-y += -I$(src)/include -I$(srctree)/scripts/dtc/libfdt
asflags-y += -I$(src)/include
