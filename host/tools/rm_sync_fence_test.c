// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <rm_sync_fence.h>

static int create_fence(int controller, const char *name, uint64_t *handle)
{
    struct rm_sync_fence_create request = {0};
    int result;

    snprintf(request.name, sizeof(request.name), "%s", name);
    do {
        result = ioctl(controller, RM_SYNC_FENCE_IOC_CREATE, &request);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        fprintf(stderr, "create fence: %s\n", strerror(errno));
        return -1;
    }
    *handle = request.handle;
    return request.fence_fd;
}

static int wait_state(int fence, int timeout_ms, int should_signal)
{
    struct pollfd descriptor = {fence, POLLIN, 0};
    int result;

    do {
        result = poll(&descriptor, 1, timeout_ms);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        fprintf(stderr, "poll fence: %s\n", strerror(errno));
        return 0;
    }
    if (should_signal)
        return result == 1 && (descriptor.revents & (POLLIN | POLLERR)) != 0;
    return result == 0;
}

int main(void)
{
    struct rm_sync_fence_signal signal = {0};
    struct rm_sync_fence_signal_all signal_all = {.error = -ENOTCONN};
    uint64_t first_handle = 0;
    uint64_t all_handle = 0;
    uint64_t close_handle = 0;
    int controller;
    int first;
    int all_fence;
    int close_fence;

    controller = open(RM_SYNC_FENCE_DEVICE, O_RDWR | O_CLOEXEC);
    if (controller < 0) {
        fprintf(stderr, "open %s: %s\n", RM_SYNC_FENCE_DEVICE, strerror(errno));
        return 1;
    }
    first = create_fence(controller, "rm-fence-selftest", &first_handle);
    if (first < 0 || !wait_state(first, 0, 0)) {
        fprintf(stderr, "new fence was not genuinely unsignalled\n");
        return 1;
    }
    signal.handle = first_handle;
    if (ioctl(controller, RM_SYNC_FENCE_IOC_SIGNAL, &signal) < 0 ||
        !wait_state(first, 1000, 1)) {
        fprintf(stderr, "individually signalled fence did not wake\n");
        return 1;
    }
    close(first);

    all_fence = create_fence(controller, "rm-fence-signal-all", &all_handle);
    if (all_fence < 0 || !wait_state(all_fence, 0, 0)) {
        fprintf(stderr, "signal-all test fence was not genuinely unsignalled\n");
        return 1;
    }
    (void)all_handle;
    if (ioctl(controller, RM_SYNC_FENCE_IOC_SIGNAL_ALL, &signal_all) < 0 ||
        !wait_state(all_fence, 1000, 1)) {
        fprintf(stderr, "signal-all did not fail open every retained fence\n");
        return 1;
    }
    close(all_fence);

    close_fence = create_fence(controller, "rm-fence-close", &close_handle);
    if (close_fence < 0 || !wait_state(close_fence, 0, 0)) {
        fprintf(stderr, "close-test fence was not genuinely unsignalled\n");
        return 1;
    }
    (void)close_handle;
    close(controller);
    if (!wait_state(close_fence, 1000, 1)) {
        fprintf(stderr, "controller close stranded an outstanding fence\n");
        return 1;
    }
    close(close_fence);
    puts("PASS real sync_file create/signal/signal-all/controller-close semantics");
    return 0;
}
