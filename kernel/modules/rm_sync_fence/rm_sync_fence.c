// SPDX-License-Identifier: GPL-2.0-only
/*
 * Real sync_file fences for the host-consumed Ferrari HWC path.
 *
 * DRM syncobj creation is unsupported by the Paper Pro's etnaviv DRM driver,
 * and the validation-only sw_sync driver would require exposing DEBUG_FS. This misc
 * device provides only the primitive the display bridge needs: create an
 * independently signalable dma_fence, signal it after host acknowledgement,
 * and fail-open every remaining fence when the controller goes away.
 */

#include <linux/dma-fence.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include <rm_sync_fence.h>

#define RM_SYNC_FENCE_MAX_OUTSTANDING 64U

struct rm_sync_session;

struct rm_sync_point {
	struct dma_fence base;
	spinlock_t lock;
	struct list_head link;
	struct rm_sync_session *session;
	u64 handle;
	char timeline_name[RM_SYNC_FENCE_NAME_BYTES];
};

struct rm_sync_session {
	/* Serialize complete controller operations, including create's allocation
	 * and userspace publication window. The points lock alone cannot protect a
	 * creator after it drops that lock but before fd_install(): a concurrent
	 * SIGNAL_ALL could otherwise release the controller reference and turn the
	 * creator's copy_to_user failure cleanup into a use-after-free. */
	struct mutex ioctl_lock;
	struct mutex lock;
	struct list_head points;
	u64 context;
	u64 next_handle;
	u32 outstanding;
};

static inline struct rm_sync_point *to_rm_sync_point(struct dma_fence *fence)
{
	return container_of(fence, struct rm_sync_point, base);
}

static const char *rm_sync_driver_name(struct dma_fence *fence)
{
	return "rm_sync_fence";
}

static const char *rm_sync_timeline_name(struct dma_fence *fence)
{
	return to_rm_sync_point(fence)->timeline_name;
}

static bool rm_sync_enable_signaling(struct dma_fence *fence)
{
	return true;
}

static void rm_sync_release_fence(struct dma_fence *fence)
{
	struct rm_sync_point *point = to_rm_sync_point(fence);

	WARN_ON_ONCE(!list_empty(&point->link));
	kfree(point);
}

static const struct dma_fence_ops rm_sync_fence_ops = {
	.get_driver_name = rm_sync_driver_name,
	.get_timeline_name = rm_sync_timeline_name,
	.enable_signaling = rm_sync_enable_signaling,
	.release = rm_sync_release_fence,
};

static void rm_sync_finish_point(struct rm_sync_point *point, int error)
{
	if (error < 0)
		dma_fence_set_error(&point->base, error);
	dma_fence_signal(&point->base);
	/* Drop the controller/list reference. The sync_file owns the other. */
	dma_fence_put(&point->base);
}

static void rm_sync_signal_all(struct rm_sync_session *session, int error)
{
	for (;;) {
		struct rm_sync_point *point;

		mutex_lock(&session->lock);
		if (list_empty(&session->points)) {
			mutex_unlock(&session->lock);
			break;
		}
		point = list_first_entry(&session->points,
					       struct rm_sync_point, link);
		list_del_init(&point->link);
		--session->outstanding;
		mutex_unlock(&session->lock);
		rm_sync_finish_point(point, error);
	}
}

static int rm_sync_open(struct inode *inode, struct file *file)
{
	struct rm_sync_session *session;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;
	mutex_init(&session->ioctl_lock);
	mutex_init(&session->lock);
	INIT_LIST_HEAD(&session->points);
	session->context = dma_fence_context_alloc(1);
	session->next_handle = 1;
	file->private_data = session;
	return 0;
}

static int rm_sync_close(struct inode *inode, struct file *file)
{
	struct rm_sync_session *session = file->private_data;

	if (session) {
		rm_sync_signal_all(session, -ECANCELED);
		kfree(session);
	}
	return 0;
}

