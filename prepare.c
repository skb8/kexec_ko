// SPDX-License-Identifier: GPL-2.0-only
#include <linux/crc32.h>
#include <linux/highmem.h>
#include <linux/ioport.h>
#include <linux/libfdt.h>
#include <linux/memory.h>
#include <linux/memory_hotplug.h>
#include <linux/mm.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/image.h>

#include "kexec_ko_internal.h"

#define KEXEC_KO_BASE_ALIGN SZ_2M
#define KEXEC_KO_DTB_SPACE SZ_2M
#define KEXEC_KO_ALLOC_TRIES 4

static int complete_ram_range(struct resource *resource, void *arg)
{
	const struct resource *wanted = arg;

	return resource->start == wanted->start && resource->end == wanted->end;
}

static bool overlaps_live_reservation(phys_addr_t start, phys_addr_t end)
{
	struct device_node *root, *node;
	bool found = false;

	root = of_find_node_by_path("/reserved-memory");
	if (!root)
		return false;
	for_each_available_child_of_node(root, node) {
		const struct reserved_mem *entry = of_reserved_mem_lookup(node);

		if (entry && entry->size && entry->base < end &&
		    (start <= entry->base || start - entry->base < entry->size)) {
			found = true;
			of_node_put(node);
			break;
		}
	}
	of_node_put(root);
	return found;
}

static bool eligible_pages(phys_addr_t base, size_t bytes, unsigned long anchor_pfn)
{
	unsigned long start = PHYS_PFN(base), end = start + (bytes >> PAGE_SHIFT);
	struct resource wanted = { .start = base, .end = base + bytes - 1 };
	struct zone *zone = page_zone(pfn_to_page(anchor_pfn));
	unsigned long pfn;

	if (start <= anchor_pfn && anchor_pfn < end)
		return false;
	if (walk_iomem_res_desc(IORES_DESC_NONE, IORESOURCE_SYSTEM_RAM | IORESOURCE_BUSY,
				wanted.start, wanted.end, &wanted, complete_ram_range) != 1)
		return false;
	if (overlaps_live_reservation(base, base + bytes))
		return false;

	for (pfn = start; pfn < end; pfn++) {
		struct page *page;

		if (!pfn_is_map_memory(pfn))
			return false;
		page = pfn_to_online_page(pfn);
		if (!page || page_zone(page) != zone || is_zone_device_page(page) ||
		    PageReserved(page) || PageHuge(page) ||
		    get_pageblock_migratetype(page) != MIGRATE_MOVABLE)
			return false;
		if (!(pfn & 255))
			cond_resched();
	}
	return true;
}

static int reserve_physical(struct kexec_ko_physical_info *physical)
{
	const gfp_t gfp = GFP_NOIO | __GFP_NORETRY | __GFP_NOWARN;
	unsigned long block_size = memory_block_size_bytes();
	unsigned long anchor_pfn;
	struct page *anchor;
	phys_addr_t block, base;
	unsigned int attempts = 0;
	int ret = -ENOSPC;

	if (!is_power_of_2(block_size) || physical->bytes > block_size)
		return -ENOSPC;

	/* An unmovable, allocator-owned page prevents offlining its memory block. */
	anchor = alloc_page(gfp);
	if (!anchor)
		return -ENOMEM;
	anchor_pfn = page_to_pfn(anchor);
	block = ALIGN_DOWN(PFN_PHYS(anchor_pfn), block_size);
	for (base = ALIGN(block, KEXEC_KO_BASE_ALIGN);
	     base - block <= block_size - physical->bytes;
	     base += KEXEC_KO_BASE_ALIGN) {
		unsigned long start = PHYS_PFN(base);

		if (!eligible_pages(base, physical->bytes, anchor_pfn))
			continue;
		ret = alloc_contig_range(start, start + (physical->bytes >> PAGE_SHIFT),
					 MIGRATE_MOVABLE, gfp);
		if (!ret) {
			physical->base = base;
			break;
		}
		if (ret != -EBUSY || ++attempts == KEXEC_KO_ALLOC_TRIES)
			break;
	}
	__free_page(anchor);
	return ret;
}

static int update_dtb(const struct staged_bundle *bundle,
		      struct kexec_ko_physical_info *physical, void *dtb)
{
	static const char * const stale_props[] = {
		"linux,initrd-start", "linux,initrd-end", "kaslr-seed", "rng-seed",
	};
	int chosen, ret;
	size_t i;

