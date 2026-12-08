// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kexec_ko_ioctl.h"

static int physical_status(int device)
{
	struct kexec_ko_physical_info physical;

	if (ioctl(device, KEXEC_KO_IOC_GET_PHYSICAL, &physical) == -1) {
		if (errno == ENOTTY)
			return EXIT_SUCCESS;
		perror("GET_PHYSICAL");
		return EXIT_FAILURE;
	}
	if (!physical.bytes) {
		puts("Physical preparation: none");
		return EXIT_SUCCESS;
	}
	printf("Allocator: %s\n", physical.allocator == KEXEC_KO_ALLOC_DISPLAY ?
	       "qcom,display" : "System RAM");
	printf("Owned bytes: %" PRIu64 " at 0x%" PRIx64 "\n"
	       "Image at: 0x%" PRIx64 " (CRC32: %08" PRIx32 ")\n"
	       "DTB at: 0x%" PRIx64 " (%" PRIu64 " bytes, CRC32: %08" PRIx32 ")\n",
	       (uint64_t)physical.bytes, (uint64_t)physical.base,
	       (uint64_t)physical.image_at, physical.image_crc32, (uint64_t)physical.dtb_at,
	       (uint64_t)physical.dtb_size, physical.dtb_crc32);
	if (physical.initrd_at)
		printf("initrd at: 0x%" PRIx64 " (CRC32: %08" PRIx32 ")\n",
		       (uint64_t)physical.initrd_at, physical.initrd_crc32);
	return EXIT_SUCCESS;
}

static int el1_status(int device, bool optional)
{
	struct kexec_ko_el1_info el1;

	if (ioctl(device, KEXEC_KO_IOC_GET_EL1, &el1) == -1) {
		if (optional && errno == ENOTTY)
			return EXIT_SUCCESS;
		perror("GET_EL1");
		return EXIT_FAILURE;
	}
	if (!el1.control_size) {
		puts("EL1 handoff plan: none");
		return EXIT_SUCCESS;
	}
	printf("EL1 control page: 0x%" PRIx64 " (%" PRIu32 " code bytes)\n"
	       "EL1 idmap TTBR0: 0x%" PRIx64 "\n"
	       "EL1 empty TTBR0: 0x%" PRIx64 "\n"
	       "EL1 TCR: 0x%" PRIx64 "\n"
	       "EL1 Image entry: 0x%" PRIx64 "\n"
	       "EL1 DTB: 0x%" PRIx64 "\n",
	       (uint64_t)el1.control_at, el1.control_size, (uint64_t)el1.ttbr0,
	       (uint64_t)el1.empty_ttbr0, (uint64_t)el1.tcr,
	       (uint64_t)el1.image_at, (uint64_t)el1.dtb_at);
	return EXIT_SUCCESS;
}

static int plan_el1(int device)
{
	if (ioctl(device, KEXEC_KO_IOC_PLAN_EL1, 0) == -1) {
		perror("PLAN_EL1");
		return EXIT_FAILURE;
	}
	return el1_status(device, false);
}

