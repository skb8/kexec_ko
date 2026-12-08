/* SPDX-License-Identifier: GPL-2.0-only */
#include "kexec_ko_el1.h"

#define RAM_BASE 0x40000000
#define ALIAS_BASE 0xffffff8000000000
/* 4 KiB, 39-bit TTBR0 and TTBR1, inner shareable WBWA, 40-bit PA. */
#define TEST_TCR (25 | (25 << 16) | (1 << 8) | (1 << 10) | (3 << 12) | \
		  (1 << 24) | (1 << 26) | (3 << 28) | (2 << 30) | (2 << 32))

	.section .text.boot, "ax"
	.global _start
_start:
	mrs	x0, CurrentEL
	cmp	x0, #4
	b.ne	fail

	/* Map the same RAM block through both translation bases for setup. */
	adr	x0, boot_root
	ldr	x1, =(RAM_BASE | 0x701)
	str	x1, [x0, #8]
	msr	ttbr0_el1, x0
	msr	ttbr1_el1, x0

	adr	x3, control
	adr	x0, kexec_ko_el1_stub
	adr	x1, kexec_ko_el1_stub_end
	mov	x4, x3
copy_stub:
	ldr	w5, [x0], #4
	str	w5, [x4], #4
	cmp	x0, x1
	b.lo	copy_stub

	adr	x2, idmap_root
	adr	x4, idmap_l2
	orr	x5, x4, #KEXEC_KO_EL1_TABLE
	ubfx	x6, x3, #KEXEC_KO_EL1_L1_SHIFT, #9
	str	x5, [x2, x6, lsl #3]
	adr	x5, idmap_l3
	orr	x6, x5, #KEXEC_KO_EL1_TABLE
	ubfx	x7, x3, #KEXEC_KO_EL1_L2_SHIFT, #9
	str	x6, [x4, x7, lsl #3]
	ldr	x6, =KEXEC_KO_EL1_CODE
	orr	x6, x3, x6
	ubfx	x7, x3, #KEXEC_KO_EL1_PAGE_SHIFT, #9
	str	x6, [x5, x7, lsl #3]

	mov	x0, #0xff
	msr	mair_el1, x0
	ldr	x0, =TEST_TCR
	msr	tcr_el1, x0
	dsb	sy
	isb
	mrs	x0, sctlr_el1
	orr	x0, x0, #1
	orr	x0, x0, #4
	orr	x0, x0, #0x1000
	msr	sctlr_el1, x0
	isb

	/* The ID map pages, empty root and control page form one range. */
	adr	x0, idmap_root
	mov	x1, #(5 << KEXEC_KO_EL1_PAGE_SHIFT)
	mrs	x2, ctr_el0
	ubfx	x2, x2, #16, #4
	mov	x3, #4
	lsl	x2, x3, x2
	bl	kexec_ko_clean_poc

#ifdef STAGE2_IMAGE_PA
	ldr	x0, =STAGE2_IMAGE_PA
	ldr	x1, =STAGE2_DTB_PA
#else
	adr	x0, image_entry
	adr	x1, dtb
#endif
	adr	x2, idmap_root
	adr	x3, control
	adr	x4, empty_root
	adr	x5, kexec_ko_el1_switch
	orr	x5, x5, #ALIAS_BASE
	msr	daifclr, #0xf
	br	x5

image_entry:
	orr	x8, x1, x2
	orr	x8, x8, x3
	cbnz	x8, fail
	adr	x8, dtb
	cmp	x0, x8
	b.ne	fail
	ldr	w9, [x0]
	rev	w9, w9
	ldr	w10, =0xd00dfeed
	cmp	w9, w10
	b.ne	fail
	mrs	x8, CurrentEL
	cmp	x8, #4
	b.ne	fail
	mrs	x8, sctlr_el1
	ldr	x9, =0x1005
	tst	x8, x9
	b.ne	fail
	mrs	x8, daif
	cmp	x8, #0x3c0
	b.ne	fail
	mrs	x8, ttbr0_el1
	adr	x9, idmap_root
	cmp	x8, x9
	b.ne	fail
	adr	x1, success_msg
	mov	x0, #4			/* SYS_WRITE0 */
	hlt	#0xf000
	adr	x1, success_exit
	b	exit

fail:
	adr	x1, failure_msg
	mov	x0, #4
	hlt	#0xf000
	adr	x1, failure_exit
exit:
	mov	x0, #0x20		/* SYS_EXIT_EXTENDED */
	hlt	#0xf000
	b	.
	.ltorg

	.section .rodata, "a"
	.balign 8
dtb:
	.byte	0xd0, 0x0d, 0xfe, 0xed
	.balign 8
success_exit:
	.quad	0x20026, 0
failure_exit:
	.quad	0x20026, 1
success_msg:
	.asciz	"EL1 handoff verified: MMU/caches off, DAIF masked, DTB ABI intact\n"
failure_msg:
	.asciz	"EL1 handoff verification failed\n"

	.section .bss, "aw", %nobits
	.balign (1 << KEXEC_KO_EL1_PAGE_SHIFT)
boot_root:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
idmap_root:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
idmap_l2:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
idmap_l3:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
empty_root:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
control:
	.skip (1 << KEXEC_KO_EL1_PAGE_SHIFT)
