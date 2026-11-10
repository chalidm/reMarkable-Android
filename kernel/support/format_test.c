// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include "format.h"

static void seal(unsigned char *p) { rmk_put32(p + RMK_CRC, rmk_page_crc(p)); }
static void seal_sb(unsigned char *p) {
	rmk_put32(p + 0x3fc, rmk_crc(~0U, p, 0x3fc, 0x82f63b78U));
}
int main(int argc, char **argv)
{
	unsigned char sb[1024] = {0}, h[RMK_PAGE] = {0}, p[RMK_PAGE] = {0};
	rmk_u64 size = 0, disk_size = 4ULL * 1024 * 1024 * 1024;
	assert(rmk_root_partition("root=/dev/mmcblk0p3") == 3);
	assert(rmk_root_partition("quiet root=/dev/mmcblk0p2 ro ") == 2);
	assert(rmk_root_partition("  root=/dev/mmcblk0p3 ro") == 3);
	assert(!rmk_root_partition("root=/dev/mmcblk0p"));
	assert(!rmk_root_partition("root=/dev/mmcblk0p30"));
	assert(!rmk_root_partition("root=/dev/mmcblk0p1"));
	assert(!rmk_root_partition("root=PARTUUID=123"));
	assert(!rmk_root_partition("otherroot=/dev/mmcblk0p3"));
	assert(!rmk_root_partition("root=/dev/mmcblk0p3 root=/dev/mmcblk0p2"));
	assert(!rmk_root_partition("root=/dev/mmcblk0p3 root=invalid"));
	assert(!rmk_root_partition(""));
	assert(~rmk_crc(~0U, (const unsigned char *)"123456789", 9, 0xedb88320U) == 0xcbf43926U);
	assert(~rmk_crc(~0U, (const unsigned char *)"123456789", 9, 0x82f63b78U) == 0xe3069283U);
	sb[0x38] = 0x53; sb[0x39] = 0xef; sb[0x175] = 1;
	rmk_put32(sb + 4, 146990); rmk_put32(sb + 0x18, 2);
	rmk_put32(sb + 0x64, 0x400); rmk_put32(sb + 0x60, 0x80);
	memset(sb + 0x68, 0x35, 16); seal_sb(sb);
	assert(rmk_ext4(sb, disk_size, &size) && size == 602071040);
	assert(!rmk_ext4(sb, RMK_OFFSET + RMK_SIZE, &size));
	rmk_put32(sb + 4, 506760); rmk_put32(sb + 0x18, 0); seal_sb(sb);
	assert(rmk_ext4(sb, disk_size, &size) && size == 518922240);
	rmk_put32(sb + 0x18, 32); seal_sb(sb); assert(!rmk_ext4(sb, disk_size, &size));
	rmk_put32(sb + 4, 146990); rmk_put32(sb + 0x18, 2); seal_sb(sb);
	assert(rmk_ext4(sb, disk_size, &size) && size == 602071040);
	memcpy(h, RMK_HEADER_MAGIC, 8); rmk_put32(h + 8, 1);
	rmk_put32(h + 16, 3); rmk_put64(h + 24, disk_size); rmk_put64(h + 32, size);
	memcpy(h + 40, sb + 0x68, 16); memset(h + 56, 0x52, 16); seal(h);
	assert(rmk_header_ok(h, sb, disk_size, 3));
	assert(!rmk_header_ok(h, sb, disk_size, 2));
	assert(!rmk_header_ok(h, sb, disk_size, 1));
	assert(!rmk_header_ok(h, sb, disk_size - 4096, 3));
	h[50] ^= 1; seal(h); assert(!rmk_header_ok(h, sb, disk_size, 3));
	h[50] ^= 1; seal(h);
	h[12] = 2; seal(h); assert(!rmk_header_ok(h, sb, disk_size, 3));
	h[12] = RMK_FLAG_TEST; seal(h); assert(rmk_header_ok(h, sb, disk_size, 3));
	h[80] = 1; seal(h); assert(!rmk_header_ok(h, sb, disk_size, 3));
	h[80] = 0; seal(h);
	h[RMK_CRC] ^= 1; assert(!rmk_header_ok(h, sb, disk_size, 3)); seal(h);
	sb[0] ^= 1; assert(!rmk_header_ok(h, sb, disk_size, 3)); sb[0] ^= 1;
	rmk_put32(sb + 4, RMK_OFFSET / 4096); seal_sb(sb);
	assert(!rmk_ext4(sb, disk_size, &size));
	rmk_put32(sb + 4, 146990); rmk_put32(sb + 0x150, 0xffffffffU); seal_sb(sb);
	assert(!rmk_ext4(sb, disk_size, &size));
	rmk_put32(sb + 0x150, 0); seal_sb(sb);
	memcpy(p, RMK_FRAME_MAGIC, 8); rmk_put32(p + 8, 1);
	rmk_put32(p + 12, RMK_FRAME_CLAIM); memcpy(p + 24, h + 56, 16); seal(p);
	assert(rmk_frame_ok(p, h, 1)); assert(!rmk_frame_ok(p, h, 2));
	p[24] ^= 1; seal(p); assert(!rmk_frame_ok(p, h, 1)); p[24] ^= 1;
	rmk_put32(p + 40, RMK_PAYLOAD + 1); seal(p); assert(!rmk_frame_ok(p, h, 1));
	rmk_put32(p + 40, 4); memcpy(p + RMK_DATA, "test", 4); seal(p);
	assert(rmk_frame_ok(p, h, 1)); p[RMK_DATA] ^= 1; assert(!rmk_frame_ok(p, h, 1));
	if (argc == 2) {
		FILE *f = fopen(argv[1], "rb");
		assert(f && fseek(f, 1024, SEEK_SET) == 0 && fread(sb, 1, 1024, f) == 1024);
		assert(rmk_ext4(sb, disk_size, &size)); fclose(f);
		printf("actual stock-image ext4 checksum and bounds validated: %llu bytes\n", (unsigned long long)size);
	}
	puts("kernel capsule format checks passed");
	return 0;
}
