#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

if [ "$#" -lt 2 ]; then
	echo "Usage: $0 KDIR ARM64-IMAGE [QEMU OPTIONS...]" >&2
	exit 2
fi

kernel_dir=$(realpath "$1")
kernel_image=$(realpath "$2")
shift 2
repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
test_dir=$(mktemp -d)
trap 'rm -rf -- "$test_dir"' EXIT

mkdir -p "$test_dir/module" "$test_dir/root/dev"
cp "$repo_dir/restart.c" "$repo_dir/psci.c" "$repo_dir/tests/restart-kmod.c" "$test_dir/module/"
cat > "$test_dir/module/Kbuild" <<EOF
obj-m += restart-test.o
restart-test-y := restart-kmod.o restart.o psci.o
ccflags-y += -I$repo_dir/include
EOF
make -C "$kernel_dir" M="$test_dir/module" ARCH=arm64 modules
cp "$test_dir/module/restart-test.ko" "$test_dir/root/"
"${GUEST_CC:-cc}" -O2 -Wall -Wextra -Werror -static -I "$repo_dir/include" \
	"$repo_dir/tests/restart-init.c" -o "$test_dir/root/init"
bsdtar --format=newc -C "$test_dir/root" -cf "$test_dir/initramfs.cpio" init restart-test.ko dev

for scenario in tagged untagged disarmed blocked; do
	log="$test_dir/$scenario.log"
	if ! timeout "${QEMU_TIMEOUT:-60s}" "${QEMU:-qemu-system-aarch64}" "$@" \
		-accel tcg,thread=single -M virt,gic-version=3,virtualization=off \
		-cpu cortex-a72 -smp 4 -m 768M \
		-nographic -nodefaults -serial stdio -monitor none -no-reboot \
		-kernel "$kernel_image" -initrd "$test_dir/initramfs.cpio" \
		-append "console=ttyAMA0 earlycon=pl011,mmio32,0x9000000 rdinit=/init loglevel=7 -- $scenario" \
		> "$log" 2>&1; then
		cat "$log"
		exit 1
	fi
	reset_sequence=$(sed -nE 's/^.*(restart-test: (device shutdown|fallback reset)|kexec_ko: rehearsal[^[:cntrl:]]*).*$/\1/p' "$log")
	case "$scenario" in
	tagged)
		expected='kexec_ko: rehearsal accepted
restart-test: device shutdown
kexec_ko: rehearsal reached restart-prepare after device shutdown
kexec_ko: rehearsal PSCI confirmed all secondary CPUs off
kexec_ko: rehearsal reached restart with prepare result 0, continuing reset
restart-test: fallback reset'
		;;
	blocked)
		expected='kexec_ko: rehearsal accepted
restart-test: device shutdown
kexec_ko: rehearsal reached restart-prepare after device shutdown
kexec_ko: rehearsal CPU shutdown failed: -16
kexec_ko: rehearsal reached restart with prepare result -16, continuing reset
restart-test: fallback reset'
		;;
	*)
		expected='restart-test: device shutdown
restart-test: fallback reset'
		;;
	esac
	if [ "$reset_sequence" != "$expected" ]; then
		cat "$log"
		exit 1
	fi
	printf '%s reboot verified\n%s\n' "$scenario" "$reset_sequence"
done
