// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
/*
 * Paper Pro Bluetooth vendor library.
 *
 * android.hardware.bluetooth@1.1-service asks this library for one file
 * descriptor carrying H4-framed HCI and then runs the entire Bluetooth stack
 * over it. On a phone that descriptor is a UART owned by a chip-vendor blob;
 * here the controller is an NXP 88W8987 already driven by the host kernel's
 * btnxpuart, so the transport is simply the host's HCI user channel forwarded
 * over a Unix socket (see host/src/btd.cpp).
 *
 * The forwarding exists because the container has its own network namespace
 * and net/bluetooth refuses to create sockets outside the initial one, so the
 * guest cannot open an AF_BLUETOOTH socket itself no matter its capabilities.
 * The socket carries exactly the framing the HAL's H4 parser expects, so no
 * translation happens on either side.
 *
 * Everything else in the vendor API is chip power sequencing and firmware
 * patching, which the kernel driver has already done by the time the
 * controller exists: those opcodes acknowledge success immediately rather
 * than pretending to drive hardware.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>

#include "bt_vendor_lib.h"

#ifndef FERRARI_BT_SOCKET
#define FERRARI_BT_SOCKET "/dev/remarkable/bt-hci.sock"
#endif

// StackManager gives the complete Bluetooth startup three seconds. Cover the
// short interval in which the host broker closes and re-proves its HCI lease,
// but leave roughly half of that budget for the controller's own init. Longer
// radio recovery is coordinated by the broker suppressing Bluetooth until the
// replacement socket is ready.
#ifndef FERRARI_BT_CONNECT_ATTEMPTS
#define FERRARI_BT_CONNECT_ATTEMPTS 30
#endif
#ifndef FERRARI_BT_CONNECT_DELAY_NS
#define FERRARI_BT_CONNECT_DELAY_NS 50000000L
#endif

static const bt_vendor_callbacks_t* callbacks = NULL;
static int transport_fd = -1;

static int ferrari_init(const bt_vendor_callbacks_t* p_cb,
                        unsigned char* local_bdaddr) {
    (void)local_bdaddr; /* The controller reports its own address. */
    if (p_cb == NULL) return -1;
    callbacks = p_cb;
    return 0;
}

static int open_transport(void) {
    struct sockaddr_un address;
    int saved_errno = ENOENT;
    int attempt;

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strncpy(address.sun_path, FERRARI_BT_SOCKET, sizeof(address.sun_path) - 1);

    for (attempt = 0; attempt < FERRARI_BT_CONNECT_ATTEMPTS; ++attempt) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            ALOGE("bluetooth transport: socket failed: %s", strerror(errno));
            return -1;
        }
        if (connect(fd, (const struct sockaddr*)&address, sizeof(address)) == 0) {
            ALOGI("bluetooth transport: attached to the host HCI bridge");
            return fd;
        }

        saved_errno = errno;
        close(fd);
        if (saved_errno != ENOENT && saved_errno != ECONNREFUSED &&
            saved_errno != ECONNRESET && saved_errno != EINTR)
            break;
        if (attempt + 1 >= FERRARI_BT_CONNECT_ATTEMPTS) break;
        if (attempt == 0) {
            ALOGI("bluetooth transport: waiting for host HCI bridge during lease reclaim");
        }
        {
            struct timespec delay = {.tv_sec = 0,
                                     .tv_nsec = FERRARI_BT_CONNECT_DELAY_NS};
            while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
        }
    }

    errno = saved_errno;
    ALOGE("bluetooth transport: cannot reach %s after bounded retry: %s",
          FERRARI_BT_SOCKET, strerror(errno));
    return -1;
}

static int ferrari_op(bt_vendor_opcode_t opcode, void* param) {
    switch (opcode) {
        case BT_VND_OP_POWER_CTRL:
            /* The kernel driver powers the chip and loads its firmware when
             * the controller is probed; there is no rail for us to switch. */
            return 0;

        case BT_VND_OP_USERIAL_OPEN: {
            int(*fds)[CH_MAX] = (int(*)[CH_MAX])param;
            if (param == NULL) return 0;
            if (transport_fd >= 0) close(transport_fd);
            transport_fd = open_transport();
            if (transport_fd < 0) return 0;
            (*fds)[0] = transport_fd;
            return 1; /* one descriptor: H4 on a single channel */
        }

        case BT_VND_OP_USERIAL_CLOSE:
            if (transport_fd >= 0) {
                close(transport_fd);
                transport_fd = -1;
            }
            return 0;

        case BT_VND_OP_FW_CFG:
            /* btnxpuart has already downloaded the controller firmware. */
            if (callbacks != NULL) callbacks->fwcfg_cb(BT_VND_OP_RESULT_SUCCESS);
            return 0;

        case BT_VND_OP_SCO_CFG:
            if (callbacks != NULL) callbacks->scocfg_cb(BT_VND_OP_RESULT_SUCCESS);
            return 0;

        case BT_VND_OP_GET_LPM_IDLE_TIMEOUT:
            /* No host-side low-power handshake: the controller's own idle
             * management is driven over HCI by the stack itself. */
            if (param != NULL) *((uint32_t*)param) = 0;
            return 0;

        case BT_VND_OP_LPM_SET_MODE:
            if (callbacks != NULL) callbacks->lpm_cb(BT_VND_OP_RESULT_SUCCESS);
            return 0;

        case BT_VND_OP_EPILOG:
            if (callbacks != NULL) callbacks->epilog_cb(BT_VND_OP_RESULT_SUCCESS);
            return 0;

        default:
            return 0;
    }
}

static void ferrari_cleanup(void) {
    if (transport_fd >= 0) {
        close(transport_fd);
        transport_fd = -1;
    }
    callbacks = NULL;
}

const bt_vendor_interface_t BLUETOOTH_VENDOR_LIB_INTERFACE = {
    .size = sizeof(bt_vendor_interface_t),
    .init = ferrari_init,
    .op = ferrari_op,
    .cleanup = ferrari_cleanup,
};
