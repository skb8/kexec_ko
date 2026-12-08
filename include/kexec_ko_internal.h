/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KEXEC_KO_INTERNAL_H
#define KEXEC_KO_INTERNAL_H

#include <linux/iosys-map.h>

#include "kexec_ko_ioctl.h"

struct dma_buf;
struct page;

#define KEXEC_KO_EL1_NR_PAGES 5

struct kexec_ko_el1_plan {
	struct page *pages[KEXEC_KO_EL1_NR_PAGES];
	struct kexec_ko_el1_info info;
};

struct staged_bundle {
	void *image;
	void *dtb;
	void *initrd;
	u64 text_offset;
	u64 image_flags;
	struct kexec_ko_bundle_info info;
	struct kexec_ko_physical_info physical;
	struct dma_buf *physical_dmabuf;
	struct iosys_map physical_map;
	struct kexec_ko_el1_plan el1;
};

int kexec_ko_prepare_bundle(struct staged_bundle *bundle, bool display);
int kexec_ko_verify_physical(struct staged_bundle *bundle, bool sync);
void kexec_ko_release_physical(struct staged_bundle *bundle);
int kexec_ko_plan_el1(struct staged_bundle *bundle);
int kexec_ko_verify_el1(const struct kexec_ko_el1_plan *plan);
int kexec_ko_sync_el1(struct staged_bundle *bundle);
void kexec_ko_sync_cache_range(const void *start, size_t bytes);
void kexec_ko_release_el1(struct kexec_ko_el1_plan *plan);
int kexec_ko_get_psci_cpu(struct kexec_ko_psci_cpu *state);
int kexec_ko_offline_secondary_cpus(void);
void kexec_ko_check_restart(struct kexec_ko_restart_info *info);
int kexec_ko_arm_rehearsal(void);
int kexec_ko_disarm_rehearsal(void);

#endif
