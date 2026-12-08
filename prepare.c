// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitmap.h>
#include <linux/crc32.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/highmem.h>
#include <linux/ioport.h>
#include <linux/libfdt.h>
#include <linux/memory.h>
#include <linux/memory_hotplug.h>
#include <linux/migrate.h>
#include <linux/mm.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/image.h>

#include "kexec_ko_internal.h"

#define KEXEC_KO_BASE_ALIGN SZ_2M
#define KEXEC_KO_DTB_SPACE SZ_2M
#define KEXEC_KO_ALLOC_TRIES 4
#define KEXEC_KO_MAX_BLOCKS 64
#define KEXEC_KO_MAX_BLOCK_SIZE SZ_1G
#define KEXEC_KO_BLOCK_SLOTS (KEXEC_KO_MAX_BLOCK_SIZE / KEXEC_KO_BASE_ALIGN)

enum candidate_result {
	CANDIDATE_OK,
	CANDIDATE_RESOURCE,
	CANDIDATE_RESERVED,
	CANDIDATE_OFFLINE,
	CANDIDATE_MIGRATETYPE,
	CANDIDATE_UNMOVABLE,
	CANDIDATE_OCCUPIED,
	CANDIDATE_RESULT_COUNT,
};

struct slot_quality {
	u16 used;
	u8 result;
	bool checked;
};

struct candidate_block {
	phys_addr_t start;
	phys_addr_t best;
	unsigned long anchor_pfn;
	unsigned int best_used;
	DECLARE_BITMAP(occupied, KEXEC_KO_BLOCK_SLOTS);
	struct slot_quality quality[KEXEC_KO_BLOCK_SLOTS];
};

static int complete_ram_range(struct resource *resource, void *arg)
{
	const struct resource *wanted = arg;

	return resource->start == wanted->start && resource->end == wanted->end;
}

static bool overlaps_live_reservation(phys_addr_t start, phys_addr_t end,
				      const struct reserved_mem *permitted)
{
	struct device_node *root, *node;
	bool found = false;

	root = of_find_node_by_path("/reserved-memory");
	if (!root)
		return false;
	for_each_available_child_of_node(root, node) {
		const struct reserved_mem *entry = of_reserved_mem_lookup(node);

		if (entry && entry != permitted && entry->size && entry->base < end &&
		    (start <= entry->base || start - entry->base < entry->size)) {
			found = true;
			of_node_put(node);
			break;
		}
	}
	of_node_put(root);
	return found;
}

static enum candidate_result check_resources(phys_addr_t base, size_t bytes)
{
	struct resource wanted = { .start = base, .end = base + bytes - 1 };

	if (walk_iomem_res_desc(IORES_DESC_NONE, IORESOURCE_SYSTEM_RAM | IORESOURCE_BUSY,
				wanted.start, wanted.end, &wanted, complete_ram_range) != 1)
		return CANDIDATE_RESOURCE;
	if (overlaps_live_reservation(base, base + bytes, NULL))
		return CANDIDATE_RESERVED;
	return CANDIDATE_OK;
}

static enum candidate_result score_slot(phys_addr_t base, struct zone *zone,
					u16 *used)
{
	unsigned long start = PHYS_PFN(base);
	unsigned long end = start + (KEXEC_KO_BASE_ALIGN >> PAGE_SHIFT);
	unsigned long pfn;

	for (pfn = start; pfn < end; pfn++) {
		struct page *page;

		if (!pfn_is_map_memory(pfn))
			return CANDIDATE_OFFLINE;
		page = pfn_to_online_page(pfn);
		if (!page || page_zone(page) != zone || is_zone_device_page(page) ||
		    PageReserved(page) || PageHuge(page))
			return CANDIDATE_OFFLINE;
		if (get_pageblock_migratetype(page) != MIGRATE_MOVABLE)
			return CANDIDATE_MIGRATETYPE;
		/* This is a ranking hint; alloc_contig_range rechecks eligibility. */
		if (page_ref_count(page)) {
			if (PageSlab(page) || (!PageLRU(page) && !__PageMovable(page)))
				return CANDIDATE_UNMOVABLE;
			(*used)++;
		}
		if (!(pfn & 255))
			cond_resched();
	}
	return CANDIDATE_OK;
}

