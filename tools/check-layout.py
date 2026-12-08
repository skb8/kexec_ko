#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import argparse
from dataclasses import dataclass
from itertools import combinations
from pathlib import Path
import re
import struct
import sys
import tempfile

try:
    import libfdt
except ImportError:
    sys.exit("check-layout requires the Python libfdt bindings (python3-libfdt).")


ALIGNMENT = 2 ** 21
GIB = 2 ** 30
U64_END = 2 ** 64
QUIET_MISSING = (libfdt.NOTFOUND,)
IOMEM_LINE = re.compile(r"\s*([0-9a-f]+)-([0-9a-f]+)\s*:\s*(.+)", re.IGNORECASE)


@dataclass(frozen=True)
class Range:
    start: int
    end: int
    name: str

    def __post_init__(self):
        if not 0 <= self.start < self.end <= U64_END:
            raise ValueError(f"Invalid physical range for {self.name}")

    def overlaps(self, other):
        return self.start < other.end and other.start < self.end


def read_tree(path):
    with path.open("rb") as source:
        data = bytearray(source.read(ALIGNMENT + 1))
    if not 40 <= len(data) <= ALIGNMENT:
        raise ValueError(f"{path}: expected a DTB of at most 2 MiB")
    magic, total_size = struct.unpack_from(">II", data)
    if magic != 0xD00DFEED or total_size != len(data):
        raise ValueError(f"{path}: invalid DTB magic or total size")
    libfdt.check_err(libfdt.fdt_check_full(data, len(data)))
    return libfdt.FdtRo(data)


def read_image(path):
    with path.open("rb") as source:
        header = source.read(64)
    if len(header) != 64 or header[56:60] != b"ARM\x64":
        raise ValueError(f"{path}: expected a raw ARM64 Image")
    text_offset, image_size, flags = struct.unpack_from("<QQQ", header, 8)
    if image_size < 64 or flags & 1:
        raise ValueError(f"{path}: requires a modern little-endian ARM64 Image")
    return text_offset, max(path.stat().st_size, image_size), flags


def prop(tree, node, name):
    value = tree.getprop(node, name, quiet=QUIET_MISSING)
    return None if value == -libfdt.NOTFOUND else value


def children(tree, node):
    child = tree.first_subnode(node, quiet=QUIET_MISSING)
    while child >= 0:
        yield child
        child = tree.next_subnode(child, quiet=QUIET_MISSING)


def enabled(tree, node):
    status = prop(tree, node, "status")
    return status is None or status.as_str() in ("okay", "ok")


def cells(tree, parent, name, default):
    value = prop(tree, parent, name)
    if value is None:
        return default
    if len(value) != 4:
        raise ValueError(f"Invalid {name}")
    count = int.from_bytes(value, "big")
    if count not in (1, 2):
        raise ValueError(f"Unsupported {name} value {count}")
    return count


def reg_ranges(tree, parent, reg, label):
    address_bytes = 4 * cells(tree, parent, "#address-cells", 2)
    size_bytes = 4 * cells(tree, parent, "#size-cells", 1)
    stride = address_bytes + size_bytes
    if len(reg) % stride:
        raise ValueError(f"Malformed reg in {label}")
    for index in range(0, len(reg), stride):
        split = index + address_bytes
        start = int.from_bytes(reg[index:split], "big")
        size = int.from_bytes(reg[split:index + stride], "big")
        if size:
            yield Range(start, start + size, label)


def fdt_memory(tree):
    ram, reserved, unresolved = [], [], []
    for node in children(tree, 0):
        kind = prop(tree, node, "device_type")
        if kind is not None and kind.as_str() == "memory" and enabled(tree, node):
            reg = prop(tree, node, "reg")
            if reg is not None:
                ram.extend(reg_ranges(tree, 0, reg, "/" + tree.get_name(node)))
    for index in range(tree.num_mem_rsv()):
        address, size = tree.get_mem_rsv(index)
        if size:
            reserved.append(Range(address, address + size, "FDT memreserve"))
    root = tree.path_offset("/reserved-memory", quiet=QUIET_MISSING)
    if root >= 0:
        if prop(tree, root, "ranges"):
            raise ValueError("Translated /reserved-memory ranges are unsupported")
        for node in children(tree, root):
            if not enabled(tree, node):
                continue
            label = "/reserved-memory/" + tree.get_name(node)
            reg = prop(tree, node, "reg")
            if reg:
                reserved.extend(reg_ranges(tree, root, reg, label))
            elif prop(tree, node, "size") is not None:
                allowed = prop(tree, node, "alloc-ranges")
                possible = list(reg_ranges(tree, root, allowed, label)) if allowed else []
                unresolved.append((label, possible))
    if not ram:
        raise ValueError("Live FDT provides no usable /memory ranges")
    return ram, reserved, unresolved


