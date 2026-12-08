/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KEXEC_KO_IOCTL_H
#define KEXEC_KO_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define KEXEC_KO_DEVICE "/dev/kexec_ko"
#define KEXEC_KO_ABI_VERSION 1U
#define KEXEC_KO_IMAGE_HEADER_SIZE 64U
#define KEXEC_KO_RESERVATION_NAME_SIZE 128U
#define KEXEC_KO_ALLOC_SYSTEM 0U
#define KEXEC_KO_ALLOC_DISPLAY 1U

struct kexec_ko_info {
	__u32 abi_version;
	__u32 host_page_shift;
	__u32 online_cpus;
	__u32 reserved;
};

struct kexec_ko_image_info {
	/* Userspace supplies the raw Image header and length of the file. */
	__u8 header[KEXEC_KO_IMAGE_HEADER_SIZE];
	__aligned_u64 file_size;
	/* The kernel fills in these fields after validating the header. */
	__aligned_u64 text_offset;
	__aligned_u64 image_size;
	__aligned_u64 flags;
	__aligned_u64 required_bytes;
	/* A zero shift means the Image header did not specify a page size. */
	__u32 image_page_shift;
	__u32 reserved;
};

struct kexec_ko_stage_request {
	__s32 image_fd;
	__u32 reserved;
};

struct kexec_ko_staged_info {
	/* All fields are zero when no image is staged. */
	__aligned_u64 file_size;
	__aligned_u64 image_size;
	__aligned_u64 required_bytes;
};

struct kexec_ko_bundle_request {
	__s32 image_fd;
	__s32 dtb_fd;
	__s32 initrd_fd; /* -1 when omitted */
	__u32 reserved;
};

struct kexec_ko_bundle_info {
	struct kexec_ko_staged_info image;
	__aligned_u64 dtb_size;
	__aligned_u64 initrd_size;
};

struct kexec_ko_reservation {
	/* Userspace starts at index 0 and enumerates until ENOENT. */
	__u32 index;
	__u32 reserved;
	__aligned_u64 base;
	__aligned_u64 size;
	char name[KEXEC_KO_RESERVATION_NAME_SIZE];
};

struct kexec_ko_physical_info {
	/* All fields are zero until the module owns the physical buffer. */
	__aligned_u64 base;
	__aligned_u64 bytes;
	__aligned_u64 image_at;
	__aligned_u64 dtb_at;
	__aligned_u64 dtb_size;
	__aligned_u64 initrd_at;
	__u32 image_crc32;
	__u32 dtb_crc32;
	__u32 initrd_crc32;
	__u32 allocator;
};

struct kexec_ko_arm64_info {
	__u32 current_el;
	__u32 reserved[3];
};

struct kexec_ko_el1_info {
	/* All fields are zero until the control page and its idmap are built. */
	__aligned_u64 control_at;
	__aligned_u64 ttbr0;
	__aligned_u64 empty_ttbr0;
	__aligned_u64 image_at;
	__aligned_u64 dtb_at;
	__aligned_u64 tcr;
	__u32 control_size;
	__u32 reserved;
};

#define KEXEC_KO_PSCI_ON 0
#define KEXEC_KO_PSCI_OFF 1
#define KEXEC_KO_PSCI_ON_PENDING 2
#define KEXEC_KO_REHEARSAL_CMD "kexec-ko-rehearsal"

struct kexec_ko_psci_cpu {
	/* In: first CPU to consider. Out: next present CPU, or ENOENT. */
	__u32 cpu;
	__u32 reserved;
	__aligned_u64 mpidr;
	__s32 affinity_state;
	__u32 online;
};

struct kexec_ko_restart_info {
	__u32 efi_runtime;
	__s32 prepare_error;
	__s32 restart_error;
	__u32 reserved;
};

#define KEXEC_KO_IOC_MAGIC 0xB8
#define KEXEC_KO_IOC_GET_INFO _IOR(KEXEC_KO_IOC_MAGIC, 0, struct kexec_ko_info)
#define KEXEC_KO_IOC_INSPECT_IMAGE \
	_IOWR(KEXEC_KO_IOC_MAGIC, 1, struct kexec_ko_image_info)
#define KEXEC_KO_IOC_STAGE_IMAGE \
	_IOW(KEXEC_KO_IOC_MAGIC, 2, struct kexec_ko_stage_request)
#define KEXEC_KO_IOC_GET_STAGED \
	_IOR(KEXEC_KO_IOC_MAGIC, 3, struct kexec_ko_staged_info)
#define KEXEC_KO_IOC_DISCARD_IMAGE _IO(KEXEC_KO_IOC_MAGIC, 4)
#define KEXEC_KO_IOC_STAGE_BUNDLE \
	_IOW(KEXEC_KO_IOC_MAGIC, 5, struct kexec_ko_bundle_request)
#define KEXEC_KO_IOC_GET_BUNDLE \
	_IOR(KEXEC_KO_IOC_MAGIC, 6, struct kexec_ko_bundle_info)
#define KEXEC_KO_IOC_GET_RESERVATION \
	_IOWR(KEXEC_KO_IOC_MAGIC, 7, struct kexec_ko_reservation)
#define KEXEC_KO_IOC_PREPARE_PHYSICAL _IO(KEXEC_KO_IOC_MAGIC, 8)
#define KEXEC_KO_IOC_GET_PHYSICAL \
	_IOR(KEXEC_KO_IOC_MAGIC, 9, struct kexec_ko_physical_info)
#define KEXEC_KO_IOC_RELEASE_PHYSICAL _IO(KEXEC_KO_IOC_MAGIC, 10)
#define KEXEC_KO_IOC_GET_ARM64 _IOR(KEXEC_KO_IOC_MAGIC, 11, struct kexec_ko_arm64_info)
#define KEXEC_KO_IOC_PREPARE_DISPLAY _IO(KEXEC_KO_IOC_MAGIC, 12)
#define KEXEC_KO_IOC_VERIFY_PHYSICAL _IO(KEXEC_KO_IOC_MAGIC, 13)
#define KEXEC_KO_IOC_PLAN_EL1 _IO(KEXEC_KO_IOC_MAGIC, 14)
#define KEXEC_KO_IOC_GET_EL1 _IOR(KEXEC_KO_IOC_MAGIC, 15, struct kexec_ko_el1_info)
#define KEXEC_KO_IOC_SYNC_EL1 _IO(KEXEC_KO_IOC_MAGIC, 16)
#define KEXEC_KO_IOC_GET_PSCI_CPU _IOWR(KEXEC_KO_IOC_MAGIC, 17, struct kexec_ko_psci_cpu)
#define KEXEC_KO_IOC_CHECK_RESTART _IOR(KEXEC_KO_IOC_MAGIC, 18, struct kexec_ko_restart_info)
#define KEXEC_KO_IOC_ARM_REHEARSAL _IO(KEXEC_KO_IOC_MAGIC, 19)
#define KEXEC_KO_IOC_DISARM_REHEARSAL _IO(KEXEC_KO_IOC_MAGIC, 20)

#endif
