/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#pragma once

/*
 * Small userspace ABI for the reMarkable display-consumption fence provider.
 * The returned descriptor is a genuine sync_file backed by dma_fence.  A
 * controller fd owns every handle it creates; closing that controller signals
 * all still-outstanding fences with -ECANCELED so a crashed HWC cannot leave
 * SurfaceFlinger permanently blocked.
 */

#include <linux/ioctl.h>
#include <linux/types.h>

#define RM_SYNC_FENCE_DEVICE "/dev/rm-sync-fence"
#define RM_SYNC_FENCE_NAME_BYTES 32U

struct rm_sync_fence_create {
    __u64 handle;
    __s32 fence_fd;
    __u32 flags;
    char name[RM_SYNC_FENCE_NAME_BYTES];
};

struct rm_sync_fence_signal {
    __u64 handle;
    __s32 error;
    __u32 flags;
};

struct rm_sync_fence_signal_all {
    __s32 error;
    __u32 flags;
};

#define RM_SYNC_FENCE_IOC_MAGIC 'R'
#define RM_SYNC_FENCE_IOC_CREATE \
    _IOWR(RM_SYNC_FENCE_IOC_MAGIC, 0, struct rm_sync_fence_create)
#define RM_SYNC_FENCE_IOC_SIGNAL \
    _IOW(RM_SYNC_FENCE_IOC_MAGIC, 1, struct rm_sync_fence_signal)
#define RM_SYNC_FENCE_IOC_SIGNAL_ALL \
    _IOW(RM_SYNC_FENCE_IOC_MAGIC, 2, struct rm_sync_fence_signal_all)
