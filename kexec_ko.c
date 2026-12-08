// SPDX-License-Identifier: GPL-2.0-only
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/kernel_read_file.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <asm/byteorder.h>
#include <asm/image.h>

#include "kexec_ko_ioctl.h"

static_assert(sizeof(struct arm64_image_header) == KEXEC_KO_IMAGE_HEADER_SIZE);

static DEFINE_MUTEX(staged_lock);
static struct {
	void *buffer;
	struct kexec_ko_staged_info info;
} staged;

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

static void discard_image(void)
{
	vfree(staged.buffer);
	memset(&staged, 0, sizeof(staged));
}

static int stage_image(int fd)
{
	struct kexec_ko_image_info image = { 0 };
	void *buffer = NULL;
	ssize_t bytes;
	int ret;

	bytes = kernel_read_file_from_fd(fd, 0, &buffer, SZ_128M, NULL,
					 READING_KEXEC_IMAGE);
	if (bytes < 0)
		return bytes;

	if (bytes < sizeof(image.header)) {
		ret = -ENOEXEC;
		goto free_buffer;
	}
	memcpy(image.header, buffer, sizeof(image.header));
	image.file_size = bytes;
	ret = inspect_image(&image);
	if (ret)
		goto free_buffer;
	if (image.required_bytes > SZ_128M) {
		ret = -EFBIG;
		goto free_buffer;
	}

	discard_image();
	staged.buffer = buffer;
	staged.info.file_size = image.file_size;
	staged.info.image_size = image.image_size;
	staged.info.required_bytes = image.required_bytes;
	return 0;

free_buffer:
	vfree(buffer);
	return ret;
}

static long staged_ioctl(unsigned int command, void __user *user_arg)
{
	struct kexec_ko_stage_request request;
	struct kexec_ko_staged_info info;
	long ret;

	if (command == KEXEC_KO_IOC_STAGE_IMAGE) {
		if (copy_from_user(&request, user_arg, sizeof(request)))
			return -EFAULT;
		if (request.reserved)
			return -EINVAL;
	}
	if (!mutex_trylock(&staged_lock))
		return -EBUSY;

	switch (command) {
	case KEXEC_KO_IOC_STAGE_IMAGE:
		ret = stage_image(request.image_fd);
		break;
	case KEXEC_KO_IOC_GET_STAGED:
		info = staged.info;
		mutex_unlock(&staged_lock);
		return copy_to_user(user_arg, &info, sizeof(info)) ? -EFAULT : 0;
	case KEXEC_KO_IOC_DISCARD_IMAGE:
		discard_image();
		ret = 0;
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&staged_lock);
	return ret;
}

static long kexec_ko_ioctl(struct file *file, unsigned int command,
			   unsigned long arg)
{
	void __user *user_arg = (void __user *)arg;
	struct kexec_ko_image_info image;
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
	case KEXEC_KO_IOC_GET_STAGED:
	case KEXEC_KO_IOC_DISCARD_IMAGE:
		return staged_ioctl(command, user_arg);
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
	discard_image();
}

module_init(kexec_ko_init);
module_exit(kexec_ko_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ARM64 kexec Image preflight and staging");
