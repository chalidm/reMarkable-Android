// SPDX-License-Identifier: GPL-2.0-only
/* Diagnostic build only. No userspace, filesystem mount, reserved RAM,
 * bootloader, PMIC, or reset-register dependency. This is NOT a panic-safe
 * MMC driver: the last completed, checksummed write is the retained evidence.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/panic.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include "rm_support_format.h"

void rm_support_before_userspace(void);

static unsigned char header[RMK_PAGE];
static unsigned char superblock[1024];
static struct completion backend_decided;
static struct completion test_flushed;
static bool test_requested, before_init, io_failed, reboot_requested;
static struct task_struct *recorder_task;
static struct file *backing_file;
static struct block_device *backing;
static unsigned int root_part, sequence = 1;

static int capture_reboot(struct notifier_block *block, unsigned long action, void *unused)
{
	pr_info("rm_support: reboot_requested\n");
	WRITE_ONCE(reboot_requested, true);
	/* Best-effort final drain while the block device is still online. A
	 * timeout does not fabricate a final record or a complete capture. */
	wait_for_completion_timeout(&test_flushed, msecs_to_jiffies(2000));
	return NOTIFY_DONE;
}
static struct notifier_block reboot_notifier = { .notifier_call = capture_reboot };

/* Match only the real root partition named by the bootloader. Do not infer
 * a slot from filenames or use a default root when the command line differs. */
static int find_partition(struct device *dev, const void *unused)
{
	char expected[16];
	snprintf(expected, sizeof(expected), "mmcblk0p%u", root_part);
	return !strcmp(dev_name(dev), expected);
}

static int page_io(unsigned char *buffer, rmk_u64 offset, bool write)
{
	struct page *page;
	struct bio *bio;
	int result;

	if (offset & (RMK_PAGE - 1)) return -EINVAL;
	/* All writes must be contained in the already authenticated capsule.
	 * The only non-capsule read is the first page (ext4 superblock). */
	if (write && (offset < RMK_OFFSET + RMK_PAGE ||
		      offset > RMK_OFFSET + RMK_SIZE - RMK_PAGE))
		return -EPERM;
	page = alloc_page(GFP_KERNEL);
	if (!page) return -ENOMEM;
	if (write) memcpy(page_address(page), buffer, RMK_PAGE);
	bio = bio_alloc(backing, 1, write ? REQ_OP_WRITE | REQ_SYNC | REQ_FUA :
			REQ_OP_READ, GFP_KERNEL);
	if (!bio) { __free_page(page); return -ENOMEM; }
	bio->bi_iter.bi_sector = offset >> 9;
	if (bio_add_page(bio, page, RMK_PAGE, 0) != RMK_PAGE) {
		bio_put(bio); __free_page(page); return -EIO;
	}
	result = submit_bio_wait(bio);
	if (!result && write) result = blkdev_issue_flush(backing);
	if (!result && !write) memcpy(buffer, page_address(page), RMK_PAGE);
	bio_put(bio);
	__free_page(page);
	return result;
}

static int write_frame(unsigned char *page, size_t len, unsigned int flags)
{
	unsigned char *check;
	rmk_u64 size;
	int ret;

	if (sequence >= RMK_SIZE / RMK_PAGE || len > RMK_PAYLOAD) return -ENOSPC;
	/* Revalidate the current on-disk ext4 geometry before every write.
	 * A resize, filesystem replacement, or changed superblock fails closed. */
	check = kmalloc(RMK_PAGE, GFP_KERNEL);
	if (!check) return -ENOMEM;
	ret = page_io(check, 0, false);
	size = bdev_nr_bytes(backing);
	if (!ret && !rmk_header_ok(header, check + 1024, size, root_part)) ret = -ESTALE;
	kfree(check);
	if (ret) return ret;
	memcpy(page, RMK_FRAME_MAGIC, 8);
	rmk_put32(page + 8, sequence);
	rmk_put32(page + 12, flags);
	rmk_put64(page + 16, ktime_get_boottime_ns() / NSEC_PER_MSEC);
	memcpy(page + 24, header + 56, 16);
	rmk_put32(page + 40, len);
	rmk_put32(page + RMK_CRC, rmk_page_crc(page));
	ret = page_io(page, RMK_OFFSET + (rmk_u64)sequence * RMK_PAGE, true);
	if (!ret) ++sequence;
	return ret;
}