def read_iomem(path):
    ram, excluded = [], []
    for line in path.read_text().splitlines():
        entry = IOMEM_LINE.fullmatch(line)
        if not entry:
            raise ValueError(f"{path}: malformed /proc/iomem entry")
        start, end, name = entry.groups()
        span = Range(int(start, 16), int(end, 16) + 1, name)
        (ram if name == "System RAM" else excluded).append(span)
    if not any(span.end > 1 for span in ram):
        raise ValueError("/proc/iomem does not expose physical System RAM ranges")
    return ram, excluded


def read_reservations(path):
    entries = {}
    if path is None:
        return entries
    for line in path.read_text().splitlines():
        fields = line.split()
        if len(fields) != 3 or not fields[0].startswith("/reserved-memory/"):
            raise ValueError(f"{path}: malformed reservation line")
        name, base, size = fields
        if name in entries:
            raise ValueError(f"{path}: repeated reservation {name}")
        start = int(base, 0)
        entries[name] = Range(start, start + int(size, 0), name)
    return entries


def covered(span, ranges):
    cursor = span.start
    for region in sorted(ranges, key=lambda item: item.start):
        if region.end <= cursor:
            continue
        if region.start > cursor:
            break
        cursor = region.end
        if cursor >= span.end:
            return True
    return False


def chosen_initrd_matches(tree, initrd):
    chosen = tree.path_offset("/chosen", quiet=QUIET_MISSING)
    start = prop(tree, chosen, "linux,initrd-start") if chosen >= 0 else None
    end = prop(tree, chosen, "linux,initrd-end") if chosen >= 0 else None
    if initrd is None:
        return start is None and end is None
    return (start is not None and end is not None
            and len(start) in (4, 8) and len(end) in (4, 8)
            and int.from_bytes(start, "big") == initrd.start
            and int.from_bytes(end, "big") == initrd.end)


def prepare_child(source, initrd):
    tree = libfdt.Fdt(source.as_bytearray())
    tree.resize(min(ALIGNMENT, tree.totalsize() + 256))
    chosen = tree.path_offset("/chosen", quiet=QUIET_MISSING)
    if initrd is not None:
        if initrd.end == U64_END:
            raise ValueError("Initrd end must fit a 64-bit FDT cell pair")
        if chosen < 0:
            chosen = tree.add_subnode(0, "chosen")
        tree.setprop_u64(chosen, "linux,initrd-start", initrd.start)
        tree.setprop_u64(chosen, "linux,initrd-end", initrd.end)
    elif chosen >= 0:
        for name in ("linux,initrd-start", "linux,initrd-end"):
            tree.delprop(chosen, name, quiet=QUIET_MISSING)
    if chosen >= 0:
        for name in ("kaslr-seed", "rng-seed"):
            tree.delprop(chosen, name, quiet=QUIET_MISSING)
    tree.pack()
    return tree


