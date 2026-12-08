// SPDX-License-Identifier: GPL-2.0-only
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/cpumask.h>
#include <linux/efi.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/kernel_read_file.h>
#include <linux/libfdt.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/reboot.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <asm/byteorder.h>
#include <asm/image.h>
#include <asm/sysreg.h>

#include "kexec_ko_internal.h"

static_assert(sizeof(struct arm64_image_header) == KEXEC_KO_IMAGE_HEADER_SIZE);

static DEFINE_MUTEX(staged_lock);
static struct staged_bundle staged;

static int inspect_image(struct kexec_ko_image_info *image)
{
	static const u32 page_shifts[] = { 0, 12, 14, 16 };
	struct arm64_image_header header;
	u64 total_span;
	u32 granule;

	if (image->reserved || image->file_size < sizeof(image->header))
		return -EINVAL;
	memcpy(&header, image->header, sizeof(header));
	if (memcmp(&header.magic, ARM64_IMAGE_MAGIC, sizeof(header.magic)))
		return -ENOEXEC;

	image->text_offset = le64_to_cpu(header.text_offset);
	image->image_size = le64_to_cpu(header.image_size);
	image->flags = le64_to_cpu(header.flags);
	if (arm64_image_flag_field(image->flags, ARM64_IMAGE_FLAG_BE) ||
	    !image->image_size)
		return -EOPNOTSUPP;
	if (image->image_size < sizeof(image->header))
		return -ENOEXEC;

	image->required_bytes = max(image->file_size, image->image_size);
	if (check_add_overflow(image->text_offset, image->required_bytes, &total_span))
		return -EOVERFLOW;

	granule = arm64_image_flag_field(image->flags, ARM64_IMAGE_FLAG_PAGE_SIZE);
	image->image_page_shift = page_shifts[granule];
	return 0;
}

static void discard_bundle(struct staged_bundle *bundle)
{
	kexec_ko_release_physical(bundle);
	vfree(bundle->initrd);
	vfree(bundle->dtb);
	vfree(bundle->image);
	memset(bundle, 0, sizeof(*bundle));
}

static int read_image(int fd, struct staged_bundle *candidate)
{
	struct kexec_ko_image_info image = { 0 };
	ssize_t bytes;
	int ret;

	bytes = kernel_read_file_from_fd(fd, 0, &candidate->image, SZ_128M, NULL,
					 READING_KEXEC_IMAGE);
	if (bytes < 0)
		return bytes;
	if (bytes < sizeof(image.header))
		return -ENOEXEC;
	memcpy(image.header, candidate->image, sizeof(image.header));
	image.file_size = bytes;
	ret = inspect_image(&image);
	if (ret)
		return ret;
	if (image.required_bytes > SZ_128M)
		return -EFBIG;

	candidate->info.image.file_size = image.file_size;
	candidate->info.image.image_size = image.image_size;
	candidate->info.image.required_bytes = image.required_bytes;
	candidate->text_offset = image.text_offset;
	candidate->image_flags = image.flags;
	return 0;
}

/* Check the container bounds. The placement checker parses the full tree. */
static int check_dtb(const void *dtb, size_t bytes)
{
	u32 reserve_offset, struct_offset, strings_offset;

	if (bytes < FDT_V17_SIZE || fdt_magic(dtb) != FDT_MAGIC ||
	    fdt_version(dtb) < FDT_LAST_SUPPORTED_VERSION ||
	    fdt_last_comp_version(dtb) > FDT_LAST_SUPPORTED_VERSION ||
	    fdt_totalsize(dtb) != bytes)
		return -ENOEXEC;

	reserve_offset = fdt_off_mem_rsvmap(dtb);
	struct_offset = fdt_off_dt_struct(dtb);
	strings_offset = fdt_off_dt_strings(dtb);
	if (reserve_offset < FDT_V17_SIZE || !IS_ALIGNED(reserve_offset, 8) ||
	    struct_offset < FDT_V17_SIZE || !IS_ALIGNED(struct_offset, FDT_TAGSIZE) ||
	    strings_offset < FDT_V17_SIZE || strings_offset > bytes ||
	    reserve_offset > bytes - sizeof(struct fdt_reserve_entry) ||
	    struct_offset > bytes - FDT_TAGSIZE ||
	    fdt_size_dt_struct(dtb) > bytes - struct_offset ||
	    fdt_size_dt_strings(dtb) > bytes - strings_offset)
		return -ENOEXEC;
	return 0;
}

