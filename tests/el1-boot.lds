/* SPDX-License-Identifier: GPL-2.0-only */
ENTRY(_start)
SECTIONS
{
	. = 0x40080000;
	.text : { *(.text.boot) *(.text*) }
	.rodata : { *(.rodata*) }
	.bss (NOLOAD) : { *(.bss*) }
}
