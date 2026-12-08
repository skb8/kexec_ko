/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KEXEC_KO_INTERNAL_H
#define KEXEC_KO_INTERNAL_H

#include <linux/iosys-map.h>

#include "kexec_ko_ioctl.h"

struct dma_buf;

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
};

int kexec_ko_prepare_bundle(struct staged_bundle *bundle, bool display);
int kexec_ko_verify_physical(struct staged_bundle *bundle);
void kexec_ko_release_physical(struct staged_bundle *bundle);

#endif