static int stage_bundle(int image_fd, int dtb_fd, int initrd_fd)
{
	struct staged_bundle candidate = { 0 };
	size_t remaining;
	ssize_t bytes;
	int ret;

	ret = read_image(image_fd, &candidate);
	if (ret)
		goto discard_candidate;
	remaining = SZ_128M - candidate.info.image.required_bytes;

	if (dtb_fd >= 0) {
		bytes = kernel_read_file_from_fd(dtb_fd, 0, &candidate.dtb,
						 min_t(size_t, remaining, SZ_2M),
						 NULL, READING_KEXEC_IMAGE);
		if (bytes < 0) {
			ret = bytes;
			goto discard_candidate;
		}
		ret = check_dtb(candidate.dtb, bytes);
		if (ret)
			goto discard_candidate;
		candidate.info.dtb_size = bytes;
		remaining -= bytes;
	}
	if (initrd_fd >= 0) {
		bytes = kernel_read_file_from_fd(initrd_fd, 0, &candidate.initrd,
						 remaining, NULL, READING_KEXEC_INITRAMFS);
		if (bytes < 0) {
			ret = bytes;
			goto discard_candidate;
		}
		candidate.info.initrd_size = bytes;
	}

	discard_bundle(&staged);
	staged = candidate;
	return 0;

discard_candidate:
	discard_bundle(&candidate);
	return ret;
}

