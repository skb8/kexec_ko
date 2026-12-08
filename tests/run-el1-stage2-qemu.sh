#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

if [ "$#" -lt 2 ]; then
	echo "Usage: $0 ARM64-IMAGE STAGE2.cpio.gz [QEMU OPTIONS...]" >&2
	exit 2
fi

kernel=$(realpath "$1")
initramfs=$(realpath "$2")
shift 2
repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
test_dir=$(mktemp -d)
trap 'rm -rf -- "$test_dir"' EXIT

qemu=${QEMU:-qemu-system-aarch64}
dtb=0x43000000
image_base=0x44000000
initrd=0x4a000000
if [ "$(od -An -tx1 -j56 -N4 "$kernel" | tr -d ' \n')" != 41524d64 ]; then
	echo "Expected an uncompressed ARM64 Image" >&2
	exit 1
fi
offset=$(od -An -tu8 -j8 -N8 --endian=little "$kernel")
image_size=$(od -An -tu8 -j16 -N8 --endian=little "$kernel")
if [ "$offset" -ge "$((initrd - image_base))" ] ||
	[ "$image_size" -lt "$(wc -c < "$kernel")" ] ||
	[ "$image_size" -gt "$((initrd - image_base - offset))" ] ||
	[ "$(wc -c < "$initramfs")" -gt "$((0x70000000 - initrd))" ]; then
	echo "The Image or initramfs exceeds the available QEMU test range" >&2
	exit 1
fi
image=$(printf '0x%x' "$((image_base + offset))")
initrd_end=$(printf '%x' "$((initrd + $(wc -c < "$initramfs")))")

"$qemu" "$@" -M "virt,gic-version=3,virtualization=off,dumpdtb=$test_dir/virt.dtb" \
	-cpu cortex-a72 -smp 1 -m 768M -nodefaults -display none
fdtput -t s "$test_dir/virt.dtb" /chosen bootargs \
	"console=ttyAMA0 earlycon=pl011,mmio32,0x9000000 rdinit=/init loglevel=7 nokaslr"
fdtput -t x "$test_dir/virt.dtb" /chosen linux,initrd-start 0 "${initrd#0x}"
fdtput -t x "$test_dir/virt.dtb" /chosen linux,initrd-end 0 "$initrd_end"

"${CLANG:-clang}" --target=aarch64-none-elf -I "$repo_dir/include" \
	-DSTAGE2_IMAGE_PA="$image" -DSTAGE2_DTB_PA="$dtb" \
	-c "$repo_dir/tests/el1-boot.S" -o "$test_dir/boot.o"
"${CLANG:-clang}" --target=aarch64-none-elf -I "$repo_dir/include" \
	-c "$repo_dir/el1-handoff.S" -o "$test_dir/handoff.o"
"${LLD:-ld.lld}" -T "$repo_dir/tests/el1-boot.lds" -o "$test_dir/boot.elf" \
	"$test_dir/boot.o" "$test_dir/handoff.o"

status=0
timeout "${QEMU_TIMEOUT:-12s}" "$qemu" "$@" \
	-accel tcg,thread=single -M virt,gic-version=3,virtualization=off \
	-cpu cortex-a72 -smp 1 -m 768M -nographic -nodefaults -serial stdio -monitor none -no-reboot \
	-kernel "$test_dir/boot.elf" \
	-device "loader,file=$test_dir/virt.dtb,addr=$dtb,force-raw=on" \
	-device "loader,file=$kernel,addr=$image,force-raw=on" \
	-device "loader,file=$initramfs,addr=$initrd,force-raw=on" \
	> "$test_dir/guest.log" 2>&1 || status=$?
if { [ "$status" -ne 0 ] && [ "$status" -ne 124 ]; } ||
	! grep -q 'KEXEC_STAGE2_INIT kernel=.* pid=1' "$test_dir/guest.log"; then
	tail -100 "$test_dir/guest.log"
	exit 1
fi
grep -E 'Linux version |Run /init|KEXEC_STAGE2_(INIT|MODULES|MODULE_FAILED|USB_)' "$test_dir/guest.log"
