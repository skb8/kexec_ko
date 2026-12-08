// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/mm.h>
#include <linux/preempt.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include <asm/cpufeature.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sysreg.h>

#include "kexec_ko_el1.h"
#include "kexec_ko_internal.h"

extern const u8 kexec_ko_el1_stub[], kexec_ko_el1_stub_end[];
void kexec_ko_clean_poc(const void *start, size_t bytes, unsigned long line);

enum el1_page {
	EL1_CONTROL,
	EL1_EMPTY,
	EL1_L1,
	EL1_L2,
	EL1_L3,
};

static_assert(EL1_L3 + 1 == KEXEC_KO_EL1_NR_PAGES);
static_assert(KEXEC_KO_EL1_TABLE == PUD_TYPE_TABLE && KEXEC_KO_EL1_TABLE == PMD_TYPE_TABLE);
static_assert(KEXEC_KO_EL1_CODE == (PTE_TYPE_PAGE | PTE_RDONLY | PTE_SHARED | PTE_AF | PTE_UXN));
static_assert(KEXEC_KO_EL1_SCTLR_OFF == (INIT_SCTLR_EL1_MMU_OFF & ~SCTLR_ELx_EE));

static bool supported_tcr(u64 tcr)
{
	/* TCR_EL1.DS changes the descriptor format for LPA2. */
	const u64 incompatible = TCR_EPD0_MASK | BIT_ULL(59);

	return (tcr & TCR_TG0_MASK) == TCR_TG0_4K && !(tcr & incompatible) &&
	       FIELD_GET(TCR_T0SZ_MASK, tcr) == 64 - KEXEC_KO_EL1_VA_BITS;
}

static unsigned int table_index(phys_addr_t address, unsigned int shift)
{
	return (address >> shift) & KEXEC_KO_EL1_INDEX_MASK;
}

static bool table_matches(struct page *page, unsigned int index, u64 value)
{
	const u64 *table = page_address(page);
	unsigned int i;

	for (i = 0; i <= KEXEC_KO_EL1_INDEX_MASK; i++) {
		if (table[i] != (i == index ? value : 0))
			return false;
	}
	return true;
}

int kexec_ko_verify_el1(const struct kexec_ko_el1_plan *plan)
{
	const struct kexec_ko_el1_info *info = &plan->info;
	phys_addr_t control = info->control_at;

	if (!info->control_size)
		return 0;
	if (memcmp(page_address(plan->pages[EL1_CONTROL]), kexec_ko_el1_stub, info->control_size) ||
	    !table_matches(plan->pages[EL1_EMPTY], 0, 0) ||
	    !table_matches(plan->pages[EL1_L1], table_index(control, KEXEC_KO_EL1_L1_SHIFT),
			   page_to_phys(plan->pages[EL1_L2]) | KEXEC_KO_EL1_TABLE) ||
	    !table_matches(plan->pages[EL1_L2], table_index(control, KEXEC_KO_EL1_L2_SHIFT),
			   page_to_phys(plan->pages[EL1_L3]) | KEXEC_KO_EL1_TABLE) ||
	    !table_matches(plan->pages[EL1_L3], table_index(control, KEXEC_KO_EL1_PAGE_SHIFT),
			   control | KEXEC_KO_EL1_CODE))
		return -EBADMSG;
	return 0;
}

void kexec_ko_sync_cache_range(const void *start, size_t bytes)
{
	const u8 *address = start;
	u64 ctr = read_sanitised_ftr_reg(SYS_CTR_EL0);
	unsigned long line = 4UL << FIELD_GET(CTR_EL0_DminLine, ctr);

	while (bytes) {
		size_t chunk = min_t(size_t, bytes, SZ_256K);

		preempt_disable();
		kexec_ko_clean_poc(address, chunk, line);
		preempt_enable();
		address += chunk;
		bytes -= chunk;
	}
}

int kexec_ko_sync_el1(struct staged_bundle *bundle)
{
	const struct kexec_ko_el1_plan *plan = &bundle->el1;
	unsigned int i;
	int ret;

	if (!plan->info.control_size)
		return -ENOENT;
	ret = kexec_ko_verify_el1(plan);
	if (ret)
		return ret;
	ret = kexec_ko_verify_physical(bundle, true);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(plan->pages); i++)
		kexec_ko_sync_cache_range(page_address(plan->pages[i]), PAGE_SIZE);
	return 0;
}

void kexec_ko_release_el1(struct kexec_ko_el1_plan *plan)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(plan->pages); i++) {
		if (plan->pages[i])
			__free_page(plan->pages[i]);
	}
	memset(plan, 0, sizeof(*plan));
}

int kexec_ko_plan_el1(struct staged_bundle *bundle)
{
	struct kexec_ko_el1_plan candidate = { 0 };
	phys_addr_t control;
	unsigned long stub_size = kexec_ko_el1_stub_end - kexec_ko_el1_stub;
	unsigned int i;
	u64 tcr, mair;
	u64 *table;
	int ret;

	if (!bundle->physical.bytes)
		return -ENOENT;
	if (bundle->el1.info.control_size)
		return kexec_ko_verify_el1(&bundle->el1);
	if (PAGE_SHIFT != KEXEC_KO_EL1_PAGE_SHIFT || !stub_size || stub_size > PAGE_SIZE)
		return -EOPNOTSUPP;
	if ((read_sysreg(CurrentEL) >> 2) != 1)
		return -EOPNOTSUPP;
	tcr = read_sysreg(tcr_el1);
	mair = read_sysreg(mair_el1);
	if (!supported_tcr(tcr) || (mair & 0xff) != MAIR_ATTR_NORMAL)
		return -EOPNOTSUPP;

	for (i = 0; i < ARRAY_SIZE(candidate.pages); i++) {
		candidate.pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN);
		if (!candidate.pages[i]) {
			ret = -ENOMEM;
			goto release;
		}
	}
	control = page_to_phys(candidate.pages[EL1_CONTROL]);
	if (control >= BIT_ULL(KEXEC_KO_EL1_VA_BITS)) {
		ret = -ERANGE;
		goto release;
	}
	memcpy(page_address(candidate.pages[EL1_CONTROL]), kexec_ko_el1_stub, stub_size);
	table = page_address(candidate.pages[EL1_L1]);
	table[table_index(control, KEXEC_KO_EL1_L1_SHIFT)] =
		page_to_phys(candidate.pages[EL1_L2]) | KEXEC_KO_EL1_TABLE;
	table = page_address(candidate.pages[EL1_L2]);
	table[table_index(control, KEXEC_KO_EL1_L2_SHIFT)] =
		page_to_phys(candidate.pages[EL1_L3]) | KEXEC_KO_EL1_TABLE;
	table = page_address(candidate.pages[EL1_L3]);
	table[table_index(control, KEXEC_KO_EL1_PAGE_SHIFT)] = control | KEXEC_KO_EL1_CODE;
	candidate.info = (struct kexec_ko_el1_info){
		.control_at = control,
		.ttbr0 = page_to_phys(candidate.pages[EL1_L1]),
		.empty_ttbr0 = page_to_phys(candidate.pages[EL1_EMPTY]),
		.image_at = bundle->physical.image_at,
		.dtb_at = bundle->physical.dtb_at,
		.tcr = tcr,
		.control_size = stub_size,
	};
	ret = kexec_ko_verify_el1(&candidate);
	if (ret)
		goto release;
	bundle->el1 = candidate;
	return 0;

release:
	kexec_ko_release_el1(&candidate);
	return ret;
}
