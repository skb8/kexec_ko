// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "kexec_ko_ioctl.h"

static void require(int condition, const char *label)
{
	if (condition)
		return;
	fprintf(stderr, "restart-test: %s failed (errno %d)\n", label, errno);
	exit(EXIT_FAILURE);
}

int main(int argc, char **argv)
{
	const char *module_args;
	int fd;

	require(argc == 2, "scenario argument");
	module_args = !strcmp(argv[1], "blocked") ? "block_hotplug=1" : "";
	require(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0, "mount devtmpfs");
	fd = open("/restart-test.ko", O_RDONLY | O_CLOEXEC);
	require(fd >= 0, "open module");
	require(syscall(SYS_finit_module, fd, module_args, 0) == 0, "load module");
	close(fd);

	fd = open(KEXEC_KO_DEVICE, O_RDONLY | O_CLOEXEC);
	require(fd >= 0, "open test device");
	require(ioctl(fd, KEXEC_KO_IOC_ARM_REHEARSAL, 0) == 0, "arm");
	require(ioctl(fd, KEXEC_KO_IOC_ARM_REHEARSAL, 0) == -1 && errno == EBUSY, "duplicate arm");
	if (!strcmp(argv[1], "disarmed"))
		require(ioctl(fd, KEXEC_KO_IOC_DISARM_REHEARSAL, 0) == 0, "disarm");
	close(fd);

	sync();
	if (!strcmp(argv[1], "untagged"))
		syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
			LINUX_REBOOT_CMD_RESTART, NULL);
	else
		syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
			LINUX_REBOOT_CMD_RESTART2, KEXEC_KO_REHEARSAL_CMD);
	require(0, "reboot");
	return EXIT_FAILURE;
}