static enum candidate_result score_window(struct candidate_block *block,
					  unsigned long first, unsigned long needed,
					  unsigned int *used)
{
	struct zone *zone = page_zone(pfn_to_page(block->anchor_pfn));
	unsigned long slot;

	for (slot = first; slot < first + needed; slot++) {
		struct slot_quality *quality = &block->quality[slot];

		if (!quality->checked) {
			quality->result = score_slot(block->start + slot * KEXEC_KO_BASE_ALIGN,
						     zone, &quality->used);
			quality->checked = true;
		}
		if (quality->result != CANDIDATE_OK)
			return quality->result;
		*used += quality->used;
	}
	return CANDIDATE_OK;
}

static void mark_source(struct candidate_block *blocks, unsigned int *count,
			unsigned long block_size, const struct page *page)
{
	unsigned long pfn = page_to_pfn(page);
	phys_addr_t address = PFN_PHYS(pfn);
	phys_addr_t start = ALIGN_DOWN(address, block_size);
	unsigned int index;

	for (index = 0; index < *count; index++) {
		if (blocks[index].start == start)
			break;
	}
	if (index == *count) {
		if (*count == KEXEC_KO_MAX_BLOCKS)
			return;
		blocks[index].start = start;
		blocks[index].anchor_pfn = pfn;
		blocks[index].best_used = UINT_MAX;
		(*count)++;
	}
	__set_bit((address - start) / KEXEC_KO_BASE_ALIGN, blocks[index].occupied);
}

static void mark_bundle_source(struct candidate_block *blocks, unsigned int *count,
			       unsigned long block_size, const void *buffer, size_t bytes)
{
	const u8 *source = buffer;
	size_t offset;

	for (offset = 0; offset < bytes; offset += PAGE_SIZE) {
		struct page *page = vmalloc_to_page(source + offset);

		if (page)
			mark_source(blocks, count, block_size, page);
	}
}

static int reserve_physical(const struct staged_bundle *bundle,
			    struct kexec_ko_physical_info *physical)
{
	const gfp_t gfp = GFP_NOIO | __GFP_NORETRY | __GFP_NOWARN;
	unsigned long block_size = memory_block_size_bytes();
	unsigned int stats[CANDIDATE_RESULT_COUNT] = { 0 };
	struct candidate_block *blocks;
	struct candidate_block *best;
	struct page *anchor;
	unsigned long slots, needed;
	unsigned int index, count = 0;
	unsigned int attempts = 0;
	int ret = -ENOSPC;

	if (!is_power_of_2(block_size) || block_size < KEXEC_KO_BASE_ALIGN ||
	    block_size > KEXEC_KO_MAX_BLOCK_SIZE || physical->bytes > block_size)
		return -ENOSPC;

	blocks = kvcalloc(KEXEC_KO_MAX_BLOCKS, sizeof(*blocks), GFP_KERNEL);
	if (!blocks)
		return -ENOMEM;
	/* An unmovable, allocator-owned page prevents offlining its memory block. */
	anchor = alloc_page(gfp);
	if (anchor)
		mark_source(blocks, &count, block_size, anchor);
	/* kernel_read_file owns GFP_KERNEL vmalloc backing until this bundle is discarded. */
	mark_bundle_source(blocks, &count, block_size, bundle->image, bundle->info.image.file_size);
	mark_bundle_source(blocks, &count, block_size, bundle->dtb, bundle->info.dtb_size);
	mark_bundle_source(blocks, &count, block_size, bundle->initrd, bundle->info.initrd_size);
	needed = DIV_ROUND_UP(physical->bytes, KEXEC_KO_BASE_ALIGN);
	slots = block_size / KEXEC_KO_BASE_ALIGN;