static int recorder(void *unused)
{
	struct device *dev = NULL;
	struct kmsg_dump_iter iter = {0}, latest;
	unsigned char *page;
	unsigned long deadline = jiffies + msecs_to_jiffies(30000);
	u64 end;
	int ret = -ENODEV;
	bool finish = false;

	page = kzalloc(RMK_PAGE, GFP_KERNEL);
	if (!page) goto decided;
	do {
		if (class_is_registered(&block_class))
			dev = class_find_device(&block_class, NULL, NULL, find_partition);
		if (dev) break;
		msleep(20);
	} while (time_before(jiffies, deadline));
	if (!dev) goto free_page;
	backing_file = bdev_file_open_by_dev(dev->devt,
			BLK_OPEN_READ | BLK_OPEN_WRITE, NULL, NULL);
	put_device(dev);
	if (IS_ERR(backing_file)) { ret = PTR_ERR(backing_file); goto free_page; }
	backing = file_bdev(backing_file);
	if (bdev_read_only(backing) || bdev_logical_block_size(backing) != 512 ||
	    bdev_nr_bytes(backing) < RMK_OFFSET + RMK_SIZE + RMK_GAP) goto close;
	ret = page_io(page, 0, false);
	if (ret) goto close;
	memcpy(superblock, page + 1024, sizeof(superblock));
	ret = page_io(header, RMK_OFFSET, false);
	if (ret) goto close;
	if (!rmk_header_ok(header, superblock, bdev_nr_bytes(backing), root_part)) {
		ret = -EINVAL; goto close;
	}
	/* One boot only. Even an incomplete/torn claim is evidence and must not
	 * be overwritten by an automatic retry of the diagnostic kernel. */
	ret = page_io(page, RMK_OFFSET + RMK_PAGE, false);
	if (ret || !rmk_zero(page, RMK_PAGE)) { ret = -EALREADY; goto close; }
	memset(page, 0, RMK_PAGE);
	ret = write_frame(page, 0, RMK_FRAME_CLAIM);
	if (ret) goto close;
	WRITE_ONCE(test_requested, !!(rmk_u32le(header + 12) & RMK_FLAG_TEST));
	pr_info("rm_support: storage_ready; pre_storage_retention=unavailable\n");
	rm_support_enable_devkmsg();
	register_reboot_notifier(&reboot_notifier);
	complete_all(&backend_decided);
	pr_info("rm_support: recorder_revision=r13; window_seconds=600\n");
	end = ktime_get_boottime_ns() + 600ULL * NSEC_PER_SEC;
	while (ktime_get_boottime_ns() < end && !finish) {
		size_t len = 0, n;
		unsigned int flags = 0;
		memset(page, 0, RMK_PAGE);
		/* Refresh the snapshot end without rewinding records already saved. */
		kmsg_dump_rewind(&latest);
		if (iter.cur_seq < latest.cur_seq) {
			iter.cur_seq = latest.cur_seq;
			flags |= RMK_FRAME_LOST;
		}
		iter.next_seq = latest.next_seq;
		while (RMK_PAYLOAD - len >= 2048) {
			u64 previous = iter.cur_seq;
			struct kmsg_dump_iter peek = iter;
			size_t required = 0;
			/* Multiline printk records gain a prefix on every line. Check
			 * their formatted size before consuming them: a prefix-expanded
			 * record must never be silently shortened at a page boundary. */
			if (!kmsg_dump_get_line(&peek, true, NULL, 0, &required)) break;
			if (required > RMK_PAYLOAD - len) {
				if (len) break; /* Retry on an empty page. */
				flags |= RMK_FRAME_LOST; /* Oversized single record. */
			}
			if (!kmsg_dump_get_line(&iter, true, page + RMK_DATA + len,
					       RMK_PAYLOAD - len, &n)) break;
			if (iter.cur_seq > previous + 1) flags |= RMK_FRAME_LOST;
			len += n;
		}
		finish = ((READ_ONCE(test_requested) && READ_ONCE(before_init)) ||
			 READ_ONCE(reboot_requested)) && iter.cur_seq >= iter.next_seq;
		if (finish) flags |= RMK_FRAME_FINAL;
		if (len || flags) {
			ret = write_frame(page, len, flags);
			if (ret) break;
		}
		/* Drain an existing backlog without adding 100 ms per page. */
		if (!finish && iter.cur_seq >= iter.next_seq) msleep(100);
		else cond_resched();
	}
	if (!ret && !finish && sequence < RMK_SIZE / RMK_PAGE) {
		memset(page, 0, RMK_PAGE);
		ret = write_frame(page, 0, RMK_FRAME_FINAL);
	}
	WRITE_ONCE(io_failed, ret != 0);
	complete_all(&test_flushed);
close:
	fput(backing_file);
free_page:
	kfree(page);
decided:
	if (ret) pr_info("rm_support: recorder_stopped error=%d\n", ret);
	complete_all(&backend_decided);
	return 0;
}