static int status(int device)
{
	struct kexec_ko_info info;
	struct kexec_ko_arm64_info arm64;
	struct kexec_ko_bundle_info bundle;
	bool bundle_supported = true;

	if (ioctl(device, KEXEC_KO_IOC_GET_INFO, &info) == -1) {
		perror("GET_INFO");
		return EXIT_FAILURE;
	}
	printf("ABI version: %u\nHost page shift: %u\nOnline CPUs: %u\n",
	       info.abi_version, info.host_page_shift, info.online_cpus);
	if (ioctl(device, KEXEC_KO_IOC_GET_ARM64, &arm64) == 0)
		printf("Kernel exception level: EL%u\n", arm64.current_el);
	else if (errno != ENOTTY) {
		perror("GET_ARM64");
		return EXIT_FAILURE;
	}
	if (ioctl(device, KEXEC_KO_IOC_GET_BUNDLE, &bundle) == -1) {
		if (errno != ENOTTY) {
			perror("GET_BUNDLE");
			return EXIT_FAILURE;
		}
		bundle_supported = false;
		if (ioctl(device, KEXEC_KO_IOC_GET_STAGED, &bundle.image) == -1) {
			if (errno == ENOTTY)
				return EXIT_SUCCESS;
			perror("GET_STAGED");
			return EXIT_FAILURE;
		}
	}
	if (bundle.image.file_size) {
		printf("Staged file bytes: %" PRIu64 "\nStaged Image bytes: %" PRIu64 "\n"
		       "Staged required bytes: %" PRIu64 "\n",
		       (uint64_t)bundle.image.file_size, (uint64_t)bundle.image.image_size,
		       (uint64_t)bundle.image.required_bytes);
		if (bundle_supported)
			printf("Staged DTB bytes: %" PRIu64 "\nStaged initrd bytes: %" PRIu64 "\n",
			       (uint64_t)bundle.dtb_size, (uint64_t)bundle.initrd_size);
	} else {
		puts("Staged image: none");
	}
	if (physical_status(device) != EXIT_SUCCESS)
		return EXIT_FAILURE;
	return el1_status(device, true);
}

static int read_image(const char *path, struct kexec_ko_image_info *image)
{
	FILE *file;
	struct stat statbuf;
	int ret = EXIT_FAILURE;

	file = fopen(path, "rb");
	if (!file) {
		perror(path);
		return ret;
	}
	if (fstat(fileno(file), &statbuf) == -1) {
		perror(path);
		goto out;
	}
	if (!S_ISREG(statbuf.st_mode) || statbuf.st_size < (off_t)sizeof(image->header)) {
		fprintf(stderr, "%s: expected a regular file with a complete ARM64 Image header\n", path);
		goto out;
	}
	if (fread(image->header, 1, sizeof(image->header), file) != sizeof(image->header)) {
		fprintf(stderr, "%s: could not read the ARM64 Image header\n", path);
		goto out;
	}
	image->file_size = statbuf.st_size;
	ret = EXIT_SUCCESS;
out:
	fclose(file);
	return ret;
}

static int inspect(int device, const char *path)
{
	struct kexec_ko_image_info image = { 0 };

	if (read_image(path, &image) != EXIT_SUCCESS)
		return EXIT_FAILURE;
	if (ioctl(device, KEXEC_KO_IOC_INSPECT_IMAGE, &image) == -1) {
		perror("INSPECT_IMAGE");
		return EXIT_FAILURE;
	}
	printf("File bytes: %" PRIu64 "\nImage bytes: %" PRIu64 "\n"
	       "Required bytes: %" PRIu64 "\nText offset: 0x%" PRIx64 "\n"
	       "Image flags: 0x%" PRIx64 "\nImage page shift: %u\n",
	       (uint64_t)image.file_size, (uint64_t)image.image_size,
	       (uint64_t)image.required_bytes, (uint64_t)image.text_offset,
	       (uint64_t)image.flags, image.image_page_shift);
	return EXIT_SUCCESS;
}

