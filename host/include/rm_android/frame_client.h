/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Chalid Raqami */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RM_FRAME_PROTOCOL_VERSION 3U
#define RM_FRAME_HINT_INTERACTIVE (1U << 0)
#define RM_FRAME_HINT_TEXT (1U << 1)
#define RM_FRAME_HINT_COLOR (1U << 2)
#define RM_FRAME_HINT_ANIMATION (1U << 3)
#define RM_FRAME_HINT_INK (1U << 4)
#define RM_FRAME_HINT_FORCE_FULL (1U << 5)
#define RM_FRAME_HINT_STROKE_COMMITTED (1U << 6)
/* Bit 7 was used by the retired row-sampled motion experiment. Keep it
 * reserved so matched protocol-v3 binaries never reinterpret an old packet. */
/* Complete-buffer correctness tail after an acknowledged approximation. This
 * repairs exact pixels without requesting the flashing full-refresh waveform. */
#define RM_FRAME_HINT_EXACT_REPAIR (1U << 8)
/* Bit 9 was used by the retired bounded-overlay experiment. */

/* Successful presentation results. A repaint request means displayd consumed
 * or deliberately skipped this allocation, and HWC must schedule one complete
 * frame after the stream has been quiet for its bounded settle interval. */
#define RM_FRAME_PRESENT_OK 0
/* Not an acknowledgement: an unsolicited host request for one complete frame. */
#define RM_FRAME_CONTROL_EXACT_REPAINT 2
#define RM_FRAME_PRESENT_REPAINT_REQUESTED 1
#define RM_FRAME_PIXEL_FORMAT_XRGB8888 1U
#define RM_FRAME_PIXEL_FORMAT_RGBA8888 2U
#define RM_FRAME_PIXEL_FORMAT_RGB565 3U

typedef struct rm_frame_rect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
} rm_frame_rect;

typedef struct rm_frame_client rm_frame_client;

rm_frame_client* rm_frame_client_open(const char* socket_path, int rgba_order,
                                      char* error, size_t error_size);
/* Like rm_frame_client_open but negotiates an explicit source pixel format:
 * 1 = little-endian XRGB (B,G,R,X), 2 = RGBA, 3 = little-endian RGB565. A 565
 * client's staging buffer and wire are half-width; the host expands. */
rm_frame_client* rm_frame_client_open_format(const char* socket_path,
                                             uint32_t pixel_format,
                                             char* error, size_t error_size);
void* rm_frame_client_buffer(rm_frame_client* client, uint32_t buffer_index,
                             size_t* byte_count);
int rm_frame_client_supports_direct_fd(const rm_frame_client* client);
int rm_frame_client_supports_rgb565(const rm_frame_client* client);
int rm_frame_client_supports_exact_repair(const rm_frame_client* client);
int rm_frame_client_supports_repaint_push(const rm_frame_client* client);
/* Consumes any pending host repaint request. poll() reads the socket first and
 * must only be called while no present is awaiting its acknowledgement; take()
 * only reports what an acknowledgement read already observed. Both return
 * non-zero exactly once per request. */
int rm_frame_client_poll_exact_repaint(rm_frame_client* client);
int rm_frame_client_take_exact_repaint(rm_frame_client* client);
/* Non-consuming health probe. Returns 1 only after the peer has closed or the
 * socket has entered an unrecoverable error state; 0 means still usable. */
int rm_frame_client_is_disconnected(const rm_frame_client* client);
int rm_frame_client_present(rm_frame_client* client, uint64_t sequence,
                            uint64_t timestamp_ns, uint32_t buffer_index,
                            uint32_t hints, const rm_frame_rect* damage,
                            uint32_t damage_count, char* error, size_t error_size);
int rm_frame_client_present_timed(rm_frame_client* client, uint64_t sequence,
                                  uint64_t timestamp_ns, uint32_t buffer_index,
                                  uint32_t hints, const rm_frame_rect* damage,
                                  uint32_t damage_count, uint64_t acquire_wait_ns,
                                  uint64_t copy_ns, char* error, size_t error_size);
int rm_frame_client_present_direct(rm_frame_client* client, uint64_t sequence,
                                   uint64_t timestamp_ns, int frame_fd,
                                   uint32_t row_stride_bytes, int rgba_order, uint32_t hints,
                                   const rm_frame_rect* damage,
                                   uint32_t damage_count, uint64_t acquire_wait_ns,
                                   char* error, size_t error_size);
/* Explicit-format direct presentation. The legacy rgba_order wrapper remains
 * for 32-bit callers; RGB565 producers must use this entry point. */
int rm_frame_client_present_direct_format(
    rm_frame_client* client, uint64_t sequence, uint64_t timestamp_ns,
    int frame_fd, uint32_t row_stride_bytes, uint32_t pixel_format,
    uint32_t hints, const rm_frame_rect* damage, uint32_t damage_count,
    uint64_t acquire_wait_ns, char* error, size_t error_size);
void rm_frame_client_close(rm_frame_client* client);

#ifdef __cplusplus
}
#endif
