/* SPDX-License-Identifier: GPL-2.0-only */
#include "kexec_ko_el1.h"

	.section .text.kexec_ko_el1_switch, "ax", %progbits
	.balign 16
	.global kexec_ko_el1_switch
	.type kexec_ko_el1_switch, %function
/*
 * x0: Image PA, x1: FDT PA, x2: idmap TTBR0, x3: control PA, x4: empty TTBR0.
 * Caller runs in TTBR1 at EL1 with a 4 KiB, 39-bit TTBR0 walk enabled.
 * The caller quiesces DMA and secondary CPUs and synchronizes the caches.
 */
kexec_ko_el1_switch:
	msr	daifset, #0xf
	dsb	nshst
	msr	ttbr0_el1, x4
	isb
	tlbi	vmalle1
	dsb	nsh
	isb
	msr	ttbr0_el1, x2
	isb
	br	x3
	.size kexec_ko_el1_switch, . - kexec_ko_el1_switch

	.section .rodata.kexec_ko_el1_stub, "a", %progbits
	.balign 16
	.global kexec_ko_el1_stub
	.global kexec_ko_el1_stub_end
/* Copied to the one executable identity-mapped page before handoff. */
kexec_ko_el1_stub:
	mov	x8, x0
	mov	x0, x1
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	movz	x9, #(KEXEC_KO_EL1_SCTLR_OFF & 0xffff)
	movk	x9, #(KEXEC_KO_EL1_SCTLR_OFF >> 16), lsl #16
	dsb	sy
	isb				/* QCOM Falkor E1041 */
	msr	sctlr_el1, x9
	isb
	br	x8
kexec_ko_el1_stub_end:
