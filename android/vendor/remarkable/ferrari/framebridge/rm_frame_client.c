// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
#include "rm_frame_client.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define RM_FRAME_MAGIC 0x524d4652U
#define RM_FRAME_VERSION RM_FRAME_PROTOCOL_VERSION
#ifndef RM_FRAME_WIDTH
#ifdef RM_ANDROID_DISPLAY_WIDTH
#define RM_FRAME_WIDTH RM_ANDROID_DISPLAY_WIDTH
#else
#define RM_FRAME_WIDTH 1620U
#endif
#endif
#ifndef RM_FRAME_HEIGHT
#ifdef RM_ANDROID_DISPLAY_HEIGHT
#define RM_FRAME_HEIGHT RM_ANDROID_DISPLAY_HEIGHT
#else
#define RM_FRAME_HEIGHT 2160U
#endif
#endif
#define RM_FRAME_STRIDE (RM_FRAME_WIDTH * 4U)
#define RM_FRAME_STRIDE_565 (RM_FRAME_WIDTH * 2U)
#define RM_FRAME_MAX_STRIDE (64U * 1024U)
#define RM_FRAME_BUFFERS 1U
#define RM_FRAME_MAX_DAMAGE 64U
#define RM_FRAME_CAP_DIRECT_FD (1U << 0)
#define RM_FRAME_CAP_TIMING (1U << 1)
#define RM_FRAME_CAP_REPAINT_ACK (1U << 2)
#define RM_FRAME_CAP_EXACT_REPAIR (1U << 3)
/* The host may ask for one complete frame without waiting for a present. */
#define RM_FRAME_CAP_REPAINT_PUSH (1U << 4)
#define RM_FRAME_CAP_RGB565 (1U << 6)
#define RM_FRAME_PRESENT_DIRECT_FD (1U << 0)
/* One second is the whole budget a present may spend waiting for the host.
 * Measured packet-to-ACK on device is 26 ms p50 and 117 ms maximum, including
 * complete 13.4 MiB exact audits, so this is roughly eight times the worst
 * observed case. It is deliberately not widened for slow hosts: the host bounds
 * its own DMA-BUF ownership wait and acknowledges rather than blocking, so a
 * present that reaches this deadline means the link is wedged, and every extra
 * second here is a second SurfaceFlinger spends stalled inside present. */
#define RM_FRAME_IO_TIMEOUT_MS 1000U
#pragma pack(push, 1)
struct client_hello {
    uint32_t magic; uint16_t version; uint16_t size;
    uint32_t width; uint32_t height; uint32_t stride; uint32_t pixel_format;
    uint32_t capabilities; uint32_t reserved;
};
struct server_hello {
    uint32_t magic; uint16_t version; uint16_t size; int32_t status;
    uint32_t buffer_count; uint64_t bytes_per_buffer;
    uint32_t capabilities; uint32_t reserved;
};
struct present_wire {
    uint32_t magic; uint16_t version; uint16_t size;
    uint64_t sequence; uint64_t timestamp_ns; uint32_t buffer_index;
    uint32_t content_hints; uint32_t damage_count; uint32_t flags;
    uint32_t pixel_format; uint32_t row_stride_bytes;
    uint64_t acquire_wait_ns; uint64_t copy_ns;
};
struct present_ack_wire {
    uint32_t magic; uint16_t version; uint16_t size; int32_t status;
    uint32_t buffer_index; uint64_t sequence;
};
#pragma pack(pop)

_Static_assert(sizeof(struct client_hello) == 32, "client hello ABI");
_Static_assert(sizeof(struct server_hello) == 32, "server hello ABI");
_Static_assert(sizeof(struct present_wire) == 64, "presentation ABI");
_Static_assert(sizeof(struct present_ack_wire) == 24, "presentation ACK ABI");

struct rm_frame_client {
    int socket_fd;
    int memory_fd;
    uint8_t *mapping;
    size_t bytes_per_buffer;
    size_t mapping_size;
    uint64_t last_sequence;
    uint32_t pixel_format;
    uint32_t server_capabilities;
    /* Set when the host asked for one complete frame. Read and cleared by the
     * caller; the HWC turns it into an exact-repair present. */
    int pending_exact_repaint;
};

static void set_error(char *output, size_t size, const char *message) {
    if (output == NULL || size == 0) return;
    snprintf(output, size, "%s", message);
}

static uint32_t rm_frame_packed_stride(uint32_t pixel_format) {
    return pixel_format == 3U ? RM_FRAME_STRIDE_565 : RM_FRAME_STRIDE;
}

static uint32_t rm_frame_bytes_per_pixel(uint32_t pixel_format) {
    return pixel_format == RM_FRAME_PIXEL_FORMAT_RGB565 ? 2U : 4U;
}

static int receive_memory_fd(int socket_fd, struct server_hello *hello) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec io = {.iov_base = hello, .iov_len = sizeof(*hello)};
    struct msghdr message = {.msg_iov = &io, .msg_iovlen = 1,
                             .msg_control = control, .msg_controllen = sizeof(control)};
    ssize_t count = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    struct cmsghdr *header;
    int fd = -1;
    if (count != (ssize_t)sizeof(*hello) ||
        (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) return -1;
    header = CMSG_FIRSTHDR(&message);
    if (header == NULL || header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
        header->cmsg_len != CMSG_LEN(sizeof(int)) ||
        CMSG_NXTHDR(&message, header) != NULL) return -1;
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    return fd;
}

rm_frame_client* rm_frame_client_open(const char* socket_path, int rgba_order,
                                      char* error, size_t error_size) {
    return rm_frame_client_open_format(socket_path, rgba_order ? 2U : 1U,
                                       error, error_size);
}

rm_frame_client* rm_frame_client_open_format(const char* socket_path,
                                             uint32_t pixel_format,
                                             char* error, size_t error_size) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    struct client_hello hello;
    struct server_hello response;
    rm_frame_client *client;
    void *mapping;
    if (socket_path == NULL || strlen(socket_path) >= sizeof(address.sun_path)) {
        set_error(error, error_size, "invalid frame socket path"); return NULL;
    }
    client = calloc(1, sizeof(*client));
    if (client == NULL) { set_error(error, error_size, "allocation failed"); return NULL; }
    client->socket_fd = -1;
    client->memory_fd = -1;
    client->socket_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (client->socket_fd < 0) goto system_error;
    {
        const struct timeval timeout = {
            .tv_sec = RM_FRAME_IO_TIMEOUT_MS / 1000U,
            .tv_usec = (RM_FRAME_IO_TIMEOUT_MS % 1000U) * 1000U,
        };
        if (setsockopt(client->socket_fd, SOL_SOCKET, SO_RCVTIMEO,
                       &timeout, sizeof(timeout)) < 0 ||
            setsockopt(client->socket_fd, SOL_SOCKET, SO_SNDTIMEO,
                       &timeout, sizeof(timeout)) < 0) goto system_error;
    }
    strcpy(address.sun_path, socket_path);
    if (connect(client->socket_fd, (const struct sockaddr *)&address, sizeof(address)) < 0)
        goto system_error;
    if (pixel_format != 1U && pixel_format != 2U && pixel_format != 3U) {
        set_error(error, error_size, "invalid pixel format");
        rm_frame_client_close(client); return NULL;
    }
    hello = (struct client_hello){RM_FRAME_MAGIC, RM_FRAME_VERSION, sizeof(hello),
                                  RM_FRAME_WIDTH, RM_FRAME_HEIGHT,
                                  rm_frame_packed_stride(pixel_format),
                                  pixel_format,
                                  RM_FRAME_CAP_DIRECT_FD | RM_FRAME_CAP_TIMING |
                                      RM_FRAME_CAP_REPAINT_ACK |
                                      RM_FRAME_CAP_EXACT_REPAIR |
                                      RM_FRAME_CAP_REPAINT_PUSH |
                                      RM_FRAME_CAP_RGB565, 0};
    if (send(client->socket_fd, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello))
        goto system_error;
    memset(&response, 0, sizeof(response));
    client->memory_fd = receive_memory_fd(client->socket_fd, &response);
    if (client->memory_fd < 0 || response.magic != RM_FRAME_MAGIC ||
        response.version != RM_FRAME_VERSION || response.size != sizeof(response) ||
        response.status != 0 || response.buffer_count != RM_FRAME_BUFFERS ||
        response.bytes_per_buffer !=
            (uint64_t)rm_frame_packed_stride(pixel_format) * RM_FRAME_HEIGHT ||
        (pixel_format == RM_FRAME_PIXEL_FORMAT_RGB565 &&
         (response.capabilities & RM_FRAME_CAP_RGB565) == 0)) {
        set_error(error, error_size, "incompatible frame server response");
        rm_frame_client_close(client); return NULL;
    }
    client->bytes_per_buffer = (size_t)response.bytes_per_buffer;
    client->mapping_size = client->bytes_per_buffer * RM_FRAME_BUFFERS;
    mapping = mmap(NULL, client->mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   client->memory_fd, 0);
    if (mapping == MAP_FAILED) goto system_error;
    client->mapping = mapping;
    client->pixel_format = hello.pixel_format;
    client->server_capabilities = response.capabilities;
    return client;
system_error:
    set_error(error, error_size, strerror(errno));
    rm_frame_client_close(client);
    return NULL;
}

void* rm_frame_client_buffer(rm_frame_client* client, uint32_t buffer_index,
                             size_t* byte_count) {
    if (client == NULL || client->mapping == NULL || buffer_index >= RM_FRAME_BUFFERS) return NULL;
    if (byte_count != NULL) *byte_count = client->bytes_per_buffer;
    return client->mapping + client->bytes_per_buffer * buffer_index;
}

int rm_frame_client_supports_direct_fd(const rm_frame_client* client) {
    return client != NULL && (client->server_capabilities & RM_FRAME_CAP_DIRECT_FD) != 0;
}

int rm_frame_client_supports_rgb565(const rm_frame_client* client) {
    return client != NULL &&
           (client->server_capabilities & RM_FRAME_CAP_RGB565) != 0;
}

int rm_frame_client_supports_exact_repair(const rm_frame_client* client) {
    const uint32_t required = RM_FRAME_CAP_REPAINT_ACK | RM_FRAME_CAP_EXACT_REPAIR;
    return client != NULL && (client->server_capabilities & required) == required;
}

int rm_frame_client_is_disconnected(const rm_frame_client* client) {
    struct pollfd descriptor;
    int ready;
    if (client == NULL || client->socket_fd < 0) return 1;
    descriptor = (struct pollfd){client->socket_fd, POLLIN, 0};
    do {
        ready = poll(&descriptor, 1, 0);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) return 1;
    if (ready == 0) return 0;
    if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return 1;
    if ((descriptor.revents & POLLIN) != 0) {
        unsigned char ignored;
        const ssize_t count = recv(client->socket_fd, &ignored, sizeof(ignored),
                                   MSG_PEEK | MSG_DONTWAIT);
        if (count == 0) return 1;
        if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return 1;
    }
    return 0;
}

int rm_frame_client_supports_repaint_push(const rm_frame_client* client) {
    return client != NULL &&
           (client->server_capabilities & RM_FRAME_CAP_REPAINT_PUSH) != 0;
}

int rm_frame_client_poll_exact_repaint(rm_frame_client* client) {
    struct pollfd descriptor;
    int ready;
    if (client == NULL || client->socket_fd < 0) return 0;
    /* Only ever called while no present is awaiting its acknowledgement, so a
     * readable packet here can only be an unsolicited host request. */
    for (;;) {
        struct present_ack_wire packet;
        ssize_t received;
        descriptor = (struct pollfd){client->socket_fd, POLLIN, 0};
        do {
            ready = poll(&descriptor, 1, 0);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0 || (descriptor.revents & POLLIN) == 0) break;
        received = recv(client->socket_fd, &packet, sizeof(packet), MSG_DONTWAIT);
        if (received != (ssize_t)sizeof(packet)) break;
        if (packet.magic != RM_FRAME_MAGIC || packet.version != RM_FRAME_VERSION ||
            packet.size != sizeof(packet) ||
            packet.status != RM_FRAME_CONTROL_EXACT_REPAINT)
            break;
        client->pending_exact_repaint = 1;
    }
    return rm_frame_client_take_exact_repaint(client);
}

int rm_frame_client_take_exact_repaint(rm_frame_client* client) {
    int pending;
    if (client == NULL) return 0;
    pending = client->pending_exact_repaint;
    client->pending_exact_repaint = 0;
    return pending;
}

static int present_internal(rm_frame_client* client, uint64_t sequence,
                            uint64_t timestamp_ns, uint32_t buffer_index,
                            uint32_t pixel_format, uint32_t flags, int frame_fd,
                            uint32_t row_stride_bytes,
                            uint32_t hints, const rm_frame_rect* damage,
                            uint32_t damage_count, uint64_t acquire_wait_ns,
                            uint64_t copy_ns, char* error, size_t error_size) {
    uint8_t packet[sizeof(struct present_wire) + RM_FRAME_MAX_DAMAGE * sizeof(rm_frame_rect)];
    struct present_wire header;
    uint32_t valid = 0;
    if (client == NULL || sequence == 0 || sequence <= client->last_sequence ||
        buffer_index >= RM_FRAME_BUFFERS || damage == NULL || damage_count == 0 ||
        damage_count > RM_FRAME_MAX_DAMAGE ||
        (pixel_format != 1U && pixel_format != 2U && pixel_format != 3U) ||
        (frame_fd < 0 && row_stride_bytes != rm_frame_packed_stride(pixel_format)) ||
        (frame_fd >= 0 && (row_stride_bytes < rm_frame_packed_stride(pixel_format) ||
                          row_stride_bytes > RM_FRAME_MAX_STRIDE ||
                          row_stride_bytes % rm_frame_bytes_per_pixel(pixel_format) != 0)) ||
        ((flags & RM_FRAME_PRESENT_DIRECT_FD) != 0) != (frame_fd >= 0)) {
        set_error(error, error_size, "invalid presentation"); return -1;
    }
    header = (struct present_wire){RM_FRAME_MAGIC, RM_FRAME_VERSION, sizeof(header), sequence,
                                   timestamp_ns, buffer_index, hints, 0, flags,
                                   pixel_format, row_stride_bytes,
                                   acquire_wait_ns, copy_ns};
    memcpy(packet, &header, sizeof(header));
    for (uint32_t index = 0; index < damage_count; ++index) {
        rm_frame_rect rect = damage[index];
        int64_t right = (int64_t)rect.x + rect.width;
        int64_t bottom = (int64_t)rect.y + rect.height;
        if (rect.x < 0) rect.x = 0;
        if (rect.y < 0) rect.y = 0;
        if (right > RM_FRAME_WIDTH) right = RM_FRAME_WIDTH;
        if (bottom > RM_FRAME_HEIGHT) bottom = RM_FRAME_HEIGHT;
        rect.width = (int32_t)(right - rect.x);
        rect.height = (int32_t)(bottom - rect.y);
        if (rect.width <= 0 || rect.height <= 0) continue;
        memcpy(packet + sizeof(header) + valid * sizeof(rect), &rect, sizeof(rect));
        ++valid;
    }
    if (valid == 0) { set_error(error, error_size, "no visible damage"); return -1; }
    ((struct present_wire *)packet)->damage_count = valid;
    const size_t packet_size = sizeof(header) + valid * sizeof(rm_frame_rect);
    ssize_t sent;
    if (frame_fd >= 0) {
        char control[CMSG_SPACE(sizeof(int))] = {0};
        struct iovec io = {.iov_base = packet, .iov_len = packet_size};
        struct msghdr message = {.msg_iov = &io, .msg_iovlen = 1,
                                 .msg_control = control, .msg_controllen = sizeof(control)};
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &frame_fd, sizeof(frame_fd));
        sent = sendmsg(client->socket_fd, &message, MSG_NOSIGNAL);
    } else {
        sent = send(client->socket_fd, packet, packet_size, MSG_NOSIGNAL);
    }
    if (sent != (ssize_t)packet_size) {
        set_error(error, error_size, sent < 0 ? strerror(errno) : "short presentation write");
        return -1;
    }
    struct present_ack_wire acknowledgement;
    /* An unsolicited exact-repaint request is the same size as an
     * acknowledgement and carries a status no acknowledgement uses, so it can
     * arrive here without any framing ambiguity. Record it and keep reading
     * for this present's own acknowledgement. */
    for (;;) {
        const ssize_t received = recv(client->socket_fd, &acknowledgement,
                                      sizeof(acknowledgement), 0);
        if (received != (ssize_t)sizeof(acknowledgement) ||
            acknowledgement.magic != RM_FRAME_MAGIC ||
            acknowledgement.version != RM_FRAME_VERSION ||
            acknowledgement.size != sizeof(acknowledgement)) {
            set_error(error, error_size, received < 0 ? strerror(errno) :
                      "invalid or rejected presentation acknowledgement");
            return -1;
        }
        if (acknowledgement.status == RM_FRAME_CONTROL_EXACT_REPAINT) {
            client->pending_exact_repaint = 1;
            continue;
        }
        if ((acknowledgement.status != RM_FRAME_PRESENT_OK &&
             acknowledgement.status != RM_FRAME_PRESENT_REPAINT_REQUESTED) ||
            acknowledgement.buffer_index != buffer_index ||
            acknowledgement.sequence != sequence) {
            set_error(error, error_size, "invalid or rejected presentation acknowledgement");
            return -1;
        }
        break;
    }
    client->last_sequence = sequence;
    return acknowledgement.status;
}

int rm_frame_client_present(rm_frame_client* client, uint64_t sequence,
                            uint64_t timestamp_ns, uint32_t buffer_index,
                            uint32_t hints, const rm_frame_rect* damage,
                            uint32_t damage_count, char* error, size_t error_size) {
    return rm_frame_client_present_timed(client, sequence, timestamp_ns, buffer_index,
                                         hints, damage, damage_count, 0, 0,
                                         error, error_size);
}

int rm_frame_client_present_timed(rm_frame_client* client, uint64_t sequence,
                                  uint64_t timestamp_ns, uint32_t buffer_index,
                                  uint32_t hints, const rm_frame_rect* damage,
                                  uint32_t damage_count, uint64_t acquire_wait_ns,
                                  uint64_t copy_ns, char* error, size_t error_size) {
    const uint32_t format = client != NULL ? client->pixel_format : 1U;
    return present_internal(client, sequence, timestamp_ns, buffer_index, format, 0, -1,
                            rm_frame_packed_stride(format), hints, damage, damage_count,
                            acquire_wait_ns, copy_ns,
                            error, error_size);
}

int rm_frame_client_present_direct(rm_frame_client* client, uint64_t sequence,
                                   uint64_t timestamp_ns, int frame_fd,
                                   uint32_t row_stride_bytes, int rgba_order,
                                   uint32_t hints,
                                   const rm_frame_rect* damage,
                                   uint32_t damage_count, uint64_t acquire_wait_ns,
                                   char* error, size_t error_size) {
    return rm_frame_client_present_direct_format(
        client, sequence, timestamp_ns, frame_fd, row_stride_bytes,
        rgba_order ? RM_FRAME_PIXEL_FORMAT_RGBA8888 :
                     RM_FRAME_PIXEL_FORMAT_XRGB8888,
        hints, damage, damage_count, acquire_wait_ns, error, error_size);
}

int rm_frame_client_present_direct_format(
        rm_frame_client* client, uint64_t sequence, uint64_t timestamp_ns,
        int frame_fd, uint32_t row_stride_bytes, uint32_t pixel_format,
        uint32_t hints, const rm_frame_rect* damage, uint32_t damage_count,
        uint64_t acquire_wait_ns, char* error, size_t error_size) {
    if (!rm_frame_client_supports_direct_fd(client)) {
        set_error(error, error_size, "frame server does not support direct descriptors");
        return -1;
    }
    if (pixel_format == RM_FRAME_PIXEL_FORMAT_RGB565 &&
        !rm_frame_client_supports_rgb565(client)) {
        set_error(error, error_size, "frame server did not negotiate RGB565");
        return -1;
    }
    return present_internal(client, sequence, timestamp_ns, 0,
                            pixel_format, RM_FRAME_PRESENT_DIRECT_FD, frame_fd,
                            row_stride_bytes, hints, damage, damage_count,
                            acquire_wait_ns, 0,
                            error, error_size);
}

void rm_frame_client_close(rm_frame_client* client) {
    if (client == NULL) return;
    if (client->mapping != NULL) munmap(client->mapping, client->mapping_size);
    if (client->memory_fd >= 0) close(client->memory_fd);
    if (client->socket_fd >= 0) close(client->socket_fd);
    free(client);
}