/* Called before the first userspace exec, after normal kernel/root setup.
 * Test injection is armed explicitly in a validated one-shot header; it is
 * never inferred from an error or enabled in an ordinary support attempt. */
void rm_support_before_userspace(void)
{
	if (!recorder_task) return;
	if (!wait_for_completion_timeout(&backend_decided, msecs_to_jiffies(5000))) {
		pr_info("rm_support: before_userspace; storage_not_ready\n");
		return;
	}
	pr_info("rm_support: before_userspace\n");
	if (!READ_ONCE(test_requested)) return;
	pr_info("rm_support: controlled_failure_before_userspace\n");
	WRITE_ONCE(before_init, true);
	if (!wait_for_completion_timeout(&test_flushed, msecs_to_jiffies(5000)) ||
	    READ_ONCE(io_failed)) {
		pr_info("rm_support: test_injection_cancelled; durable_write_unconfirmed\n");
		return;
	}
	/* Test-only recovery. Normal attempts retain the port's panic policy. */
	panic_timeout = 3;
	panic("rm_support: controlled failure after durable pre-userspace capture");
}

static int __init rm_support_init(void)
{
	const char *model;
	const char *fit;
	const char *family;
	char first_rev, last_rev;
	struct device_node *chosen;
	if (of_property_read_string(of_root, "model", &model)) return 0;
	if (!strcmp(model, "reMarkable Ferrari") && of_machine_is_compatible("fsl,imx8mm")) {
		family = "ferrari"; first_rev = 'c'; last_rev = 'f';
	} else if (!strcmp(model, "reMarkable Chiappa") && of_machine_is_compatible("fsl,imx93")) {
		family = "chiappa"; first_rev = 'f'; last_rev = 'k';
	} else return 0;
	root_part = rmk_root_partition(saved_command_line);
	if (!root_part) return 0;
	chosen = of_find_node_by_path("/chosen");
	if (chosen && !of_property_read_string(chosen, "u-boot,bootconf", &fit)) {
		char expected[48];
		char rev;
		for (rev = first_rev; rev <= last_rev; ++rev) {
			snprintf(expected, sizeof(expected), "conf-freescale_%s-rev-%c.dtb", family, rev);
			if (!strcmp(fit, expected))
				pr_info("rm_support: actual_fit=%s_rev_%c\n", family, rev);
		}
	}
	of_node_put(chosen);
	init_completion(&backend_decided);
	init_completion(&test_flushed);
	recorder_task = kthread_run(recorder, NULL, "rm-support-klog");
	if (IS_ERR(recorder_task)) { recorder_task = NULL; return -ENOMEM; }
	return 0;
}
core_initcall(rm_support_init);