	for (index = 0; index < count; index++) {
		struct candidate_block *block = &blocks[index];
		unsigned long slot;

		for (slot = 0; slot + needed <= slots; slot++) {
			phys_addr_t base = block->start + slot * KEXEC_KO_BASE_ALIGN;
			enum candidate_result result;
			unsigned int used = 0;

			if (find_next_bit(block->occupied, slot + needed, slot) < slot + needed) {
				stats[CANDIDATE_OCCUPIED]++;
				continue;
			}
			result = check_resources(base, physical->bytes);
			if (result == CANDIDATE_OK)
				result = score_window(block, slot, needed, &used);
			stats[result]++;
			if (result == CANDIDATE_OK && used < block->best_used) {
				block->best = base;
				block->best_used = used;
			}
		}
	}
	for (; attempts < KEXEC_KO_ALLOC_TRIES; attempts++) {
		unsigned long start;

		best = NULL;
		for (index = 0; index < count; index++) {
			if (blocks[index].best_used != UINT_MAX &&
			    (!best || blocks[index].best_used < best->best_used))
				best = &blocks[index];
		}
		if (!best)
			break;
		start = PHYS_PFN(best->best);
		ret = alloc_contig_range(start, start + (physical->bytes >> PAGE_SHIFT),
					 MIGRATE_MOVABLE, GFP_NOIO | __GFP_NOWARN);
		if (!ret) {
			physical->base = best->best;
			break;
		}
		if (ret != -EBUSY)
			break;
		best->best_used = UINT_MAX;
	}
	if (ret)
		pr_info("prepare failed %d: blocks=%u source=%u resources=%u reserved=%u offline=%u migratetype=%u unmovable=%u candidates=%u attempts=%u\n",
			ret, count, stats[CANDIDATE_OCCUPIED], stats[CANDIDATE_RESOURCE],
			stats[CANDIDATE_RESERVED], stats[CANDIDATE_OFFLINE],
			stats[CANDIDATE_MIGRATETYPE], stats[CANDIDATE_UNMOVABLE],
			stats[CANDIDATE_OK], attempts);
	if (anchor)
		__free_page(anchor);
	kvfree(blocks);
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

static u32 checksum_physical(phys_addr_t address, size_t size)
{
	u32 crc = ~0U;

	while (size) {
		struct page *page = pfn_to_page(PHYS_PFN(address));
		size_t offset = offset_in_page(address);
		size_t chunk = min(size, PAGE_SIZE - offset);
		u8 *mapping = kmap_local_page(page);

		crc = crc32_le(crc, mapping + offset, chunk);
		kunmap_local(mapping);
		address += chunk;
		size -= chunk;
	}
	return crc ^ ~0U;
}

static u32 copy_to_physical(phys_addr_t destination, const void *source, size_t bytes)
{
	const u8 *input = source;
	size_t copied = 0;

	while (copied < bytes) {
		phys_addr_t address = destination + copied;
		struct page *page = pfn_to_page(PHYS_PFN(address));
		size_t offset = offset_in_page(address);
		size_t chunk = min(bytes - copied, PAGE_SIZE - offset);

		memcpy_to_page(page, offset, input + copied, chunk);
		copied += chunk;
	}
	return checksum_physical(destination, bytes);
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
	physical->image_crc32 = copy_to_physical(physical->image_at, bundle->image,
						 bundle->info.image.file_size);
	physical->dtb_crc32 = copy_to_physical(physical->dtb_at, dtb, physical->dtb_size);
	if (bundle->initrd)
		physical->initrd_crc32 = copy_to_physical(physical->initrd_at, bundle->initrd,
							  bundle->info.initrd_size);
out:
	vfree(dtb);
	return ret;
}

static void set_layout_base(const struct staged_bundle *bundle,
			    struct kexec_ko_physical_info *physical, phys_addr_t base)
{
	physical->base = base;
	physical->image_at += base;
	physical->dtb_at += base;
	if (bundle->initrd)
		physical->initrd_at += base;
}

static const struct reserved_mem *find_display_pool(void)
{
	const struct reserved_mem *pool = NULL;
	struct device_node *node;

	node = of_find_node_by_path("/reserved-memory/non_secure_display_region");
	if (!node)
		return NULL;
	if (of_device_is_available(node) && of_device_is_compatible(node, "shared-dma-pool") &&
	    of_property_read_bool(node, "reusable") && !of_property_read_bool(node, "no-map"))
		pool = of_reserved_mem_lookup(node);
	of_node_put(node);
	return pool;
}

static struct page *cpu_mapping_page(void *address)
{
	if (is_vmalloc_addr(address))
		return vmalloc_to_page(address);
	if (virt_addr_valid(address))
		return virt_to_page(address);
	return NULL;
}

static int display_mapping(const struct reserved_mem *pool, const struct dma_buf *dmabuf,
			   const struct iosys_map *map, size_t bytes, size_t *headroom,
			   phys_addr_t *base)
{
	phys_addr_t first, end, pool_end;
	struct page *page;
	size_t offset;

	if (map->is_iomem || !map->vaddr || !IS_ALIGNED((unsigned long)map->vaddr, PAGE_SIZE))
		return -EOPNOTSUPP;
	page = cpu_mapping_page(map->vaddr);
	if (!page)
		return -EFAULT;
	first = page_to_phys(page);
	*base = ALIGN(first, KEXEC_KO_BASE_ALIGN);
	*headroom = *base - first;
	if (check_add_overflow(*base, (phys_addr_t)bytes, &end) ||
	    check_add_overflow(pool->base, pool->size, &pool_end) ||
	    *base < pool->base || end > pool_end || *headroom + bytes > dmabuf->size ||
	    overlaps_live_reservation(*base, end, pool))
		return -ERANGE;
	for (offset = *headroom; offset < *headroom + bytes; offset += PAGE_SIZE) {
		page = cpu_mapping_page((u8 *)map->vaddr + offset);
		if (!page || page_to_phys(page) != first + offset ||
		    !pfn_is_map_memory(page_to_pfn(page)))
			return -ERANGE;
	}
	return 0;
}

static int populate_display(const struct staged_bundle *bundle,
			    struct kexec_ko_physical_info *physical, u8 *mapping)
{
	u8 *image = mapping + (physical->image_at - physical->base);
	u8 *dtb = mapping + (physical->dtb_at - physical->base);
	u8 *initrd;
	int ret;

