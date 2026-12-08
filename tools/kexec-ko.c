// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <inttypes.h>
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

	if (ioctl(device, KEXEC_KO_IOC_GET_INFO, &info) == -1) {
		perror("GET_INFO");
		return EXIT_FAILURE;
	}
	printf("ABI version: %u\nHost page shift: %u\nOnline CPUs: %u\n",
	       info.abi_version, info.host_page_shift, info.online_cpus);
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

int main(int argc, char **argv)
{
	int device;
	int ret;

	if ((argc != 2 || strcmp(argv[1], "status")) &&
	    (argc != 3 || strcmp(argv[1], "inspect"))) {
		fprintf(stderr, "Usage: %s status | inspect IMAGE\n", argv[0]);
		return EXIT_FAILURE;
	}
	device = open(KEXEC_KO_DEVICE, O_RDONLY | O_CLOEXEC);
	if (device == -1) {
		perror(KEXEC_KO_DEVICE);
		return EXIT_FAILURE;
	}

	ret = argc == 2 ? status(device) : inspect(device, argv[2]);
	close(device);
	return ret;
}
