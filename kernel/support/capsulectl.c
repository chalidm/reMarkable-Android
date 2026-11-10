// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "format.h"
#ifndef RMK_DEVICE_FAMILY
#define RMK_DEVICE_FAMILY "ferrari"
#endif
/* The Android kernel release of the selected stock base (config/stock). */
#if !defined(RMK_HOST_TEST) && !defined(RMK_ANDROID_KERNEL_RELEASE)
#error "Build with -DRMK_ANDROID_KERNEL_RELEASE from the selected stock base"
#endif

static void fail(const char *message)
{
	fprintf(stderr, "kernel capsule: %s\n", message);
	exit(1);
}
static void get(int fd, void *p, size_t n, rmk_u64 off)
{
	if (pread(fd, p, n, off) != (ssize_t)n) fail("short read");
}
static void put(int fd, const void *p, size_t n, rmk_u64 off)
{
	if (off < RMK_OFFSET || off + n > RMK_OFFSET + RMK_SIZE)
		fail("write outside capsule rejected");
	if (pwrite(fd, p, n, off) != (ssize_t)n || fsync(fd))
		fail("durable write failed; preserve capsule for recovery");
}
static void nonce_from_hex(const char *s, unsigned char nonce[16])
{
	unsigned int i;
	if (strlen(s) != 32) fail("invalid attempt token");
	for (i = 0; i < 16; ++i) {
		char pair[3] = {s[2*i], s[2*i+1], 0}, *end;
		if (strspn(pair, "0123456789abcdef") != 2) fail("invalid attempt token");
		nonce[i] = strtoul(pair, &end, 16);
	}
	if (rmk_zero(nonce, 16)) fail("empty attempt token");
}

/* The caller must mount the inactive Android root read-only in its private
 * namespace. openat2 prevents a crafted tablet from escaping this root. */
static void verify_android(const char *path, dev_t target, unsigned int part)
{
#ifdef RMK_HOST_TEST
	(void)path; (void)target; (void)part;
#else
	struct stat st, running;
	struct statvfs vfs;
	struct open_how how = { .flags = O_RDONLY | O_CLOEXEC,
		.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS };
	char env[4097], slot[32], stock[32];
	int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), fd;
	ssize_t n;
	if (dir < 0 || fstat(dir, &st) || st.st_dev != target || st.st_ino != 2 || stat("/", &running) ||
	    running.st_dev == target || fstatvfs(dir, &vfs) || !(vfs.f_flag & ST_RDONLY))
		fail("need the inactive Android root, mounted read-only from healthy stock");
	fd = syscall(SYS_openat2, dir, "etc/remarkable-android/device.env", &how, sizeof(how));
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid || st.st_gid ||
	    (st.st_mode & 0777) != 0600 ||
	    st.st_nlink != 1 || st.st_size <= 0 || st.st_size > 4096)
		fail("Android identity is missing or unsafe");
	n = read(fd, env, sizeof(env) - 1);
	if (n != st.st_size) fail("Android identity read failed");
	env[n] = 0;
	snprintf(slot, sizeof(slot), "RM_ANDROID_SLOT='%c'\n", part == 2 ? 'a' : 'b');
	snprintf(stock, sizeof(stock), "RM_STOCK_SLOT='%c'\n", part == 2 ? 'b' : 'a');
	if (!strstr(env, "RM_DEVICE_FAMILY='" RMK_DEVICE_FAMILY "'\n") || !strstr(env, slot) ||
	    !strstr(env, stock) ||
	    !strstr(env, "RM_ANDROID_KERNEL_RELEASE='" RMK_ANDROID_KERNEL_RELEASE "'\n"))
		fail("Android target does not match the supported kernel and slots");
	close(fd); close(dir);
#endif
}

