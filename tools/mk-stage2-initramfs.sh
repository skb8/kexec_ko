#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
	echo "Usage: $0 AARCH64-STATIC-BUSYBOX OUTPUT.cpio.gz [MODULE-DIRECTORY]" >&2
	exit 2
fi

busybox=$(realpath "$1")
output=$(realpath -m "$2")
if ! LC_ALL=C readelf -h "$busybox" | grep -q 'Machine:.*AArch64' ||
	LC_ALL=C readelf -lW "$busybox" | grep -q INTERP; then
	echo "BusyBox must be a static AArch64 executable" >&2
	exit 1
fi
repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
staging=$(mktemp -d)
archive=$(mktemp "$(dirname -- "$output")/.stage2.XXXXXX")
trap 'rm -rf -- "$staging"; rm -f -- "$archive"' EXIT

mkdir -p "$staging/bin" "$staging/dev" "$staging/etc" "$staging/proc" "$staging/run" "$staging/sys"
install -m 0755 "$busybox" "$staging/bin/busybox"
install -m 0755 "$repo_dir/tools/stage2/init" "$staging/init"

if [ "$#" -eq 3 ]; then
	modules=$(realpath "$3")
	mkdir -p "$staging/lib/modules"
	while IFS= read -r name; do
		case "$name" in
			'') continue ;;
			*[!a-zA-Z0-9._-]*|.*) echo "Invalid module basename: $name" >&2; exit 1 ;;
			*.ko) install -m 0644 "$modules/$name" "$staging/lib/modules/$name" ;;
			*) echo "Expected a .ko basename: $name" >&2; exit 1 ;;
		esac
	done < "$modules/modules.load"
	install -m 0644 "$modules/modules.load" "$staging/etc/modules.load"
fi

set -- init bin dev etc proc run sys
if [ -d "$staging/lib" ]; then set -- "$@" lib; fi
bsdtar --format=newc -C "$staging" -cf "$staging/initramfs.cpio" "$@"
gzip -n -c "$staging/initramfs.cpio" > "$archive"
mv -- "$archive" "$output"
