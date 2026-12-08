#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
test_dir=$(mktemp -d)
trap 'rm -f -- "$test_dir/boot.o" "$test_dir/handoff.o" "$test_dir/boot.elf"; rmdir -- "$test_dir"' EXIT

"${CLANG:-clang}" --target=aarch64-none-elf -I "$repo_dir/include" \
	-c "$repo_dir/tests/el1-boot.S" -o "$test_dir/boot.o"
"${CLANG:-clang}" --target=aarch64-none-elf -I "$repo_dir/include" \
	-c "$repo_dir/el1-handoff.S" -o "$test_dir/handoff.o"
"${LLD:-ld.lld}" -T "$repo_dir/tests/el1-boot.lds" -o "$test_dir/boot.elf" \
	"$test_dir/boot.o" "$test_dir/handoff.o"
timeout 20s "${QEMU:-qemu-system-aarch64}" "$@" \
	-M virt,gic-version=3,virtualization=off -cpu cortex-a72 -m 256M \
	-nographic -nodefaults -serial none -monitor none \
	-semihosting-config enable=on,target=native -kernel "$test_dir/boot.elf"