static long rm_sync_create(struct rm_sync_session *session, unsigned long arg)
{
	struct rm_sync_fence_create data;
	struct rm_sync_point *point;
	struct sync_file *sync_file;
	int failure = -ENOMEM;
	int fd;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;
	if (data.flags)
		return -EINVAL;
	data.name[RM_SYNC_FENCE_NAME_BYTES - 1] = '\0';

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	point = kzalloc(sizeof(*point), GFP_KERNEL);
	if (!point) {
		put_unused_fd(fd);
		return -ENOMEM;
	}
	spin_lock_init(&point->lock);
	INIT_LIST_HEAD(&point->link);
	point->session = session;
	strscpy(point->timeline_name,
		data.name[0] ? data.name : "ferrari-present",
		sizeof(point->timeline_name));

	mutex_lock(&session->lock);
	if (session->outstanding >= RM_SYNC_FENCE_MAX_OUTSTANDING) {
		mutex_unlock(&session->lock);
		kfree(point);
		put_unused_fd(fd);
		return -ENOSPC;
	}
	point->handle = session->next_handle++;
	if (!session->next_handle)
		session->next_handle = 1;
	dma_fence_init(&point->base, &rm_sync_fence_ops, &point->lock,
		       session->context, point->handle);
	list_add_tail(&point->link, &session->points);
	++session->outstanding;
	mutex_unlock(&session->lock);

	sync_file = sync_file_create(&point->base);
	if (!sync_file)
		goto fail_point;
	data.handle = point->handle;
	data.fence_fd = fd;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		failure = -EFAULT;
		fput(sync_file->file);
		goto fail_point;
	}
	fd_install(fd, sync_file->file);
	return 0;

fail_point:
	mutex_lock(&session->lock);
	if (!list_empty(&point->link)) {
		list_del_init(&point->link);
		--session->outstanding;
	}
	mutex_unlock(&session->lock);
	rm_sync_finish_point(point, -ECANCELED);
	put_unused_fd(fd);
	return failure;
}

static long rm_sync_signal(struct rm_sync_session *session, unsigned long arg)
{
	struct rm_sync_fence_signal data;
	struct rm_sync_point *point;
	struct rm_sync_point *found = NULL;

	if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
		return -EFAULT;
	if (!data.handle || data.flags || data.error > 0)
		return -EINVAL;

	mutex_lock(&session->lock);
	list_for_each_entry(point, &session->points, link) {
		if (point->handle == data.handle) {
			list_del_init(&point->link);
			--session->outstanding;
			found = point;
			break;
		}
	}
	mutex_unlock(&session->lock);
	if (!found)
		return -ENOENT;
	rm_sync_finish_point(found, data.error);
	return 0;
}

static long rm_sync_ioctl(struct file *file, unsigned int command,
			  unsigned long arg)
{
	struct rm_sync_session *session = file->private_data;
	long result;

	if (!session)
		return -ENODEV;
	mutex_lock(&session->ioctl_lock);
	switch (command) {
	case RM_SYNC_FENCE_IOC_CREATE:
		result = rm_sync_create(session, arg);
		break;
	case RM_SYNC_FENCE_IOC_SIGNAL:
		result = rm_sync_signal(session, arg);
		break;
	case RM_SYNC_FENCE_IOC_SIGNAL_ALL: {
		struct rm_sync_fence_signal_all data;

		if (copy_from_user(&data, (void __user *)arg, sizeof(data))) {
			result = -EFAULT;
			break;
		}
		if (data.flags || data.error > 0) {
			result = -EINVAL;
			break;
		}
		rm_sync_signal_all(session, data.error);
		result = 0;
		break;
	}
	default:
		result = -ENOTTY;
		break;
	}
	mutex_unlock(&session->ioctl_lock);
	return result;
}

static const struct file_operations rm_sync_file_operations = {
	.owner = THIS_MODULE,
	.open = rm_sync_open,
	.release = rm_sync_close,
	.unlocked_ioctl = rm_sync_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice rm_sync_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "rm-sync-fence",
	.fops = &rm_sync_file_operations,
	.mode = 0660,
};

static int __init rm_sync_init(void)
{
	return misc_register(&rm_sync_device);
}

static void __exit rm_sync_exit(void)
{
	misc_deregister(&rm_sync_device);
}

module_init(rm_sync_init);
module_exit(rm_sync_exit);

MODULE_DESCRIPTION("reMarkable Android display-consumption sync_file fences");
MODULE_AUTHOR("reMarkable Android project");
MODULE_LICENSE("GPL");
