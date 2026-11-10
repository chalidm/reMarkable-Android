// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
/*
 * RAM-only Ferrari boot diagnostic init.
 *
 * This program is the /init of an initramfs embedded in a diagnostic kernel
 * that is started with `fastboot boot` only.  It never changes the A/B
 * selector, never writes to a root slot, and never touches slot B.  It mounts
 * the shared plain-ext4 /data partition (mmcblk0p1) read-write to deposit one
 * log file, inspects the inactive Android root read-only, and reboots.
 *
 * The device has no accessible serial console, so this log is the only way to
 * observe how far the custom kernel actually gets.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define DATA_PARTITION "/dev/mmcblk0p1"
#define ANDROID_ROOT "/dev/mmcblk0p2"
#define LOG_DIR "/mnt/data/rm-android-diag"
#define KLOG_MAX (1 << 21)

static int log_fd = -1;
static int kmsg_fd = -1;

static void kmsg(const char *text) {
    if (kmsg_fd >= 0) {
        char line[256];
        int length = snprintf(line, sizeof(line), "RMDIAG: %s\n", text);
        if (length > 0) {
            ssize_t ignored = write(kmsg_fd, line, (size_t)length);
            (void)ignored;
        }
    }
}

static void emit(const char *format, ...) {
    char buffer[1024];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length <= 0) return;
    if (log_fd >= 0) {
        ssize_t ignored = write(log_fd, buffer, (size_t)length);
        (void)ignored;
    }
}

static void emit_file(const char *label, const char *path) {
    emit("\n===== %s (%s) =====\n", label, path);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        emit("<unreadable: %s>\n", strerror(errno));
        return;
    }
    char buffer[4096];
    ssize_t count;
    while ((count = read(fd, buffer, sizeof(buffer))) > 0) {
        if (log_fd >= 0) {
            ssize_t ignored = write(log_fd, buffer, (size_t)count);
            (void)ignored;
        }
    }
    close(fd);
    emit("\n");
}

static void emit_dir(const char *label, const char *path) {
    emit("\n===== %s (%s) =====\n", label, path);
    DIR *dir = opendir(path);
    if (dir == NULL) {
        emit("<unreadable: %s>\n", strerror(errno));
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        emit("%s\n", entry->d_name);
    }
    closedir(dir);
}

static void emit_stat(const char *path) {
    struct stat status;
    if (stat(path, &status) == 0) {
        emit("  present  %-44s size=%lld mode=%o\n", path, (long long)status.st_size,
             (unsigned)(status.st_mode & 07777));
    } else {
        emit("  MISSING  %-44s (%s)\n", path, strerror(errno));
    }
}

static int wait_for(const char *path, int deciseconds) {
    for (int attempt = 0; attempt < deciseconds; attempt++) {
        if (access(path, F_OK) == 0) return attempt;
        usleep(100000);
    }
    return -1;
}

static void dump_kernel_log(void) {
    char *buffer = malloc(KLOG_MAX);
    if (buffer == NULL) {
        emit("\n<kernel log allocation failed>\n");
        return;
    }
    int length = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buffer, KLOG_MAX - 1);
    emit("\n===== kernel ring buffer (%d bytes) =====\n", length);
    if (length > 0 && log_fd >= 0) {
        ssize_t ignored = write(log_fd, buffer, (size_t)length);
        (void)ignored;
    } else if (length < 0) {
        emit("<klogctl failed: %s>\n", strerror(errno));
    }
    free(buffer);
}

/* Mount the inactive Android root read-only and report what the real boot
 * would have needed.  Slot B is never referenced. */
static void inspect_android_root(void) {
    emit("\n===== inactive Android root %s (read-only probe) =====\n", ANDROID_ROOT);
    if (mkdir("/mnt/root", 0755) != 0 && errno != EEXIST) {
        emit("mkdir /mnt/root failed: %s\n", strerror(errno));
        return;
    }
    if (mount(ANDROID_ROOT, "/mnt/root", "ext4", MS_RDONLY, NULL) != 0) {
        emit("mount failed: %s\n", strerror(errno));
        return;
    }
    emit("mount ok (ext4, ro)\n");
    emit_stat("/mnt/root/sbin/init");
    emit_stat("/mnt/root/lib/systemd/systemd");
    emit_stat("/mnt/root/boot/fitImage");
    emit_stat("/mnt/root/etc/remarkable-android/device.env");
    emit_stat("/mnt/root/usr/sbin/rm-slotctl");
    emit_dir("android root /lib/modules", "/mnt/root/lib/modules");
    emit_file("android device.env", "/mnt/root/etc/remarkable-android/device.env");
    if (umount("/mnt/root") != 0) emit("umount /mnt/root failed: %s\n", strerror(errno));
}

