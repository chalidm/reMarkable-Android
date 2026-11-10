// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/mmc/ioctl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RM_ANDROID_DEVICE_FAMILY
#define RM_ANDROID_DEVICE_FAMILY "ferrari"
#endif

#define EXT_CSD_SIZE 512
#define EXT_CSD_PARTITION_CONFIG 179
#define EXT_CSD_BOOT_ENABLE_MASK 0x38
#define EXT_CSD_BOOT_ENABLE_SHIFT 3
#define MMC_SEND_EXT_CSD 8
#define MMC_SWITCH 6
#define MMC_SWITCH_MODE_WRITE_BYTE 0x03
#define MMC_RSP_PRESENT (1U << 0)
#define MMC_RSP_CRC (1U << 2)
#define MMC_RSP_BUSY (1U << 3)
#define MMC_RSP_OPCODE (1U << 4)
#define MMC_CMD_ADTC (1U << 5)
#define MMC_RSP_R1 (MMC_RSP_PRESENT | MMC_RSP_CRC | MMC_RSP_OPCODE)
#define MMC_RSP_R1B (MMC_RSP_R1 | MMC_RSP_BUSY)

struct options {
    const char *command;
    const char *device;
    const char *extcsd_file;
    const char *root_state;
    char expected_current;
    char expected_selected;
    char target;
    const char *confirmation;
    bool execute;
};

static void usage(const char *name) {
    fprintf(stderr,
            "Usage:\n"
            "  %s status --device /dev/mmcblkN [--root-state PATH]\n"
            "  %s select --device /dev/mmcblkN --root-state PATH --expected-current a|b"
            " --target a|b --execute --confirm '" RM_ANDROID_DEVICE_FAMILY ":a->b'\n"
            "  %s restore-running --device /dev/mmcblkN --root-state PATH"
            " --expected-selected a|b --execute --confirm '" RM_ANDROID_DEVICE_FAMILY
            ":restore-running:b->a'\n"
            "Host test replacement: use --extcsd-file FILE instead of --device.\n",
            name, name, name);
}

static bool valid_slot(char slot) { return slot == 'a' || slot == 'b'; }
static unsigned slot_to_boot_partition(char slot) { return slot == 'a' ? 1U : 2U; }

static bool valid_confirmation(const char *confirmation, const char *expected_suffix) {
    const char *separator;
    size_t family_length;
    if (confirmation == NULL) return false;
    separator = strchr(confirmation, ':');
    if (separator == NULL) return false;
    family_length = (size_t)(separator - confirmation);
    if (family_length != strlen(RM_ANDROID_DEVICE_FAMILY) ||
        strncmp(confirmation, RM_ANDROID_DEVICE_FAMILY, family_length) != 0)
        return false;
    return strcmp(separator + 1, expected_suffix) == 0;
}

static int read_root_state(const char *path, char *slot) {
    char buffer[32] = {0};
    int fd;
    ssize_t count;
    if (path == NULL) return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "rm-slotctl: cannot open root state %s: %s\n", path, strerror(errno));
        return -1;
    }
    count = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (count < 1 || !valid_slot(buffer[0]) ||
        (count > 1 && buffer[1] != '\n' && buffer[1] != '\0')) {
        fprintf(stderr, "rm-slotctl: invalid root state in %s\n", path);
        return -1;
    }
    *slot = buffer[0];
    return 0;
}