int main(int argc, char **argv)
{
	unsigned char *page, *header, *first, nonce[16];
	struct stat st;
	rmk_u64 size, fs_size;
	unsigned int part, i, frames = 0;
	int fd, mutating, final = 0, invalid = 0;
	const char *mode;
	if (argc < 3) fail("usage: inspect|read DEVICE; arm|disarm DEVICE ANDROID_ROOT TOKEN [test-before-init]");
	mode = argv[1];
	mutating = !strcmp(mode, "arm") || !strcmp(mode, "disarm");
	if (!mutating && strcmp(mode, "read") && strcmp(mode, "inspect") && strcmp(mode, "dump")) fail("unknown operation");
	if ((!mutating && argc != (!strcmp(mode, "dump") ? 4 : 3)) ||
	    (mutating && argc != 5 && argc != 6)) fail("invalid arguments");
	if (argc == 6 && (strcmp(mode, "arm") || strcmp(argv[5], "test-before-init"))) fail("invalid test mode");
#ifdef RMK_HOST_TEST
	part = 3;
	fd = open(argv[2], (mutating ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1)
		fail("host test only accepts a private regular fixture");
	size = st.st_size;
#else
	if (!strcmp(argv[2], "/dev/mmcblk0p2")) part = 2;
	else if (!strcmp(argv[2], "/dev/mmcblk0p3")) part = 3;
	else fail("only Android root partitions p2/p3 are supported");
	fd = open(argv[2], (mutating ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) ||
	    major(st.st_rdev) != 179 || minor(st.st_rdev) != part ||
	    ioctl(fd, BLKGETSIZE64, &size)) fail("invalid eMMC root partition");
#endif
	if (posix_memalign((void **)&page, RMK_PAGE, RMK_PAGE) ||
	    posix_memalign((void **)&header, RMK_PAGE, RMK_PAGE) ||
	    posix_memalign((void **)&first, RMK_PAGE, RMK_PAGE)) fail("allocation failed");
	get(fd, first, RMK_PAGE, 0);
	if (!rmk_ext4(first + 1024, size, &fs_size))
		fail("no safe capsule space outside the checksummed Android filesystem; no resizing performed");
	get(fd, header, RMK_PAGE, RMK_OFFSET);
	if (mutating) {
		verify_android(argv[3], st.st_rdev, part);
		nonce_from_hex(argv[4], nonce);
	}
	if (!strcmp(mode, "arm")) {
		for (i = 0; i < RMK_SIZE / RMK_PAGE; ++i) {
			get(fd, page, RMK_PAGE, RMK_OFFSET + (rmk_u64)i * RMK_PAGE);
			if (!rmk_zero(page, RMK_PAGE)) fail("region is not empty; refusing to overwrite it");
		}
		memset(header, 0, RMK_PAGE);
		memcpy(header, RMK_HEADER_MAGIC, 8);
		rmk_put32(header + 8, 1); rmk_put32(header + 12, argc == 6 ? RMK_FLAG_TEST : 0);
		rmk_put32(header + 16, part); rmk_put64(header + 24, size);
		rmk_put64(header + 32, fs_size);
		memcpy(header + 40, first + 1024 + 0x68, 16);
		memcpy(header + 56, nonce, 16);
		rmk_put32(header + RMK_CRC, rmk_page_crc(header));
		put(fd, header, RMK_PAGE, RMK_OFFSET);
		get(fd, page, RMK_PAGE, RMK_OFFSET);
		if (memcmp(page, header, RMK_PAGE)) fail("arming readback mismatch");
		puts("capsule=armed");
	} else if (!strcmp(mode, "inspect") && rmk_zero(header, RMK_PAGE)) {
		for (i = 1; i < RMK_SIZE / RMK_PAGE; ++i) {
			get(fd, page, RMK_PAGE, RMK_OFFSET + (rmk_u64)i * RMK_PAGE);
			if (!rmk_zero(page, RMK_PAGE)) fail("unowned nonempty region");
		}
		printf("capsule=empty\nfilesystem_bytes=%llu\ncapsule_offset=%llu\ncapsule_bytes=%u\n",
		       (unsigned long long)fs_size, (unsigned long long)RMK_OFFSET, RMK_SIZE);
	} else {
		if (!rmk_header_ok(header, first + 1024, size, part)) fail("invalid capsule owner header");
		if (!strcmp(mode, "dump")) {
			nonce_from_hex(argv[3], nonce);
			if (memcmp(header + 56, nonce, 16)) fail("attempt token mismatch");
			/* Private pipe to the trusted on-device Rust normalizer. Never
			 * connect raw capsule bytes to the report upload transport. */
			for (i = 0; i < RMK_SIZE / RMK_PAGE; ++i) {
				get(fd, page, RMK_PAGE, RMK_OFFSET + (rmk_u64)i * RMK_PAGE);
				if (fwrite(page, 1, RMK_PAGE, stdout) != RMK_PAGE) fail("output write failed");
			}
		} else if (!strcmp(mode, "disarm")) {
			if (memcmp(header + 56, nonce, 16)) fail("attempt token mismatch");
			/* The caller must durably save the recovered evidence before
			 * requesting deletion. Clear the owner header LAST; recovery can
			 * safely retry after a failed or interrupted cleanup. */
			memset(page, 0, RMK_PAGE);
			for (i = 1; i < RMK_SIZE / RMK_PAGE; ++i)
				put(fd, page, RMK_PAGE, RMK_OFFSET + (rmk_u64)i * RMK_PAGE);
			put(fd, page, RMK_PAGE, RMK_OFFSET);
			puts("capsule=removed");
		} else {
			for (i = 1; i < RMK_SIZE / RMK_PAGE; ++i) {
				get(fd, page, RMK_PAGE, RMK_OFFSET + (rmk_u64)i * RMK_PAGE);
				if (rmk_zero(page, RMK_PAGE)) break;
				if (!rmk_frame_ok(page, header, i)) { invalid = 1; break; }
				++frames;
				if (!strcmp(mode, "read") &&
				    fwrite(page + RMK_DATA, 1, rmk_u32le(page + 40), stdout) != rmk_u32le(page + 40))
					fail("output write failed");
				if (rmk_u32le(page + 12) & RMK_FRAME_FINAL) { final = 1; break; }
			}
			if (!strcmp(mode, "inspect"))
				printf("capsule=%s\nframes=%u\ntrailing_invalid=%d\npre_emmc_retention=unavailable\n",
				       final ? "complete" : frames ? "partial" : invalid ? "torn_claim" : "armed_no_capture",
				       frames, invalid);
		}
	}
	if (fflush(stdout)) fail("output flush failed");
	close(fd); free(page); free(first); free(header);
	return 0;
}
