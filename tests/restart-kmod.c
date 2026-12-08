// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cpu.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>

#include "kexec_ko_internal.h"

static bool block_hotplug;
module_param(block_hotplug, bool, 0400);

static void mark_device_shutdown(struct platform_device *pdev)
{
	pr_notice("restart-test: device shutdown\n");
}

static struct platform_driver test_driver = {
	.driver.name = "kexec-ko-test-device",
	.shutdown = mark_device_shutdown,
};

static struct platform_device *test_device;

static int mark_reset(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	pr_notice("restart-test: fallback reset\n");
	return NOTIFY_DONE;
}

static struct notifier_block reset_observer = {
	.notifier_call = mark_reset,
	/* Below the rehearsal handler and above the QEMU PSCI handler. */
	.priority = 150,
};

static long test_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
	switch (command) {
	case KEXEC_KO_IOC_ARM_REHEARSAL:
		return kexec_ko_arm_rehearsal();
	case KEXEC_KO_IOC_DISARM_REHEARSAL:
		return kexec_ko_disarm_rehearsal();
	default:
		return -ENOTTY;
	}
}

static const struct file_operations test_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = test_ioctl,
};

static struct miscdevice test_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "kexec_ko",
	.fops = &test_fops,
	.mode = 0600,
};

static int bind_test_device(struct platform_device *pdev)
{
	return 0;
}

static int __init test_init(void)
{
	int ret;

	if (num_online_cpus() != 4)
		return -ENODEV;
	test_device = platform_device_register_simple(test_driver.driver.name, -1, NULL, 0);
	if (IS_ERR(test_device))
		return PTR_ERR(test_device);
	ret = platform_driver_probe(&test_driver, bind_test_device);
	if (ret)
		goto unregister_device;
	ret = register_restart_handler(&reset_observer);
	if (ret)
		goto unregister_driver;
	ret = misc_register(&test_misc);
	if (ret)
		goto unregister_observer;
	if (block_hotplug)
		cpu_hotplug_disable();
	return 0;

unregister_observer:
	unregister_restart_handler(&reset_observer);
unregister_driver:
	platform_driver_unregister(&test_driver);
unregister_device:
	platform_device_unregister(test_device);
	return ret;
}

static void __exit test_exit(void)
{
	misc_deregister(&test_misc);
	kexec_ko_disarm_rehearsal();
	if (block_hotplug)
		cpu_hotplug_enable();
	unregister_restart_handler(&reset_observer);
	platform_driver_unregister(&test_driver);
	platform_device_unregister(test_device);
}

module_init(test_init);
module_exit(test_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QEMU test adapter for the kexec restart rehearsal");