static int read_extcsd_device(int fd, uint8_t extcsd[EXT_CSD_SIZE]) {
    struct mmc_ioc_cmd command;
    memset(&command, 0, sizeof(command));
    command.write_flag = 0;
    command.opcode = MMC_SEND_EXT_CSD;
    command.arg = 0;
    command.flags = MMC_RSP_R1 | MMC_CMD_ADTC;
    command.blksz = EXT_CSD_SIZE;
    command.blocks = 1;
    mmc_ioc_cmd_set_data(command, extcsd);
    if (ioctl(fd, MMC_IOC_CMD, &command) < 0) {
        fprintf(stderr, "rm-slotctl: MMC_SEND_EXT_CSD failed: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static int read_extcsd_file(int fd, uint8_t extcsd[EXT_CSD_SIZE]) {
    ssize_t count = pread(fd, extcsd, EXT_CSD_SIZE, 0);
    if (count != EXT_CSD_SIZE) {
        fprintf(stderr, "rm-slotctl: test EXT_CSD file must be exactly readable for 512 bytes\n");
        return -1;
    }
    return 0;
}

static int write_partition_config_device(int fd, uint8_t value) {
    struct mmc_ioc_cmd command;
    memset(&command, 0, sizeof(command));
    command.write_flag = 1;
    command.opcode = MMC_SWITCH;
    command.arg = (MMC_SWITCH_MODE_WRITE_BYTE << 24) |
                  (EXT_CSD_PARTITION_CONFIG << 16) | ((unsigned)value << 8);
    command.flags = MMC_RSP_R1B;
    command.cmd_timeout_ms = 5000;
    if (ioctl(fd, MMC_IOC_CMD, &command) < 0) {
        fprintf(stderr, "rm-slotctl: MMC_SWITCH failed: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static int write_partition_config_file(int fd, uint8_t value) {
    if (pwrite(fd, &value, 1, EXT_CSD_PARTITION_CONFIG) != 1 || fsync(fd) < 0) {
        fprintf(stderr, "rm-slotctl: cannot update test EXT_CSD file: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static int open_backing(const struct options *options, bool writing, bool *is_test_file) {
    struct stat status;
    const char *path = options->extcsd_file != NULL ? options->extcsd_file : options->device;
    int flags = writing ? O_RDWR : O_RDONLY;
    int fd;
    *is_test_file = options->extcsd_file != NULL;
    if (path == NULL) {
        fprintf(stderr, "rm-slotctl: --device is required\n");
        return -1;
    }
    fd = open(path, flags | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "rm-slotctl: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &status) < 0) {
        fprintf(stderr, "rm-slotctl: cannot stat %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (*is_test_file) {
        if (!S_ISREG(status.st_mode)) {
            fprintf(stderr, "rm-slotctl: --extcsd-file must name a regular file\n");
            close(fd);
            return -1;
        }
    } else if (!S_ISBLK(status.st_mode)) {
        fprintf(stderr, "rm-slotctl: --device must name an MMC block device\n");
        close(fd);
        return -1;
    }
    return fd;
}

static int read_extcsd(int fd, bool test_file, uint8_t extcsd[EXT_CSD_SIZE]) {
    memset(extcsd, 0, EXT_CSD_SIZE);
    return test_file ? read_extcsd_file(fd, extcsd) : read_extcsd_device(fd, extcsd);
}

static int write_partition_config(int fd, bool test_file, uint8_t value) {
    return test_file ? write_partition_config_file(fd, value)
                     : write_partition_config_device(fd, value);
}

static int restore_partition_config(int fd, bool test_file, uint8_t original) {
    uint8_t verified[EXT_CSD_SIZE];
    if (write_partition_config(fd, test_file, original) < 0 ||
        read_extcsd(fd, test_file, verified) < 0 ||
        verified[EXT_CSD_PARTITION_CONFIG] != original) {
        fprintf(stderr,
                "rm-slotctl: CRITICAL: could not restore original PARTITION_CONFIG 0x%02x\n",
                original);
        return -1;
    }
    fprintf(stderr, "rm-slotctl: restored original PARTITION_CONFIG 0x%02x\n", original);
    return 0;
}

static char boot_partition_to_slot(unsigned boot_partition) {
    if (boot_partition == 1U) return 'a';
    if (boot_partition == 2U) return 'b';
    return '?';
}

static int status_command(const struct options *options) {
    uint8_t extcsd[EXT_CSD_SIZE];
    bool test_file;
    char root = '?';
    int fd = open_backing(options, false, &test_file);
    if (fd < 0) return 1;
    if (read_extcsd(fd, test_file, extcsd) < 0) { close(fd); return 1; }
    close(fd);
    if (read_root_state(options->root_state, &root) < 0) return 1;
    unsigned selected = (extcsd[EXT_CSD_PARTITION_CONFIG] & EXT_CSD_BOOT_ENABLE_MASK) >>
                        EXT_CSD_BOOT_ENABLE_SHIFT;
    printf("device=%s\n", test_file ? options->extcsd_file : options->device);
    printf("partition_config=0x%02x\n", extcsd[EXT_CSD_PARTITION_CONFIG]);
    printf("selected_boot_partition=%u\n", selected);
    printf("selected_slot=%c\n", boot_partition_to_slot(selected));
    if (options->root_state != NULL) printf("running_root_slot=%c\n", root);
    return valid_slot(boot_partition_to_slot(selected)) ? 0 : 1;
}

static int select_command(const struct options *options) {
    uint8_t before[EXT_CSD_SIZE], after[EXT_CSD_SIZE];
    char running = '?';
    char expected_confirmation[24];
    bool test_file;
    int fd;
    unsigned current;
    uint8_t new_value;
    if (!options->execute || !valid_slot(options->expected_current) || !valid_slot(options->target) ||
        options->root_state == NULL || options->confirmation == NULL ||
        options->expected_current == options->target) {
        fprintf(stderr, "rm-slotctl: select requires distinct slots, --execute, root-state, and confirmation\n");
        return 2;
    }
    snprintf(expected_confirmation, sizeof(expected_confirmation), "%c->%c",
             options->expected_current, options->target);
    if (!valid_confirmation(options->confirmation, expected_confirmation)) {
        fprintf(stderr, "rm-slotctl: confirmation mismatch; expected %s:%s\n",
                RM_ANDROID_DEVICE_FAMILY, expected_confirmation);
        return 2;
    }
    if (read_root_state(options->root_state, &running) < 0 || running != options->expected_current) {
        fprintf(stderr, "rm-slotctl: running root does not match --expected-current\n");
        return 1;
    }
    fd = open_backing(options, true, &test_file);
    if (fd < 0) return 1;
    if (read_extcsd(fd, test_file, before) < 0) { close(fd); return 1; }
    current = (before[EXT_CSD_PARTITION_CONFIG] & EXT_CSD_BOOT_ENABLE_MASK) >>
              EXT_CSD_BOOT_ENABLE_SHIFT;
    if (boot_partition_to_slot(current) != options->expected_current) {
        fprintf(stderr, "rm-slotctl: eMMC selector and running-root state disagree; refusing write\n");
        close(fd);
        return 1;
    }
    new_value = (uint8_t)((before[EXT_CSD_PARTITION_CONFIG] & ~EXT_CSD_BOOT_ENABLE_MASK) |
                          (slot_to_boot_partition(options->target) << EXT_CSD_BOOT_ENABLE_SHIFT));
    if (write_partition_config(fd, test_file, new_value) < 0) {
        (void)restore_partition_config(fd, test_file, before[EXT_CSD_PARTITION_CONFIG]);
        close(fd);
        return 1;
    }
    if (test_file && getenv("RM_SLOTCTL_TEST_READBACK_FAILURE") != NULL) {
        fprintf(stderr, "rm-slotctl: simulated read-back failure\n");
        (void)restore_partition_config(fd, test_file, before[EXT_CSD_PARTITION_CONFIG]);
        close(fd);
        return 1;
    }
    if (read_extcsd(fd, test_file, after) < 0 ||
        after[EXT_CSD_PARTITION_CONFIG] != new_value) {
        fprintf(stderr, "rm-slotctl: read-back verification failed (wanted 0x%02x, got 0x%02x)\n",
                new_value, after[EXT_CSD_PARTITION_CONFIG]);
        (void)restore_partition_config(fd, test_file, before[EXT_CSD_PARTITION_CONFIG]);
        close(fd);
        return 1;
    }
    close(fd);
    printf("selected_next_slot=%c\npartition_config_before=0x%02x\npartition_config_after=0x%02x\n",
           options->target, before[EXT_CSD_PARTITION_CONFIG], after[EXT_CSD_PARTITION_CONFIG]);
    return 0;
}

static int restore_running_command(const struct options *options) {
    uint8_t before[EXT_CSD_SIZE], after[EXT_CSD_SIZE];
    char running = '?';
    char expected_confirmation[40];
    bool test_file;
    unsigned selected;
    uint8_t new_value;
    int fd;
    if (!options->execute || !valid_slot(options->expected_selected) ||
        options->root_state == NULL || options->confirmation == NULL) {
        fprintf(stderr, "rm-slotctl: restore-running requires expected-selected, --execute, root-state, and confirmation\n");
        return 2;
    }
    if (read_root_state(options->root_state, &running) < 0 ||
        running == options->expected_selected) {
        fprintf(stderr, "rm-slotctl: running root is invalid or already selected\n");
        return 1;
    }
    snprintf(expected_confirmation, sizeof(expected_confirmation),
             "restore-running:%c->%c", options->expected_selected, running);
    if (!valid_confirmation(options->confirmation, expected_confirmation)) {
        fprintf(stderr, "rm-slotctl: confirmation mismatch; expected %s:%s\n",
                RM_ANDROID_DEVICE_FAMILY, expected_confirmation);
        return 2;
    }
    fd = open_backing(options, true, &test_file);
    if (fd < 0) return 1;
    if (read_extcsd(fd, test_file, before) < 0) { close(fd); return 1; }
    selected = (before[EXT_CSD_PARTITION_CONFIG] & EXT_CSD_BOOT_ENABLE_MASK) >>
               EXT_CSD_BOOT_ENABLE_SHIFT;
    if (boot_partition_to_slot(selected) != options->expected_selected) {
        fprintf(stderr, "rm-slotctl: selected slot does not match --expected-selected\n");
        close(fd);
        return 1;
    }
    new_value = (uint8_t)((before[EXT_CSD_PARTITION_CONFIG] & ~EXT_CSD_BOOT_ENABLE_MASK) |
                          (slot_to_boot_partition(running) << EXT_CSD_BOOT_ENABLE_SHIFT));
    /*
     * This is the emergency path used when a reboot request fails after the
     * Android slot was armed.  Unlike select_command(), failure must not
     * intentionally restore the Android selector.  Retry the known
     * running stock slot and leave that value written even if verification is
     * unavailable; report the selector as uncertain so the caller still stops.
     */
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (write_partition_config(fd, test_file, new_value) == 0 &&
            !(test_file && getenv("RM_SLOTCTL_TEST_RESTORE_READBACK_FAILURE") != NULL) &&
            read_extcsd(fd, test_file, after) == 0 &&
            after[EXT_CSD_PARTITION_CONFIG] == new_value) {
            close(fd);
            printf("restored_next_slot=%c\npartition_config_before=0x%02x\npartition_config_after=0x%02x\n",
                   running, before[EXT_CSD_PARTITION_CONFIG], after[EXT_CSD_PARTITION_CONFIG]);
            return 0;
        }
        usleep(100000);
    }
    fprintf(stderr,
            "rm-slotctl: CRITICAL: stock selector write could not be verified after three attempts; selector state is uncertain\n");
    close(fd);
    return 1;
}

static int parse_options(int argc, char **argv, struct options *options) {
    int index;
    memset(options, 0, sizeof(*options));
    if (argc < 2) return -1;
    options->command = argv[1];
    for (index = 2; index < argc; ++index) {
        const char *argument = argv[index];
        const char **destination = NULL;
        if (strcmp(argument, "--device") == 0) destination = &options->device;
        else if (strcmp(argument, "--extcsd-file") == 0) destination = &options->extcsd_file;
        else if (strcmp(argument, "--root-state") == 0) destination = &options->root_state;
        else if (strcmp(argument, "--confirm") == 0) destination = &options->confirmation;
        else if (strcmp(argument, "--expected-current") == 0) {
            if (++index >= argc || strlen(argv[index]) != 1) return -1;
            options->expected_current = argv[index][0];
            continue;
        } else if (strcmp(argument, "--target") == 0) {
            if (++index >= argc || strlen(argv[index]) != 1) return -1;
            options->target = argv[index][0];
            continue;
        } else if (strcmp(argument, "--expected-selected") == 0) {
            if (++index >= argc || strlen(argv[index]) != 1) return -1;
            options->expected_selected = argv[index][0];
            continue;
        } else if (strcmp(argument, "--execute") == 0) {
            options->execute = true;
            continue;
        } else return -1;
        if (++index >= argc || destination == NULL) return -1;
        *destination = argv[index];
    }
    if (options->device != NULL && options->extcsd_file != NULL) return -1;
    return 0;
}

int main(int argc, char **argv) {
    struct options options;
    if (parse_options(argc, argv, &options) < 0) { usage(argv[0]); return 2; }
    if (strcmp(options.command, "status") == 0) return status_command(&options);
    if (strcmp(options.command, "select") == 0) return select_command(&options);
    if (strcmp(options.command, "restore-running") == 0) return restore_running_command(&options);
    usage(argv[0]);
    return 2;
}