/* Hand control to the Android slot's userspace without any persistent change.
 * The retired boot chooser and stock-preselection service no longer need a
 * RAM-only bind mask; vendor failure accounting remains untouched. */
static void switch_to_android_root(void) {
    if (mkdir("/newroot", 0755) != 0 && errno != EEXIST) {
        kmsg("cannot create /newroot");
        return;
    }
    if (mount(ANDROID_ROOT, "/newroot", "ext4", MS_RDONLY, NULL) != 0) {
        kmsg("cannot mount the Android root for hand-off");
        return;
    }
    if (access("/newroot/sbin/init", X_OK) != 0) {
        kmsg("Android root has no executable /sbin/init");
        return;
    }
    /* fstab names /dev/root for "/" and the RAM-only path leaves root= empty. */
    unlink("/dev/root");
    if (symlink(ANDROID_ROOT, "/dev/root") != 0) kmsg("could not create /dev/root");

    mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL);
    mount("/proc", "/newroot/proc", NULL, MS_MOVE, NULL);
    mount("/sys", "/newroot/sys", NULL, MS_MOVE, NULL);

    if (chdir("/newroot") != 0) { kmsg("chdir /newroot failed"); return; }
    if (mount(".", "/", NULL, MS_MOVE, NULL) != 0) { kmsg("mount --move / failed"); return; }
    if (chroot(".") != 0) { kmsg("chroot failed"); return; }
    if (chdir("/") != 0) { kmsg("chdir / failed"); return; }

    kmsg("handing off to the Android slot's /sbin/init");
    char *const argv[] = {(char *)"/sbin/init", NULL};
    execv("/sbin/init", argv);
    kmsg("execv /sbin/init failed");
}

int main(void) {
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mkdir("/mnt/data", 0755);

    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

    kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    kmsg("initramfs /init reached userspace");

    /* The watchdog armed in SPL kills a stalled attempt about 10.6 s after
     * power-on, so the first durable write has to happen well inside that
     * budget.  A short wait plus an immediately fsynced marker distinguishes
     * "never reached userspace" from "reached userspace but eMMC was slow". */
    int waited = wait_for(DATA_PARTITION, 30);
    kmsg(waited < 0 ? "data partition never appeared" : "data partition present");

    int mounted = -1;
    if (waited >= 0) mounted = mount(DATA_PARTITION, "/mnt/data", "ext4", 0, NULL);
    if (mounted != 0) {
        kmsg("could not mount data partition; rebooting");
        sync();
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }
    kmsg("data partition mounted read-write");

    mkdir(LOG_DIR, 0755);
    char path[256];
    for (int sequence = 1; sequence < 1000; sequence++) {
        snprintf(path, sizeof(path), "%s/boot-%03d.log", LOG_DIR, sequence);
        if (access(path, F_OK) != 0) break;
    }
    log_fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (log_fd >= 0) {
        /* Land a durable breadcrumb before the expensive dumps begin. */
        emit("reMarkable Ferrari RAM/slot kernel diagnostic\nreached userspace\n");
        fsync(log_fd);
        kmsg("diagnostic log created and fsynced");
    }
    if (log_fd < 0) {
        kmsg("could not create log file; rebooting");
        sync();
        umount("/mnt/data");
        sync();
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }

    emit("reMarkable Ferrari RAM-only kernel diagnostic\n");
    emit("log: %s\n", path);
    emit("data partition appeared after %d ms\n", waited * 100);

    emit_file("kernel command line", "/proc/cmdline");
    emit_file("kernel version", "/proc/version");
    emit_file("device-tree bootargs", "/proc/device-tree/chosen/bootargs");
    emit_file("device-tree model", "/proc/device-tree/model");
    emit_file("device-tree u-boot bootconf", "/proc/device-tree/chosen/u-boot,bootconf");
    emit_file("partitions", "/proc/partitions");
    emit_file("memory", "/proc/meminfo");
    emit_file("iomem", "/proc/iomem");
    emit_file("mounts", "/proc/mounts");
    emit_dir("block devices", "/sys/class/block");
    emit_dir("watchdogs", "/sys/class/watchdog");

    inspect_android_root();
    dump_kernel_log();

    int hand_off = access("/switchroot", F_OK) == 0;
    emit("\n===== diagnostic complete (hand_off=%d) =====\n", hand_off);
    fsync(log_fd);
    close(log_fd);
    log_fd = -1;
    sync();
    umount("/mnt/data");
    sync();

    if (!hand_off) {
        kmsg("diagnostic complete; rebooting to the selected stock slot");
        sleep(1);
        reboot(RB_AUTOBOOT);
        return 0;
    }
    switch_to_android_root();

    /* Only reached when the hand-off failed; the log above is already durable. */
    kmsg("hand-off failed; rebooting to the selected stock slot");
    sync();
    sleep(2);
    reboot(RB_AUTOBOOT);
    return 1;
}
