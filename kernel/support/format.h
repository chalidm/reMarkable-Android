/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RM_SUPPORT_FORMAT_H
#define RM_SUPPORT_FORMAT_H

/* A diagnostic-owned capsule, never a whole-partition pstore backend.
 * All integers are little-endian. The host must first prove this region is
 * outside the ext4 filesystem, empty, backed up, and on the Android slot.
 * Keeping a 4 MiB gap also avoids adjacent filesystem metadata. No resizing.
 */
#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
typedef u32 rmk_u32;
typedef u64 rmk_u64;
#else
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef uint32_t rmk_u32;
typedef uint64_t rmk_u64;
#endif

#define RMK_OFFSET (1024ULL * 1024 * 1024)
#define RMK_SIZE (4U * 1024 * 1024)
#define RMK_GAP (4U * 1024 * 1024)
#define RMK_PAGE 4096U
#define RMK_DATA 64U
#define RMK_CRC (RMK_PAGE - 4U)
#define RMK_PAYLOAD (RMK_CRC - RMK_DATA)
#define RMK_FLAG_TEST 1U
#define RMK_FRAME_CLAIM 1U
#define RMK_FRAME_FINAL 2U
#define RMK_FRAME_LOST 4U
#define RMK_HEADER_MAGIC "RMKRARM1"
#define RMK_FRAME_MAGIC "RMKRLOG1"

/* Shared with host regression tests: accept exactly one supported root=.
 * The numeric lengths of device names must never be hand-counted. */
static inline unsigned int rmk_root_partition(const char *p)
{
	unsigned int found = 0, part = 0;
	while (*p) {
		const char *end;
		size_t len;
		while (*p == ' ') ++p;
		end = strchr(p, ' ');
		if (!end) end = p + strlen(p);
		len = end - p;
		if (len >= 5 && !memcmp(p, "root=", 5)) {
			++found;
			if (len == sizeof("root=/dev/mmcblk0p2") - 1) {
				if (!memcmp(p, "root=/dev/mmcblk0p2", len)) part = 2;
				if (!memcmp(p, "root=/dev/mmcblk0p3", len)) part = 3;
			}
		}
		p = end;
	}
	return found == 1 ? part : 0;
}

static inline rmk_u32 rmk_u32le(const unsigned char *p)
{
	return (rmk_u32)p[0] | (rmk_u32)p[1] << 8 |
	       (rmk_u32)p[2] << 16 | (rmk_u32)p[3] << 24;
}
static inline rmk_u64 rmk_u64le(const unsigned char *p)
{
	return rmk_u32le(p) | (rmk_u64)rmk_u32le(p + 4) << 32;
}
static inline void rmk_put32(unsigned char *p, rmk_u32 n)
{
	unsigned int i;
	for (i = 0; i < 4; ++i) p[i] = n >> (8 * i);
}
static inline void rmk_put64(unsigned char *p, rmk_u64 n)
{
	rmk_put32(p, n); rmk_put32(p + 4, n >> 32);
}
static inline rmk_u32 rmk_crc(rmk_u32 seed, const unsigned char *p,
			    size_t size, rmk_u32 polynomial)
{
	unsigned int bit;
	while (size--) {
		seed ^= *p++;
		for (bit = 0; bit < 8; ++bit)
			seed = (seed >> 1) ^ (polynomial & (0U - (seed & 1)));
	}
	return seed;
}
static inline rmk_u32 rmk_page_crc(const unsigned char *p)
{
	return ~rmk_crc(~0U, p, RMK_CRC, 0xedb88320U);
}
static inline int rmk_zero(const unsigned char *p, size_t n)
{
	while (n--) if (*p++) return 0;
	return 1;
}
static inline int rmk_ext4(const unsigned char *sb, rmk_u64 partition_size,
			   rmk_u64 *filesystem_size)
{
	rmk_u64 blocks, block_size;
	rmk_u32 shift = rmk_u32le(sb + 0x18);
	/* Require checksummed ext4, a supported 1/2/4 KiB block size, and
	 * a valid superblock checksum. Never trust an unchecked size field. */
	if (sb[0x38] != 0x53 || sb[0x39] != 0xef || shift > 2 ||
	    !(rmk_u32le(sb + 0x64) & 0x400) || sb[0x175] != 1 ||
	    rmk_crc(~0U, sb, 0x3fc, 0x82f63b78U) != rmk_u32le(sb + 0x3fc))
		return 0;
	block_size = 1024ULL << shift;
	blocks = rmk_u32le(sb + 4);
	if (rmk_u32le(sb + 0x60) & 0x80)
		blocks |= (rmk_u64)rmk_u32le(sb + 0x150) << 32;
	if (blocks < 1024 || blocks > (RMK_OFFSET - RMK_GAP) / block_size ||
	    partition_size < RMK_OFFSET + RMK_SIZE + RMK_GAP)
		return 0;
	*filesystem_size = blocks * block_size;
	return 1;
}
static inline int rmk_header_ok(const unsigned char *h, const unsigned char *sb,
			       rmk_u64 size, unsigned int part)
{
	rmk_u64 fs_size;
	return (part == 2 || part == 3) && rmk_ext4(sb, size, &fs_size) &&
		!memcmp(h, RMK_HEADER_MAGIC, 8) && rmk_u32le(h + 8) == 1 &&
		!(rmk_u32le(h + 12) & ~RMK_FLAG_TEST) &&
		rmk_u32le(h + 16) == part && rmk_u64le(h + 24) == size &&
		rmk_u64le(h + 32) == fs_size && !memcmp(h + 40, sb + 0x68, 16) &&
		!rmk_zero(h + 56, 16) && rmk_zero(h + 20, 4) &&
		rmk_zero(h + 72, RMK_CRC - 72) &&
		rmk_u32le(h + RMK_CRC) == rmk_page_crc(h);
}
static inline int rmk_frame_ok(const unsigned char *p, const unsigned char *h,
			      unsigned int sequence)
{
	return !memcmp(p, RMK_FRAME_MAGIC, 8) &&
		rmk_u32le(p + 8) == sequence &&
		!(rmk_u32le(p + 12) & ~7U) &&
		!memcmp(p + 24, h + 56, 16) &&
		rmk_u32le(p + 40) <= RMK_PAYLOAD &&
		rmk_u32le(p + RMK_CRC) == rmk_page_crc(p);
}
#endif