	memset(mapping, 0, physical->bytes);
	ret = update_dtb(bundle, physical, dtb);
	if (ret)
		return ret;
	memcpy(image, bundle->image, bundle->info.image.file_size);
	physical->image_crc32 = crc32_le(~0U, image, bundle->info.image.file_size) ^ ~0U;
	physical->dtb_crc32 = crc32_le(~0U, dtb, physical->dtb_size) ^ ~0U;
	if (bundle->initrd) {
		initrd = mapping + (physical->initrd_at - physical->base);
		memcpy(initrd, bundle->initrd, bundle->info.initrd_size);
		physical->initrd_crc32 = crc32_le(~0U, initrd, bundle->info.initrd_size) ^ ~0U;
	}
	return 0;
}

static int prepare_display(struct staged_bundle *bundle, struct kexec_ko_physical_info *physical)
{
	const struct reserved_mem *pool = find_display_pool();
	struct dma_heap *heap;
	struct dma_buf *dmabuf;
	struct iosys_map map = { 0 };
	size_t headroom;
	phys_addr_t base;
	int ret, sync_ret;

	if (!pool || pool->size < physical->bytes + KEXEC_KO_BASE_ALIGN)
		return -ENOSPC;
	heap = dma_heap_find("qcom,display");
	if (!heap)
		return -ENODEV;
	dmabuf = dma_heap_buffer_alloc(heap, physical->bytes + KEXEC_KO_BASE_ALIGN, O_RDWR, 0);
	dma_heap_put(heap);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);
	if (dma_buf_is_dynamic(dmabuf)) {
		ret = -EOPNOTSUPP;
		goto put_buffer;
	}

	ret = dma_buf_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (ret)
		goto put_buffer;
	ret = dma_buf_vmap(dmabuf, &map);
	if (ret)
		goto end_access;
	ret = display_mapping(pool, dmabuf, &map, physical->bytes, &headroom, &base);
	if (!ret) {
		set_layout_base(bundle, physical, base);
		ret = populate_display(bundle, physical, (u8 *)map.vaddr + headroom);
	}
end_access:
	sync_ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (!ret)
		ret = sync_ret;
	if (!ret) {
		bundle->physical_dmabuf = dmabuf;
		bundle->physical_map = map;
		physical->allocator = KEXEC_KO_ALLOC_DISPLAY;
		return 0;
	}
	if (iosys_map_is_set(&map))
		dma_buf_vunmap(dmabuf, &map);
put_buffer:
	dma_buf_put(dmabuf);
	return ret;
}

