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

static int status(int device)
{
	struct kexec_ko_info info;
	struct kexec_ko_staged_info image;

	if (ioctl(device, KEXEC_KO_IOC_GET_INFO, &info) == -1) {
		perror("GET_INFO");
		return EXIT_FAILURE;
	}
	printf("ABI version: %u\nHost page shift: %u\nOnline CPUs: %u\n",
	       info.abi_version, info.host_page_shift, info.online_cpus);
	if (ioctl(device, KEXEC_KO_IOC_GET_STAGED, &image) == -1) {
		if (errno == ENOTTY)
			return EXIT_SUCCESS;
		perror("GET_STAGED");
		return EXIT_FAILURE;
	}
	if (image.file_size)
		printf("Staged file bytes: %" PRIu64 "\nStaged Image bytes: %" PRIu64 "\n"
		       "Staged required bytes: %" PRIu64 "\n",
		       (uint64_t)image.file_size, (uint64_t)image.image_size,
		       (uint64_t)image.required_bytes);
	else
		puts("Staged image: none");
	return EXIT_SUCCESS;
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

static int stage(int device, const char *path)
{
	struct kexec_ko_stage_request request = { 0 };
	int ret = EXIT_SUCCESS;

	request.image_fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
	if (request.image_fd == -1) {
		perror(path);
		return EXIT_FAILURE;
	}
	if (ioctl(device, KEXEC_KO_IOC_STAGE_IMAGE, &request) == -1) {
		perror("STAGE_IMAGE");
		ret = EXIT_FAILURE;
	}
	close(request.image_fd);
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

int main(int argc, char **argv)
{
	const char *command = argc > 1 ? argv[1] : "";
	bool takes_image = !strcmp(command, "inspect") || !strcmp(command, "stage");
	int device;
	int ret;

	if ((takes_image && argc != 3) ||
	    (!takes_image && (argc != 2 || (strcmp(command, "status") &&
					   strcmp(command, "discard"))))) {
		fprintf(stderr, "Usage: %s status | inspect IMAGE | stage IMAGE | discard\n", argv[0]);
		return EXIT_FAILURE;
	}
	device = open(KEXEC_KO_DEVICE, O_RDONLY | O_CLOEXEC);
	if (device == -1) {
		perror(KEXEC_KO_DEVICE);
		return EXIT_FAILURE;
	}

	if (!strcmp(command, "status"))
		ret = status(device);
	else if (!strcmp(command, "inspect"))
		ret = inspect(device, argv[2]);
	else if (!strcmp(command, "stage"))
		ret = stage(device, argv[2]);
	else
		ret = discard(device);
	close(device);
	return ret;
}