def inspect_layout(args):
    live = read_tree(args.live_fdt)
    child = read_tree(args.dtb)
    dt_ram, reserved, live_dynamic = fdt_memory(live)
    os_ram, excluded = read_iomem(args.iomem)
    observed = read_reservations(args.reservations)
    unresolved = []
    for name, possible in live_dynamic:
        actual = observed.get(name)
        if actual is None:
            unresolved.append((name, possible))
        elif possible and not covered(actual, possible):
            raise ValueError(f"Reported reservation {name} is outside its FDT alloc-ranges")
    reserved.extend(observed.values())
    offset, image_bytes, flags = read_image(args.image)
    image = Range(args.image_at, args.image_at + image_bytes, "Image")
    initrd = None
    if args.initrd is not None:
        initrd = Range(args.initrd_at, args.initrd_at + args.initrd.stat().st_size, "initrd")
    if args.prepared_dtb is not None:
        child = prepare_child(child, initrd)
    child_ram, child_reserved, child_dynamic = fdt_memory(child)
    reserved += child_reserved
    unresolved.extend(entry for entry in child_dynamic if entry not in live_dynamic)
    dtb = Range(args.dtb_at, args.dtb_at + child.totalsize(), "DTB")
    segments = [image, dtb]
    errors = []
    pending = []

    if image.start < offset or (image.start - offset) % ALIGNMENT:
        errors.append("Image base minus text_offset must be 2 MiB aligned")
    if not flags & 8:
        pending.append("Image requires the legacy low-memory placement check")
    if dtb.start % 8:
        errors.append("DTB must be 8-byte aligned")
    dtb_blocks = Range(dtb.start // ALIGNMENT * ALIGNMENT,
                       (dtb.end + ALIGNMENT - 1) // ALIGNMENT * ALIGNMENT,
                       "DTB mapping")
    if not covered(dtb_blocks, dt_ram) or not covered(dtb_blocks, os_ram):
        errors.append("DTB mapping blocks cross outside System RAM")
    for span in reserved + excluded:
        if dtb_blocks.overlaps(span):
            errors.append(f"DTB mapping blocks intersect {span.name}")
    if initrd is not None:
        segments.append(initrd)
        window_start = min(image.start, initrd.start) // GIB * GIB
        if max(image.end, initrd.end) - window_start > 32 * GIB:
            errors.append("Image and initrd do not fit in one 1 GiB aligned, 32 GiB window")
    for left, right in combinations(segments, 2):
        if left.overlaps(right):
            errors.append(f"{left.name} overlaps {right.name}")
    for segment in segments:
        if not covered(segment, dt_ram) or not covered(segment, os_ram):
            errors.append(f"{segment.name} falls outside live System RAM")
        if not covered(segment, child_ram):
            errors.append(f"{segment.name} falls outside the child DTB RAM ranges")
        for region in reserved + excluded:
            if region.overlaps(segment):
                errors.append(f"{segment.name} intersects {region.name}")
    dynamic_overlap = {
        name for name, possible in unresolved
        if not possible or any(segment.overlaps(region)
                               for segment in segments + [dtb_blocks] for region in possible)
    }
    if dynamic_overlap:
        pending.append(f"{len(dynamic_overlap)} dynamic /reserved-memory nodes could intersect the plan")
    if not chosen_initrd_matches(child, initrd):
        pending.append("Child DTB /chosen initrd properties need updating")
    return errors, pending, child


def main():
    parser = argparse.ArgumentParser(description="Check ARM64 placement against a live RAM snapshot")
    for key in ("image", "dtb", "live-fdt", "iomem"):
        parser.add_argument("--" + key, type=Path, required=True)
    for key in ("image-at", "dtb-at"):
        parser.add_argument("--" + key, type=lambda s: int(s, 0), required=True)
    parser.add_argument("--initrd", type=Path)
    parser.add_argument("--initrd-at", type=lambda s: int(s, 0))
    parser.add_argument("--reservations", type=Path, help="runtime ranges from kexec-ko reservations")
    parser.add_argument("--prepared-dtb", type=Path, help="write a new DTB with updated /chosen")
    args = parser.parse_args()
    if (args.initrd is None) != (args.initrd_at is None):
        parser.error("--initrd and --initrd-at must be supplied together")

    try:
        errors, pending, child = inspect_layout(args)
        if args.prepared_dtb is not None and not errors:
            with tempfile.NamedTemporaryFile(dir=args.prepared_dtb.parent) as output:
                output.write(child.as_bytearray()[:child.totalsize()])
                output.flush()
                args.prepared_dtb.hardlink_to(output.name)
            print(f"Prepared DTB: {args.prepared_dtb}")
    except (OSError, ValueError, libfdt.FdtException) as error:
        print(f"check-layout: {error}", file=sys.stderr)
        return 1
    for issue in dict.fromkeys(errors):
        print(f"Rejected: {issue}")
    if errors:
        return 1
    for issue in pending:
        print(f"Unresolved: {issue}")
    print("Static placement checks passed. Runtime memory ownership requires a separate check.")
    return 2 if pending else 0


if __name__ == "__main__":
    sys.exit(main())