int kexec_ko_prepare_bundle(struct staged_bundle *bundle, bool display)
{
	struct kexec_ko_physical_info physical = { 0 };
	u64 image_end, dtb_offset, initrd_offset;
	int ret;

	if (bundle->physical.bytes)
		return (!!bundle->physical_dmabuf == display) ? 0 : -EBUSY;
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
	physical.image_at = bundle->text_offset;
	physical.dtb_at = dtb_offset;
	if (bundle->initrd)
		physical.initrd_at = initrd_offset;

	if (display) {
		ret = prepare_display(bundle, &physical);
		if (!ret)
			bundle->physical = physical;
		return ret;
	}
	ret = reserve_physical(bundle, &physical);
	if (ret)
		return ret;
	set_layout_base(bundle, &physical, physical.base);
	ret = populate_physical(bundle, &physical);
	if (ret) {
		free_contig_range(PHYS_PFN(physical.base), physical.bytes >> PAGE_SHIFT);
		return ret;
	}
	bundle->physical = physical;
	return 0;
}

static int verify_display(struct staged_bundle *bundle, bool sync)
{
	const struct reserved_mem *pool = find_display_pool();
	const struct kexec_ko_physical_info *physical = &bundle->physical;
	struct dma_buf *dmabuf = bundle->physical_dmabuf;
	enum dma_data_direction direction = sync ? DMA_BIDIRECTIONAL : DMA_FROM_DEVICE;
	const u8 *mapping;
	phys_addr_t base;
	size_t headroom;
	u32 image_crc, dtb_crc, initrd_crc = 0;
	int ret, sync_ret;

	if (!pool)
		return -ENODEV;
	ret = dma_buf_begin_cpu_access(dmabuf, direction);
	if (ret)
		return ret;
	ret = display_mapping(pool, dmabuf, &bundle->physical_map, physical->bytes,
			      &headroom, &base);
	if (ret)
		goto end_access;
	if (base != physical->base) {
		ret = -ESTALE;
		goto end_access;
	}
	mapping = (const u8 *)bundle->physical_map.vaddr + headroom;
	image_crc = crc32_le(~0U, mapping + (physical->image_at - base),
			      bundle->info.image.file_size) ^ ~0U;
	dtb_crc = crc32_le(~0U, mapping + (physical->dtb_at - base), physical->dtb_size) ^ ~0U;
	if (bundle->initrd)
		initrd_crc = crc32_le(~0U, mapping + (physical->initrd_at - base),
				      bundle->info.initrd_size) ^ ~0U;
	if (image_crc != physical->image_crc32 || dtb_crc != physical->dtb_crc32 ||
	    initrd_crc != physical->initrd_crc32)
		ret = -EBADMSG;
	if (!ret && sync)
		kexec_ko_sync_cache_range(mapping, physical->bytes);
end_access:
	sync_ret = dma_buf_end_cpu_access(dmabuf, direction);
	return ret ? ret : sync_ret;
}

int kexec_ko_verify_physical(struct staged_bundle *bundle, bool sync)
{
	const struct kexec_ko_physical_info *physical = &bundle->physical;

	if (!physical->bytes)
		return -ENOENT;
	if (bundle->physical_dmabuf)
		return verify_display(bundle, sync);
	if (checksum_physical(physical->image_at, bundle->info.image.file_size) !=
	    physical->image_crc32 ||
	    checksum_physical(physical->dtb_at, physical->dtb_size) != physical->dtb_crc32)
		return -EBADMSG;
	if (bundle->initrd && checksum_physical(physical->initrd_at, bundle->info.initrd_size) !=
	    physical->initrd_crc32)
		return -EBADMSG;
	if (sync)
		kexec_ko_sync_cache_range(page_address(pfn_to_page(PHYS_PFN(physical->base))),
					  physical->bytes);
	return 0;
}

void kexec_ko_release_physical(struct staged_bundle *bundle)
{
	struct kexec_ko_physical_info *physical = &bundle->physical;

	kexec_ko_release_el1(&bundle->el1);
	if (!physical->bytes)
		return;
	if (bundle->physical_dmabuf) {
		dma_buf_vunmap(bundle->physical_dmabuf, &bundle->physical_map);
		dma_buf_put(bundle->physical_dmabuf);
		bundle->physical_dmabuf = NULL;
		iosys_map_clear(&bundle->physical_map);
	} else {
		free_contig_range(PHYS_PFN(physical->base), physical->bytes >> PAGE_SHIFT);
	}
	memset(physical, 0, sizeof(*physical));
}
