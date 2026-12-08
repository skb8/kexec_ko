/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KEXEC_KO_EL1_H
#define KEXEC_KO_EL1_H

/* ARM64 4 KiB granule, 39-bit TTBR0, Normal WB at MAIR index zero. */
#define KEXEC_KO_EL1_PAGE_SHIFT 12
#define KEXEC_KO_EL1_L2_SHIFT 21
#define KEXEC_KO_EL1_L1_SHIFT 30
#define KEXEC_KO_EL1_VA_BITS 39
#define KEXEC_KO_EL1_INDEX_MASK 511

#define KEXEC_KO_EL1_TABLE 3
/* Read-only at EL1, inner shareable, access flag set and EL0 execute-never. */
#define KEXEC_KO_EL1_CODE 0x0040000000000783
/* INIT_SCTLR_EL1_MMU_OFF for a little-endian ARM64 Image. */
#define KEXEC_KO_EL1_SCTLR_OFF 0x30500800

#endif