static long staged_ioctl(unsigned int command, void __user *user_arg)
{
	struct kexec_ko_stage_request request;
	struct kexec_ko_bundle_request bundle_request;
	struct kexec_ko_bundle_info info;
	struct kexec_ko_physical_info physical;
	struct kexec_ko_el1_info el1;
	long ret;

	if (command == KEXEC_KO_IOC_STAGE_IMAGE) {
		if (copy_from_user(&request, user_arg, sizeof(request)))
			return -EFAULT;
		if (request.reserved)
			return -EINVAL;
	} else if (command == KEXEC_KO_IOC_STAGE_BUNDLE) {
		if (copy_from_user(&bundle_request, user_arg, sizeof(bundle_request)))
			return -EFAULT;
		if (bundle_request.reserved || bundle_request.dtb_fd < 0 ||
		    bundle_request.initrd_fd < -1)
			return -EINVAL;
	}
	if (!mutex_trylock(&staged_lock))
		return -EBUSY;

	switch (command) {
	case KEXEC_KO_IOC_STAGE_IMAGE:
		ret = stage_bundle(request.image_fd, -1, -1);
		break;
	case KEXEC_KO_IOC_STAGE_BUNDLE:
		ret = stage_bundle(bundle_request.image_fd, bundle_request.dtb_fd,
				   bundle_request.initrd_fd);
		break;
	case KEXEC_KO_IOC_GET_STAGED:
		info = staged.info;
		mutex_unlock(&staged_lock);
		return copy_to_user(user_arg, &info.image, sizeof(info.image)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_GET_BUNDLE:
		info = staged.info;
		mutex_unlock(&staged_lock);
		return copy_to_user(user_arg, &info, sizeof(info)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_DISCARD_IMAGE:
		discard_bundle(&staged);
		ret = 0;
		break;
	case KEXEC_KO_IOC_PREPARE_PHYSICAL:
	case KEXEC_KO_IOC_PREPARE_DISPLAY:
		ret = kexec_ko_prepare_bundle(&staged, command == KEXEC_KO_IOC_PREPARE_DISPLAY);
		break;
	case KEXEC_KO_IOC_GET_PHYSICAL:
		physical = staged.physical;
		mutex_unlock(&staged_lock);
		return copy_to_user(user_arg, &physical, sizeof(physical)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_RELEASE_PHYSICAL:
		kexec_ko_release_physical(&staged);
		ret = 0;
		break;
	case KEXEC_KO_IOC_VERIFY_PHYSICAL:
		ret = kexec_ko_verify_physical(&staged, false);
		if (!ret)
			ret = kexec_ko_verify_el1(&staged.el1);
		break;
	case KEXEC_KO_IOC_PLAN_EL1:
		ret = kexec_ko_plan_el1(&staged);
		break;
	case KEXEC_KO_IOC_SYNC_EL1:
		ret = kexec_ko_sync_el1(&staged);
		break;
	case KEXEC_KO_IOC_GET_EL1:
		el1 = staged.el1.info;
		mutex_unlock(&staged_lock);
		return copy_to_user(user_arg, &el1, sizeof(el1)) ? -EFAULT : 0;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&staged_lock);
	return ret;
}

static long get_reservation(void __user *user_arg)
{
	struct kexec_ko_reservation reservation;
	struct device_node *root, *node;
	u32 index;
	int ret = -ENOENT;

	if (copy_from_user(&reservation, user_arg, sizeof(reservation)))
		return -EFAULT;
	if (reservation.reserved)
		return -EINVAL;
	root = of_find_node_by_path("/reserved-memory");
	if (!root)
		return -ENOENT;
	index = reservation.index;
	for_each_available_child_of_node(root, node) {
		const struct reserved_mem *entry = of_reserved_mem_lookup(node);

		if (!entry || !entry->size)
			continue;
		if (index) {
			index--;
			continue;
		}
		reservation.base = entry->base;
		reservation.size = entry->size;
		ret = strscpy_pad(reservation.name, entry->name, sizeof(reservation.name));
		of_node_put(node);
		break;
	}
	of_node_put(root);
	if (ret < 0)
		return ret;
	return copy_to_user(user_arg, &reservation, sizeof(reservation)) ? -EFAULT : 0;
}

static int restart_probe_callback(struct sys_off_data *data)
{
	return NOTIFY_DONE;
}

static int probe_restart_handler(enum sys_off_mode mode)
{
	struct sys_off_handler *handler;

	handler = register_sys_off_handler(mode, SYS_OFF_PRIO_HIGH, restart_probe_callback, NULL);
	if (IS_ERR(handler))
		return PTR_ERR(handler);
	unregister_sys_off_handler(handler);
	return 0;
}

static long check_restart(void __user *user_arg)
{
	struct kexec_ko_restart_info info = {
		.efi_runtime = efi_enabled(EFI_RUNTIME_SERVICES),
	};

	mutex_lock(&staged_lock);
	info.prepare_error = probe_restart_handler(SYS_OFF_MODE_RESTART_PREPARE);
	info.restart_error = probe_restart_handler(SYS_OFF_MODE_RESTART);
	mutex_unlock(&staged_lock);
	return copy_to_user(user_arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long kexec_ko_ioctl(struct file *file, unsigned int command,
			   unsigned long arg)
{
	void __user *user_arg = (void __user *)arg;
	struct kexec_ko_image_info image;
	struct kexec_ko_arm64_info arm64;
	struct kexec_ko_psci_cpu psci;
	struct kexec_ko_info info = {
		.abi_version = KEXEC_KO_ABI_VERSION,
		.host_page_shift = PAGE_SHIFT,
		.online_cpus = num_online_cpus(),
	};
	int ret;

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;

	switch (command) {
	case KEXEC_KO_IOC_GET_INFO:
		return copy_to_user(user_arg, &info, sizeof(info)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_INSPECT_IMAGE:
		if (copy_from_user(&image, user_arg, sizeof(image)))
			return -EFAULT;
		ret = inspect_image(&image);
		if (ret)
			return ret;
		return copy_to_user(user_arg, &image, sizeof(image)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_STAGE_IMAGE:
	case KEXEC_KO_IOC_STAGE_BUNDLE:
	case KEXEC_KO_IOC_GET_STAGED:
	case KEXEC_KO_IOC_GET_BUNDLE:
	case KEXEC_KO_IOC_DISCARD_IMAGE:
	case KEXEC_KO_IOC_PREPARE_PHYSICAL:
	case KEXEC_KO_IOC_PREPARE_DISPLAY:
	case KEXEC_KO_IOC_GET_PHYSICAL:
	case KEXEC_KO_IOC_RELEASE_PHYSICAL:
	case KEXEC_KO_IOC_VERIFY_PHYSICAL:
	case KEXEC_KO_IOC_PLAN_EL1:
	case KEXEC_KO_IOC_GET_EL1:
	case KEXEC_KO_IOC_SYNC_EL1:
		return staged_ioctl(command, user_arg);
	case KEXEC_KO_IOC_GET_RESERVATION:
		return get_reservation(user_arg);
	case KEXEC_KO_IOC_GET_ARM64:
		arm64 = (struct kexec_ko_arm64_info){ .current_el = read_sysreg(CurrentEL) >> 2 };
		return copy_to_user(user_arg, &arm64, sizeof(arm64)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_GET_PSCI_CPU:
		if (copy_from_user(&psci, user_arg, sizeof(psci)))
			return -EFAULT;
		ret = kexec_ko_get_psci_cpu(&psci);
		if (ret)
			return ret;
		return copy_to_user(user_arg, &psci, sizeof(psci)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_CHECK_RESTART:
		return check_restart(user_arg);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations kexec_ko_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = kexec_ko_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static struct miscdevice kexec_ko_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "kexec_ko",
	.fops = &kexec_ko_fops,
	.mode = 0600,
};

static int __init kexec_ko_init(void)
{
	return misc_register(&kexec_ko_dev);
}

static void __exit kexec_ko_exit(void)
{
	misc_deregister(&kexec_ko_dev);
	discard_bundle(&staged);
}

module_init(kexec_ko_init);
module_exit(kexec_ko_exit);

MODULE_LICENSE("GPL");
MODULE_IMPORT_NS(DMA_BUF);
MODULE_DESCRIPTION("ARM64 kexec Image preflight and staging");