static int stage(int device, int count, char **paths)
{
	struct kexec_ko_bundle_request bundle = {
		.image_fd = -1,
		.dtb_fd = -1,
		.initrd_fd = -1,
	};
	__s32 *fds[] = { &bundle.image_fd, &bundle.dtb_fd, &bundle.initrd_fd };
	struct kexec_ko_stage_request request;
	int opened = 0;
	int ret = EXIT_FAILURE;

	while (opened < count) {
		*fds[opened] = open(paths[opened], O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
		if (*fds[opened] == -1) {
			perror(paths[opened]);
			goto out;
		}
		opened++;
	}
	if (count == 1) {
		request = (struct kexec_ko_stage_request){ .image_fd = bundle.image_fd };
		if (ioctl(device, KEXEC_KO_IOC_STAGE_IMAGE, &request) == -1) {
			perror("STAGE_IMAGE");
			goto out;
		}
	} else if (ioctl(device, KEXEC_KO_IOC_STAGE_BUNDLE, &bundle) == -1) {
		perror("STAGE_BUNDLE");
		goto out;
	}
	ret = EXIT_SUCCESS;
out:
	while (opened)
		close(*fds[--opened]);
	return ret;
}

static int discard(int device)
{
	if (ioctl(device, KEXEC_KO_IOC_DISCARD_IMAGE, 0) == -1) {
		perror("DISCARD_IMAGE");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

static int reservations(int device)
{
	struct kexec_ko_reservation entry = { 0 };

	while (ioctl(device, KEXEC_KO_IOC_GET_RESERVATION, &entry) == 0) {
		printf("/reserved-memory/%s 0x%" PRIx64 " 0x%" PRIx64 "\n",
		       entry.name, (uint64_t)entry.base, (uint64_t)entry.size);
		entry.index++;
	}
	if (errno == ENOENT)
		return EXIT_SUCCESS;
	perror("GET_RESERVATION");
	return EXIT_FAILURE;
}

static int prepare_physical(int device, bool display)
{
	if (ioctl(device, display ? KEXEC_KO_IOC_PREPARE_DISPLAY : KEXEC_KO_IOC_PREPARE_PHYSICAL,
		  0) == -1) {
		perror(display ? "PREPARE_DISPLAY" : "PREPARE_PHYSICAL");
		return EXIT_FAILURE;
	}
	return physical_status(device);
}

static int release_physical(int device)
{
	if (ioctl(device, KEXEC_KO_IOC_RELEASE_PHYSICAL, 0) == -1) {
		perror("RELEASE_PHYSICAL");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

static int verify_physical(int device)
{
	if (ioctl(device, KEXEC_KO_IOC_VERIFY_PHYSICAL, 0) == -1) {
		perror("VERIFY_PHYSICAL");
		return EXIT_FAILURE;
	}
	puts("Physical contents verified");
	return EXIT_SUCCESS;
}

static int sync_el1(int device)
{
	if (ioctl(device, KEXEC_KO_IOC_SYNC_EL1, 0) == -1) {
		perror("SYNC_EL1");
		return EXIT_FAILURE;
	}
	puts("EL1 buffers verified and synchronized to PoC");
	return EXIT_SUCCESS;
}

static int psci_status(int device)
{
	static const char *const states[] = {
		[KEXEC_KO_PSCI_ON] = "ON",
		[KEXEC_KO_PSCI_OFF] = "OFF",
		[KEXEC_KO_PSCI_ON_PENDING] = "ON_PENDING",
	};
	struct kexec_ko_psci_cpu cpu = { 0 };
	int ret = EXIT_SUCCESS;

	while (ioctl(device, KEXEC_KO_IOC_GET_PSCI_CPU, &cpu) == 0) {
		printf("CPU%u MPIDR=0x%" PRIx64 " Linux=%s PSCI=",
		       cpu.cpu, (uint64_t)cpu.mpidr, cpu.online ? "online" : "offline");
		if (cpu.affinity_state >= 0 &&
		    (size_t)cpu.affinity_state < sizeof(states) / sizeof(*states)) {
			puts(states[cpu.affinity_state]);
		} else {
			printf("ERROR(%" PRId32 ")\n", cpu.affinity_state);
			ret = EXIT_FAILURE;
		}
		cpu.cpu++;
	}
	if (errno == ENOENT && cpu.cpu)
		return ret;
	perror("GET_PSCI_CPU");
	return EXIT_FAILURE;
}

static int check_restart(int device)
{
	struct kexec_ko_restart_info info;

	if (ioctl(device, KEXEC_KO_IOC_CHECK_RESTART, &info) == -1) {
		perror("CHECK_RESTART");
		return EXIT_FAILURE;
	}
	printf("EFI runtime services: %s\n", info.efi_runtime ? "active" : "inactive");
	printf("Restart-prepare handler: %s\n", info.prepare_error ?
	       strerror(-info.prepare_error) : "registration verified");
	printf("Restart handler: %s\n", info.restart_error ?
	       strerror(-info.restart_error) : "registration verified");
	return info.efi_runtime || info.prepare_error || info.restart_error ?
	       EXIT_FAILURE : EXIT_SUCCESS;
}

static int rehearsal(int device, bool arm)
{
	unsigned long command = arm ? KEXEC_KO_IOC_ARM_REHEARSAL : KEXEC_KO_IOC_DISARM_REHEARSAL;

	if (ioctl(device, command, 0) == -1) {
		perror(arm ? "ARM_REHEARSAL" : "DISARM_REHEARSAL");
		return EXIT_FAILURE;
	}
	if (arm)
		puts("Rehearsal armed for reboot target " KEXEC_KO_REHEARSAL_CMD);
	else
		puts("Rehearsal disarmed");
	return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
	const char *command = argc > 1 ? argv[1] : "";
	bool wants_stage = !strcmp(command, "stage");
	bool wants_inspect = !strcmp(command, "inspect");
	bool wants_status = !strcmp(command, "status");
	bool wants_discard = !strcmp(command, "discard");
	bool wants_reservations = !strcmp(command, "reservations");
	bool wants_prepare = !strcmp(command, "prepare");
	bool wants_display = !strcmp(command, "prepare-display");
	bool wants_el1 = !strcmp(command, "plan-el1");
	bool wants_sync = !strcmp(command, "sync-el1");
	bool wants_psci = !strcmp(command, "psci");
	bool wants_restart_check = !strcmp(command, "check-restart");
	bool wants_arm = !strcmp(command, "arm-rehearsal");
	bool wants_disarm = !strcmp(command, "disarm-rehearsal");
	bool wants_release = !strcmp(command, "release");
	bool wants_verify = !strcmp(command, "verify");
	int device;
	int ret;

	if (!((wants_status || wants_discard || wants_reservations ||
	       wants_prepare || wants_display || wants_el1 || wants_sync || wants_psci ||
	       wants_restart_check || wants_arm || wants_disarm || wants_release || wants_verify) &&
	      argc == 2) &&
	    !(wants_inspect && argc == 3) && !(wants_stage && argc >= 3 && argc <= 5)) {
		fprintf(stderr, "Usage: %s status | inspect IMAGE | stage IMAGE [DTB [INITRD]]"
			" | discard | reservations | prepare | prepare-display | plan-el1"
			" | sync-el1 | psci | check-restart | arm-rehearsal | disarm-rehearsal"
			" | verify | release\n",
			argv[0]);
		return EXIT_FAILURE;
	}
	device = open(KEXEC_KO_DEVICE, O_RDONLY | O_CLOEXEC);
	if (device == -1) {
		perror(KEXEC_KO_DEVICE);
		return EXIT_FAILURE;
	}

	if (wants_status)
		ret = status(device);
	else if (wants_inspect)
		ret = inspect(device, argv[2]);
	else if (wants_stage)
		ret = stage(device, argc - 2, argv + 2);
	else if (wants_reservations)
		ret = reservations(device);
	else if (wants_prepare || wants_display)
		ret = prepare_physical(device, wants_display);
	else if (wants_el1)
		ret = plan_el1(device);
	else if (wants_sync)
		ret = sync_el1(device);
	else if (wants_psci)
		ret = psci_status(device);
	else if (wants_restart_check)
		ret = check_restart(device);
	else if (wants_arm || wants_disarm)
		ret = rehearsal(device, wants_arm);
	else if (wants_release)
		ret = release_physical(device);
	else if (wants_verify)
		ret = verify_physical(device);
	else
		ret = discard(device);
	close(device);
	return ret;
}