	ret = fdt_open_into(bundle->dtb, dtb, KEXEC_KO_DTB_SPACE);
	if (ret)
		return ret == -FDT_ERR_NOSPACE ? -ENOSPC : -ENOEXEC;
	chosen = fdt_path_offset(dtb, "/chosen");
	if (chosen == -FDT_ERR_NOTFOUND && bundle->initrd)
		chosen = fdt_add_subnode(dtb, 0, "chosen");
	if (chosen < 0 && chosen != -FDT_ERR_NOTFOUND)
		return chosen == -FDT_ERR_NOSPACE ? -ENOSPC : -ENOEXEC;
	if (chosen >= 0) {
		for (i = 0; i < ARRAY_SIZE(stale_props); i++) {
			ret = fdt_delprop(dtb, chosen, stale_props[i]);
			if (ret && ret != -FDT_ERR_NOTFOUND)
				return -ENOEXEC;
		}
	}
	if (bundle->initrd) {
		ret = fdt_setprop_u64(dtb, chosen, "linux,initrd-start", physical->initrd_at);
		if (!ret)
			ret = fdt_setprop_u64(dtb, chosen, "linux,initrd-end",
					physical->initrd_at + bundle->info.initrd_size);
		if (ret)
			return ret == -FDT_ERR_NOSPACE ? -ENOSPC : -ENOEXEC;
	}
	if (fdt_pack(dtb))
		return -ENOEXEC;
	physical->dtb_size = fdt_totalsize(dtb);
	return 0;
}

static u32 write_physical(phys_addr_t destination, const void *source, size_t size)
{
	const u8 *input = source;
	u32 crc = ~0U;

	while (size) {
		struct page *page = pfn_to_page(PHYS_PFN(destination));
		size_t offset = offset_in_page(destination);
		size_t chunk = min(size, PAGE_SIZE - offset);
		u8 *mapping = kmap_local_page(page);

		memcpy(mapping + offset, input, chunk);
		crc = crc32_le(crc, mapping + offset, chunk);
		kunmap_local(mapping);
		flush_dcache_page(page);
		input += chunk;
		destination += chunk;
		size -= chunk;
	}
	return crc ^ ~0U;
}

static int populate_physical(const struct staged_bundle *bundle,
			     struct kexec_ko_physical_info *physical)
{
	unsigned long pfn, end = PHYS_PFN(physical->base + physical->bytes);
	void *dtb;
	int ret;

	dtb = vmalloc(KEXEC_KO_DTB_SPACE);
	if (!dtb)
		return -ENOMEM;
	ret = update_dtb(bundle, physical, dtb);
	if (ret)
		goto out;
	for (pfn = PHYS_PFN(physical->base); pfn < end; pfn++)
		clear_highpage(pfn_to_page(pfn));
	physical->image_crc32 = write_physical(physical->image_at, bundle->image,
					       bundle->info.image.file_size);
	physical->dtb_crc32 = write_physical(physical->dtb_at, dtb, physical->dtb_size);
	if (bundle->initrd)
		physical->initrd_crc32 = write_physical(physical->initrd_at, bundle->initrd,
							bundle->info.initrd_size);
out:
	vfree(dtb);
	return ret;
}

int kexec_ko_prepare_bundle(struct staged_bundle *bundle)
{
	struct kexec_ko_physical_info physical = { 0 };
	u64 image_end, dtb_offset, initrd_offset;
	int ret;

	if (bundle->physical.bytes)
		return 0;
	if (!bundle->dtb)
		return -EINVAL;
	if (!arm64_image_flag_field(bundle->image_flags, ARM64_IMAGE_FLAG_PHYS_BASE))
		return -EOPNOTSUPP;
	if (!IS_ALIGNED(bundle->text_offset, PAGE_SIZE) || bundle->text_offset > SZ_128M)
		return -EINVAL;

	image_end = bundle->text_offset + bundle->info.image.required_bytes;
	dtb_offset = ALIGN(image_end, KEXEC_KO_BASE_ALIGN);
	initrd_offset = dtb_offset + KEXEC_KO_DTB_SPACE;
	physical.bytes = PAGE_ALIGN(initrd_offset + bundle->info.initrd_size);
	if (physical.bytes > SZ_128M + 2 * KEXEC_KO_BASE_ALIGN)
		return -EFBIG;

	ret = reserve_physical(&physical);
	if (ret)
		return ret;
	physical.image_at = physical.base + bundle->text_offset;
	physical.dtb_at = physical.base + dtb_offset;
	if (bundle->initrd)
		physical.initrd_at = physical.base + initrd_offset;
	ret = populate_physical(bundle, &physical);
	if (ret) {
		free_contig_range(PHYS_PFN(physical.base), physical.bytes >> PAGE_SHIFT);
		return ret;
	}
	bundle->physical = physical;
	return 0;
}

void kexec_ko_release_physical(struct staged_bundle *bundle)
{
	struct kexec_ko_physical_info *physical = &bundle->physical;

	if (!physical->bytes)
		return;
	free_contig_range(PHYS_PFN(physical->base), physical->bytes >> PAGE_SHIFT);
	memset(physical, 0, sizeof(*physical));
}
