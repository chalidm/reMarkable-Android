/*
 * Copyright 2026 Chalid Raqami
 * SPDX-License-Identifier: Apache-2.0
 *
 * Minimal HWC 1.5 implementation for the reMarkable Paper Pro Android guest.
 * Android's composer@2.1 service wraps this through HWC2On1Adapter. All
 * Application layers normally compose into a BGRA client target, whose byte
 * layout already matches the panel's little-endian XRGB order. A single
 * full-screen, opaque, linear reDroid layer can instead travel directly. The
 * selected buffer and conservative damage are sent to the Linux display broker
 * over a bounded Unix socket protocol.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <gralloc_handle.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer.h>
#include <log/log.h>
#include <sync/sync.h>

#include <rm_frame_client.h>
#include <rm_gpu_full_policy.h>
#include <rm_repaint_policy.h>
#include <rm_retain_policy.h>
#include <rm_sync_fence.h>

#ifndef RM_HWC_WIDTH
#define RM_HWC_WIDTH 1620
#endif
#ifndef RM_HWC_HEIGHT
#define RM_HWC_HEIGHT 2160
#endif
#ifndef RM_HWC_DPI_THOUSANDTHS
#define RM_HWC_DPI_THOUSANDTHS 228000
#endif
#ifndef RM_HWC_CPU_ONLY
#define RM_HWC_CPU_ONLY 0
#endif
#ifndef RM_HWC_DEVICE_LABEL
#define RM_HWC_DEVICE_LABEL "Paper Pro"
#endif
#define FERRARI_WIDTH RM_HWC_WIDTH
#define FERRARI_HEIGHT RM_HWC_HEIGHT
#define FERRARI_DPI_THOUSANDTHS RM_HWC_DPI_THOUSANDTHS
#define FERRARI_LOW_VSYNC_PERIOD_NS 66666667LL
#define FERRARI_HIGH_VSYNC_PERIOD_NS 33333333LL
#define FERRARI_CONFIG_COUNT 2U
#define FERRARI_FRAME_PIXELS ((size_t)FERRARI_WIDTH * FERRARI_HEIGHT)
#define FERRARI_MAX_STRIDE_BYTES (64U * 1024U)
#define FERRARI_FRAME_SOCKET "/dev/remarkable/frame.sock"
#define FERRARI_RECONNECT_NS 1000000000ULL
#define FERRARI_NUDGE_INTERVAL_NS 1000000000ULL
#define FERRARI_LOG_INTERVAL_NS 10000000000ULL
#define FERRARI_INTERACTIVE_NS 350000000ULL
#define FERRARI_HOST_REPAINT_SETTLE_NS 300000000ULL
#define FERRARI_RETAINED_BARS_PROPERTY "debug.rm.hwc.retained_system_bars"
#define FERRARI_MAX_DAMAGE 64U
#define REDROID_GRALLOC_PERFORM_GET_BUFFER_INFO 0x524d0001
#define FERRARI_DIRECT_FD_PROPERTY "debug.rm.hwc.direct_fd"
#define FERRARI_COMPOSITION_FORMAT_PROPERTY "ro.surface_flinger.default_composition_pixel_format"
#define FERRARI_DISPLAY_MODE_FILE "/dev/remarkable/display-mode"

/* Values 1-3 belonged to retired experimental colour paths. The remaining
 * numbers stay stable so dump output and recorded traces remain comparable. */
enum ferrari_layer_render_path {
    FERRARI_LAYER_RENDER_ESTABLISHED = 0,
    /* Color #6. SurfaceFlinger always produces a complete client target and
     * HWC always transmits it; displayd's panel-visible RGB comparison, rather
     * than producer damage metadata, is the sole admission gate. */
    FERRARI_LAYER_RENDER_GPU_FULL = 4,
};

struct redroid_buffer_info {
    int width;
    int height;
    int stride;
    int format;
    int usage;
    int offset;
    int size;
    int fd;
    int linear;
};

struct ferrari_damage_set {
    rm_frame_rect rects[FERRARI_MAX_DAMAGE];
    uint32_t count;
};

/* Why a frame could not keep the system bars on the panel. Counted rather
 * than logged: the useful question is which reason dominates over an hour of
 * ordinary use, not which one fired once. */
/* Mirrors enum rm_retain_reject so the shared rules and these counters agree. */
enum ferrari_retain_reject {
    FERRARI_RETAIN_REJECT_NONE = RM_RETAIN_REJECT_NONE,
    FERRARI_RETAIN_REJECT_DISABLED = RM_RETAIN_REJECT_DISABLED,
    FERRARI_RETAIN_REJECT_NO_DIRECT = RM_RETAIN_REJECT_NO_DIRECT,
    FERRARI_RETAIN_REJECT_LAYER_COUNT = RM_RETAIN_REJECT_LAYER_COUNT,
    FERRARI_RETAIN_REJECT_NO_APP_LAYER = RM_RETAIN_REJECT_NO_APP_LAYER,
    FERRARI_RETAIN_REJECT_EXTRA_LAYER = RM_RETAIN_REJECT_EXTRA_LAYER,
    FERRARI_RETAIN_REJECT_BLENDING = RM_RETAIN_REJECT_BLENDING,
    FERRARI_RETAIN_REJECT_GEOMETRY = RM_RETAIN_REJECT_GEOMETRY,
    FERRARI_RETAIN_REJECT_TRANSFORM = RM_RETAIN_REJECT_TRANSFORM,
    FERRARI_RETAIN_REJECT_FORMAT = RM_RETAIN_REJECT_FORMAT,
    FERRARI_RETAIN_REJECT_CHANGED_STRIP = RM_RETAIN_REJECT_CHANGED_STRIP,
    FERRARI_RETAIN_REJECT_NO_BASELINE = RM_RETAIN_REJECT_NO_BASELINE,
    FERRARI_RETAIN_REJECT_REPAIR_REQUEST = RM_RETAIN_REJECT_REPAIR_REQUEST,
    FERRARI_RETAIN_REJECT_COUNT = RM_RETAIN_REJECT_COUNT
};

/* A recognized full-width system strip: the collapsed status bar at the top and
 * the navigation bar at the bottom. */
struct ferrari_strip {
    int present;
    int32_t top;
    int32_t bottom;
    buffer_handle_t handle;
};

struct ferrari_present_job {
    int valid;
    enum ferrari_layer_render_path layer_render_path;
    int frame_fd;
    int acquire_fence_fd;
    uint64_t completion_handle;
    uint32_t row_stride_bytes;
    uint32_t pixel_format;
    uint32_t hints;
    uint64_t timestamp_ns;
    /* Non-zero when this present is the complete client composition that a
     * later retained frame will rely on. The generation is checked again at
     * acknowledgement so a topology change in between cannot validate it. */
    uint64_t establishes_baseline_generation;
    int retained_bars;
    struct ferrari_damage_set damage;
};

struct ferrari_hwc_context {
    hwc_composer_device_1_t device;
    const gralloc_module_t* gralloc;
    rm_frame_client* frame_client;
    const hwc_procs_t* procs;
    /* Vsync callbacks must never queue behind a 13 MiB copy or synchronous
     * panel ACK. State and presentation therefore have independent locks. */
    pthread_mutex_t state_mutex;
    pthread_mutex_t present_mutex;
    pthread_cond_t condition;
    pthread_t vsync_thread;
    uint64_t sequence;
    uint64_t last_present_ns;
    uint64_t next_connect_ns;
    uint64_t last_error_log_ns;
    uint64_t presented_frames;
    uint64_t dropped_frames;
    uint64_t direct_frames;
    uint64_t staging_frames;
    uint64_t direct_layer_frames;
    uint64_t direct_layer_candidates;
    uint64_t gpu_full_switches;
    uint64_t gpu_full_frames;
    uint64_t gpu_full_candidates;
    uint64_t gpu_full_failures;
    uint64_t gpu_full_initial_empty_targets;
    uint64_t gpu_full_missing_targets;
    uint32_t gpu_full_last_missing_layers;
    uint64_t gpu_full_unchanged_skips;
    enum ferrari_layer_render_path layer_render_this_frame;
    enum ferrari_layer_render_path requested_layer_render_path;
    /* Retained system bars: keep the unchanged status and navigation bars on
     * the panel and send only the application layer, so an ordinary scroll
     * costs no full-screen client composition. */
    int retained_bars_enabled;
    int retain_bars_this_frame;
    struct ferrari_strip retain_top;
    struct ferrari_strip retain_bottom;
    /* Bumped whenever the strip set changes shape or content. A baseline is
     * only usable for the generation it was captured in. */
    uint64_t strip_generation;
    uint64_t baseline_generation;
    int baseline_valid;
    int baseline_request_pending;
    uint64_t retained_frames;
    uint64_t retain_rejections[FERRARI_RETAIN_REJECT_COUNT];
    /* Attribution for CHANGED_STRIP specifically. A bar that is genuinely
     * redrawing, one that moved, and one whose buffer identity is simply not
     * stable across compositions are indistinguishable in the reject count,
     * and only the first is the caller's own doing. */
    uint64_t strip_changes[RM_STRIP_CHANGE_COUNT];
    /* Strips that reported surface damage while their buffer and geometry were
     * identical. HWC1 damage is sticky, so this is expected to be large and is
     * kept as an observation only; a shared-buffer producer mutating one buffer
     * in place would look the same, and that is the case which would need a
     * rethink of the identity test. */
    uint64_t strip_stale_damage;
    uint64_t layer_count_histogram[8];
    uint64_t acquire_wait_target_ns;
    uint64_t acquire_wait_layer_ns;
    uint64_t acquire_wait_ns;
    uint64_t acquire_wait_max_ns;
    uint64_t copy_ns;
    uint64_t copy_max_ns;
    uint64_t ipc_ns;
    uint64_t ipc_max_ns;
    uint64_t vsync_callbacks;
    uint64_t vsync_missed;
    uint64_t vsync_late_max_ns;
    uint64_t vsync_period_ns;
    uint64_t config_switches;
    int active_config;
    int needs_full_refresh;
    int needs_exact_repair;
    int vsync_enabled;
    int blanked;
    int stopping;
    /* Why the last direct-FD probe rejected the source buffer, as a bit set,
     * plus the raw values the gralloc reported. Purely diagnostic: the
     * counters above say direct never happens, this says why. */
    uint32_t direct_probe_reasons;
    int direct_probe_result;
    int direct_probe_data_owner;
    struct redroid_buffer_info direct_probe_info;
    /* Direct-present worker. set() returns a genuine sync_file immediately;
     * the worker signals it only after the host ACK proves displayd ended CPU
     * access to the DMA-BUF. All frame-client IPC is serialized by
     * client_mutex; present_mutex only guards bounded queue/fence state and is
     * never held across IPC. Lock order: client_mutex outer, present_mutex
     * inner, never the reverse. */
    pthread_mutex_t client_mutex;
    pthread_cond_t present_available;
    /* Present-domain cache of the broker's direct-FD capability, refreshed on
     * every (re)connect; optimistic before the first connect so early frames
     * take the fast path against our own protocol-3 host. */
    int client_supports_direct;
    /* SF composes to an RGB565 client target (property=4); staging is 565. */
    int client_target_565;
    /* Actual staging encoding negotiated with the host. It is normally 565,
     * but falls back to XRGB when a new guest is paired with an old host. */
    uint32_t client_staging_format;
    int client_supports_rgb565;
    int client_supports_exact_repair;
    pthread_t present_thread;
    int present_thread_started;
    int present_worker_stop;
    int present_in_flight;
    uint64_t in_flight_completion_handle;
    uint64_t coalesced_frames;
    uint64_t queue_wait_ns;
    uint64_t queue_wait_max_ns;
    uint64_t present_age_ns;
    uint64_t present_age_max_ns;
    uint64_t release_fences_created;
    uint64_t release_fences_signaled;
    uint64_t release_fence_errors;
    uint64_t release_fence_watchdog_signals;
    int fence_controller_fd;
    /* Reconnect nudge. Reconnection only ever happens inside a present, so a
     * broker restart while SurfaceFlinger is idle used to leave the panel
     * dead forever: no damage, no present, no reconnect. While the link is
     * down this thread asks SurfaceFlinger for one composition per second
     * (procs->invalidate only schedules work on SurfaceFlinger's own thread);
     * the resulting present re-establishes the connection. All fields are in
     * the present_mutex domain. */
    pthread_cond_t nudge_condition;
    pthread_t nudge_thread;
    int nudge_thread_started;
    int nudge_stop;
    int broker_connected;
    /* A capability-negotiated positive ACK means displayd intentionally
     * skipped an obsolete motion frame. Rearm on every such ACK and
     * invalidate exactly once after the stream has been quiet long enough. */
    uint64_t host_repaint_due_ns;
    uint64_t host_repaint_acks;
    uint64_t host_repaint_requests;
    struct ferrari_present_job pending_direct;
};

struct ferrari_display_profile {
    enum ferrari_layer_render_path render_path;
};

enum {
    FERRARI_PROBE_NO_PERFORM = 1u << 0,
    FERRARI_PROBE_PERFORM_FAILED = 1u << 1,
    FERRARI_PROBE_NOT_LINEAR = 1u << 2,
    FERRARI_PROBE_BAD_FD = 1u << 3,
    FERRARI_PROBE_BAD_OFFSET = 1u << 4,
    FERRARI_PROBE_BAD_GEOMETRY = 1u << 5,
    FERRARI_PROBE_BAD_STRIDE = 1u << 6,
    FERRARI_PROBE_BAD_SIZE = 1u << 7,
    FERRARI_PROBE_BAD_FORMAT = 1u << 8,
    FERRARI_PROBE_BAD_FSTAT = 1u << 9,
};

static uint64_t monotonic_ns(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_nsec;
}

static int ferrari_format_bytes_per_pixel(int format) {
    switch (format) {
    case HAL_PIXEL_FORMAT_RGB_565:
        return 2;
    case HAL_PIXEL_FORMAT_BGRA_8888:
    case HAL_PIXEL_FORMAT_RGBA_8888:
        return 4;
    default:
        return 0;
    }
}

static uint32_t ferrari_wire_pixel_format(int format) {
    if (format == HAL_PIXEL_FORMAT_RGB_565)
        return RM_FRAME_PIXEL_FORMAT_RGB565;
    if (format == HAL_PIXEL_FORMAT_RGBA_8888)
        return RM_FRAME_PIXEL_FORMAT_RGBA8888;
    if (format == HAL_PIXEL_FORMAT_BGRA_8888)
        return RM_FRAME_PIXEL_FORMAT_XRGB8888;
    return 0;
}

static int ferrari_wire_bytes_per_pixel(uint32_t format) {
    return format == RM_FRAME_PIXEL_FORMAT_RGB565 ? 2 : 4;
}

static int ferrari_client_target_uses_rgb565(void) {
    char format_value[PROP_VALUE_MAX] = {0};
    return __system_property_get(FERRARI_COMPOSITION_FORMAT_PROPERTY,
                                 format_value) > 0 &&
           atoi(format_value) == HAL_PIXEL_FORMAT_RGB_565;
}

/*
 * Runtime diagnostic/correctness gate for the direct DMA-BUF reader.  It is
 * intentionally a debug property rather than a build-time choice: the normal
 * default remains zero-copy, while setting the property to 0 immediately
 * routes the SurfaceFlinger client target through gralloc's synchronized lock
 * and the protocol staging buffer.  This keeps Mesa/etnaviv composition active
 * and isolates host DMA-BUF consumption from application rendering.  Reading
 * the property once per 15 Hz prepare/present is negligible and makes the
 * experiment reversible without replacing another binary.
 */
static int direct_fd_enabled(void) {
    char value[PROP_VALUE_MAX] = {0};
    if (RM_HWC_CPU_ONLY) return 0;
    const int length = __system_property_get(FERRARI_DIRECT_FD_PROPERTY, value);
    if (length <= 0) return 1;
    return strcmp(value, "0") != 0 && strcasecmp(value, "false") != 0 &&
           strcasecmp(value, "off") != 0 && strcasecmp(value, "no") != 0;
}

/* androidd atomically publishes the foreground profile into the host runtime
 * directory, bind-mounted read-only here. Only the first line selects the
 * explicit render mode; later profile fields belong to host-side policy. */
static struct ferrari_display_profile selected_display_profile(void) {
    struct ferrari_display_profile profile;
    char value[256] = {0};
    char* newline;
    ssize_t count;
    int fd = open(FERRARI_DISPLAY_MODE_FILE, O_RDONLY | O_CLOEXEC);
    memset(&profile, 0, sizeof(profile));
    profile.render_path = FERRARI_LAYER_RENDER_ESTABLISHED;
    if (fd < 0) return profile;
    do {
        count = read(fd, value, sizeof(value) - 1U);
    } while (count < 0 && errno == EINTR);
    close(fd);
    if (count <= 0) return profile;
    value[count] = '\0';
    newline = strchr(value, '\n');
    if (newline != NULL) *newline = '\0';
    /* Only Color #6 selects a non-established render path. The retired clean
     * modes #1-#5 (color_full, color_full_multi, color_full_cpu,
     * color_full_gpu, color_full_ghost) fall through to the established path
     * exactly like any unknown value. */
    if (strcmp(value, "color_full_gpu_ghost") == 0) {
        profile.render_path = FERRARI_LAYER_RENDER_GPU_FULL;
    }
    return profile;
}

static enum ferrari_layer_render_path selected_layer_render_path(void) {
    return selected_display_profile().render_path;
}

static const char* layer_render_path_name(enum ferrari_layer_render_path path) {
    switch (path) {
    case FERRARI_LAYER_RENDER_GPU_FULL: return "gpu-full";
    case FERRARI_LAYER_RENDER_ESTABLISHED: return "established";
    }
    return "established";
}

/* Only Color #6 selects a complete-scene render path now. Entering or leaving
 * it invalidates the retained-bar baseline and asks for one exact composition
 * so the host canonical is rebuilt from a complete target rather than from
 * incremental damage of a different scene. */
static int gpu_full_transition_requires_exact(
        enum ferrari_layer_render_path before,
        enum ferrari_layer_render_path after) {
    return before != after &&
        (before == FERRARI_LAYER_RENDER_GPU_FULL ||
         after == FERRARI_LAYER_RENDER_GPU_FULL);
}

/* Called with present_mutex held. */
static void note_gpu_render_success_locked(
        struct ferrari_hwc_context* context,
        enum ferrari_layer_render_path path) {
    if (path == FERRARI_LAYER_RENDER_GPU_FULL)
        ++context->gpu_full_frames;
}

static void note_gpu_render_failure_locked(
        struct ferrari_hwc_context* context,
        enum ferrari_layer_render_path path) {
    if (path == FERRARI_LAYER_RENDER_GPU_FULL)
        ++context->gpu_full_failures;
}

/* Called with present_mutex held. */
static void arm_host_repaint(struct ferrari_hwc_context* context, uint64_t now) {
    /* A positive ACK is authoritative: displayd discarded an obsolete frame
     * before touching its DMA-BUF. Ask for one exact tail only after the
     * latest-frame stream has genuinely gone quiet. */
    context->host_repaint_due_ns = now + FERRARI_HOST_REPAINT_SETTLE_NS;
    ++context->host_repaint_acks;
    pthread_cond_broadcast(&context->nudge_condition);
}

/* Called with present_mutex held. An unsolicited push is displayd saying it
 * needs one repair-composed frame now. Routing it through the quiet-tail
 * debounce made it ineffective for a continuously animating producer because
 * every ACK rearmed the debounce. Service it immediately so the next
 * composition is marked for repair, and the nudge thread schedules one if the
 * application pauses. */
static void service_host_push(struct ferrari_hwc_context* context, uint64_t now) {
    ++context->host_repaint_requests;
    if (!context->needs_full_refresh) context->needs_exact_repair = 1;
    context->host_repaint_due_ns = now;
    pthread_cond_broadcast(&context->nudge_condition);
}

/* Called with present_mutex held. When consume_repaint is true, the repaint
 * represented by these hints is claimed before the lock is dropped. A newer
 * host request can then arrive during IPC without an older ACK erasing it. */
static uint32_t frame_hints(struct ferrari_hwc_context* context, uint64_t now,
                            int consume_repaint) {
    uint32_t hints = RM_FRAME_HINT_TEXT | RM_FRAME_HINT_STROKE_COMMITTED;
    const int interactive = context->last_present_ns != 0 &&
        now - context->last_present_ns < FERRARI_INTERACTIVE_NS;
    const struct rm_repaint_transition repaint = rm_claim_repaint(
        context->needs_full_refresh, context->needs_exact_repair,
        consume_repaint);
    if (consume_repaint) {
        context->needs_full_refresh = repaint.full_pending;
        context->needs_exact_repair = repaint.exact_pending;
    }
    if (interactive) hints |= RM_FRAME_HINT_INTERACTIVE | RM_FRAME_HINT_ANIMATION;
    if (repaint.claim == RM_REPAINT_CLAIM_FULL) {
        hints |= RM_FRAME_HINT_FORCE_FULL;
        context->host_repaint_due_ns = 0;
    } else if (repaint.claim == RM_REPAINT_CLAIM_EXACT) {
        hints |= RM_FRAME_HINT_EXACT_REPAIR;
        context->host_repaint_due_ns = 0;
    }
    return hints;
}

static struct timespec timespec_from_ns(uint64_t deadline) {
    struct timespec value;
    value.tv_sec = (time_t)(deadline / 1000000000ULL);
    value.tv_nsec = (long)(deadline % 1000000000ULL);
    return value;
}

static void accumulate_timing(uint64_t* total, uint64_t* maximum, uint64_t value) {
    *total += value;
    if (value > *maximum) *maximum = value;
}

static struct ferrari_hwc_context* to_context(hwc_composer_device_1_t* device) {
    return (struct ferrari_hwc_context*)device;
}

static void close_fence(int* fence_fd) {
    if (fence_fd == NULL || *fence_fd < 0) return;
    close(*fence_fd);
    *fence_fd = -1;
}

static int wait_and_close_fence(int* fence_fd) {
    int result = 0;
    if (fence_fd == NULL || *fence_fd < 0) return 0;
    if (sync_wait(*fence_fd, 3000) < 0) result = -errno;
    close_fence(fence_fd);
    return result;
}

/* All helpers below are called with present_mutex held. The controller ioctl
 * never waits for GPU or host work: it only creates or signals a dma_fence. */
static int create_completion_fence_locked(struct ferrari_hwc_context* context,
                                          const char* name,
                                          uint64_t* handle) {
    struct rm_sync_fence_create request;
    int result;
    memset(&request, 0, sizeof(request));
    snprintf(request.name, sizeof(request.name), "%s", name);
    do {
        result = ioctl(context->fence_controller_fd,
                       RM_SYNC_FENCE_IOC_CREATE, &request);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        ++context->release_fence_errors;
        return -errno;
    }
    if (request.fence_fd < 0 || request.handle == 0) {
        if (request.fence_fd >= 0) close(request.fence_fd);
        ++context->release_fence_errors;
        return -EIO;
    }
    *handle = request.handle;
    ++context->release_fences_created;
    return request.fence_fd;
}

static void signal_completion_locked(struct ferrari_hwc_context* context,
                                     uint64_t* handle, int error) {
    struct rm_sync_fence_signal request;
    int result;
    if (handle == NULL || *handle == 0) return;
    memset(&request, 0, sizeof(request));
    request.handle = *handle;
    request.error = error < 0 ? error : 0;
    do {
        result = ioctl(context->fence_controller_fd,
                       RM_SYNC_FENCE_IOC_SIGNAL, &request);
    } while (result < 0 && errno == EINTR);
    if (result == 0) ++context->release_fences_signaled;
    else if (errno != ENOENT) ++context->release_fence_errors;
    *handle = 0;
}

static void close_present_job(struct ferrari_present_job* job) {
    if (job == NULL || !job->valid) return;
    close_fence(&job->acquire_fence_fd);
    if (job->frame_fd >= 0) {
        close(job->frame_fd);
        job->frame_fd = -1;
    }
    job->valid = 0;
}

/* Broker death is asymmetric: displayd can disappear while SurfaceFlinger is
 * waiting on fences whose handles live only here. Fail every controller-owned
 * fence open and discard pending reads before allowing a reconnect. */
static void fail_all_completions_locked(struct ferrari_hwc_context* context,
                                        int error) {
    struct rm_sync_fence_signal_all request;
    uint64_t outstanding = context->release_fences_created >=
            context->release_fences_signaled
        ? context->release_fences_created - context->release_fences_signaled : 0;
    int result;
    memset(&request, 0, sizeof(request));
    request.error = error < 0 ? error : -ECANCELED;
    do {
        result = ioctl(context->fence_controller_fd,
                       RM_SYNC_FENCE_IOC_SIGNAL_ALL, &request);
    } while (result < 0 && errno == EINTR);
    if (result == 0) {
        context->release_fences_signaled += outstanding;
        context->release_fence_watchdog_signals += outstanding;
    } else {
        ++context->release_fence_errors;
    }
    context->in_flight_completion_handle = 0;
    context->pending_direct.completion_handle = 0;
    close_present_job(&context->pending_direct);
}

static void log_frame_error(struct ferrari_hwc_context* context, uint64_t now,
                            const char* operation, const char* detail) {
    if (context->last_error_log_ns != 0 &&
        now - context->last_error_log_ns < FERRARI_LOG_INTERVAL_NS) return;
    context->last_error_log_ns = now;
    ALOGE("%s: %s", operation, detail != NULL ? detail : "unknown error");
}

/* Caller holds client_mutex; present_mutex is taken briefly for the repaint
 * and connection flags (lock order: client outer, present inner). Waking the
 * nudge thread here is what guarantees a retry even if no present ever
 * happens again on its own. */
static void disconnect_frame_client(struct ferrari_hwc_context* context, uint64_t now) {
    rm_frame_client_close(context->frame_client);
    context->frame_client = NULL;
    context->next_connect_ns = now + FERRARI_RECONNECT_NS;
    pthread_mutex_lock(&context->present_mutex);
    fail_all_completions_locked(context, -ENOTCONN);
    context->needs_full_refresh = 1;
    context->needs_exact_repair = 0;
    context->broker_connected = 0;
    context->client_supports_exact_repair = 0;
    context->client_supports_rgb565 = 0;
    context->client_staging_format = RM_FRAME_PIXEL_FORMAT_XRGB8888;
    context->host_repaint_due_ns = 0;
    /* A new connection means a new host canonical image. Nothing may be
     * retained against the one this session established. */
    context->baseline_valid = 0;
    context->baseline_request_pending = 1;
    context->retain_bars_this_frame = 0;
    context->layer_render_this_frame = FERRARI_LAYER_RENDER_ESTABLISHED;
    pthread_cond_broadcast(&context->present_available);
    pthread_cond_broadcast(&context->nudge_condition);
    pthread_mutex_unlock(&context->present_mutex);
}

static int ensure_frame_client(struct ferrari_hwc_context* context, uint64_t now) {
    char error[160] = {0};
    if (context->frame_client != NULL) return 0;
    if (now < context->next_connect_ns) return -EAGAIN;
    /* The client target format is fixed by SurfaceFlinger's composition
     * property at boot; the guest side keys off it so gralloc, the copy and
     * the wire agree. 4 == HAL_PIXEL_FORMAT_RGB_565; otherwise 32-bit XRGB
     * (rgba_order=0, B,G,R,X bytes). */
    context->client_target_565 = ferrari_client_target_uses_rgb565();
    context->client_staging_format = context->client_target_565
        ? RM_FRAME_PIXEL_FORMAT_RGB565 : RM_FRAME_PIXEL_FORMAT_XRGB8888;
    context->frame_client = rm_frame_client_open_format(
        FERRARI_FRAME_SOCKET, context->client_staging_format,
        error, sizeof(error));
    if (context->frame_client == NULL && context->client_target_565) {
        char rgb565_error[sizeof(error)];
        memcpy(rgb565_error, error, sizeof(rgb565_error));
        memset(error, 0, sizeof(error));
        context->client_staging_format = RM_FRAME_PIXEL_FORMAT_XRGB8888;
        context->frame_client = rm_frame_client_open_format(
            FERRARI_FRAME_SOCKET, context->client_staging_format,
            error, sizeof(error));
        if (context->frame_client != NULL) {
            ALOGW("frame broker lacks RGB565 (%s); using safe XRGB staging fallback",
                  rgb565_error);
        }
    }
    if (context->frame_client == NULL) {
        context->next_connect_ns = now + FERRARI_RECONNECT_NS;
        log_frame_error(context, now, "frame broker connection", error);
        return -ENOTCONN;
    }
    context->next_connect_ns = 0;
    pthread_mutex_lock(&context->present_mutex);
    context->needs_full_refresh = 1;
    context->needs_exact_repair = 0;
    context->broker_connected = 1;
    context->client_supports_direct =
        rm_frame_client_supports_direct_fd(context->frame_client);
    context->client_supports_rgb565 =
        rm_frame_client_supports_rgb565(context->frame_client);
    context->client_supports_exact_repair =
        rm_frame_client_supports_exact_repair(context->frame_client);
    pthread_mutex_unlock(&context->present_mutex);
    ALOGI("connected to Paper Pro frame broker at %s staging_format=%u rgb565=%d",
          FERRARI_FRAME_SOCKET, context->client_staging_format,
          context->client_supports_rgb565);
    return 0;
}

static rm_frame_rect clip_damage(rm_frame_rect rect) {
    int64_t right = (int64_t)rect.x + rect.width;
    int64_t bottom = (int64_t)rect.y + rect.height;
    if (rect.x < 0) rect.x = 0;
    if (rect.y < 0) rect.y = 0;
    if (right > FERRARI_WIDTH) right = FERRARI_WIDTH;
    if (bottom > FERRARI_HEIGHT) bottom = FERRARI_HEIGHT;
    rect.width = (int32_t)(right - rect.x);
    rect.height = (int32_t)(bottom - rect.y);
    if (rect.width <= 0 || rect.height <= 0)
        return (rm_frame_rect){0, 0, 0, 0};
    return rect;
}

static int damage_touches(rm_frame_rect left, rm_frame_rect right) {
    return left.x <= right.x + right.width && right.x <= left.x + left.width &&
           left.y <= right.y + right.height && right.y <= left.y + left.height;
}

static rm_frame_rect unite_damage(rm_frame_rect left, rm_frame_rect right) {
    const int32_t x = left.x < right.x ? left.x : right.x;
    const int32_t y = left.y < right.y ? left.y : right.y;
    const int32_t left_right = left.x + left.width;
    const int32_t right_right = right.x + right.width;
    const int32_t left_bottom = left.y + left.height;
    const int32_t right_bottom = right.y + right.height;
    const int32_t combined_right = left_right > right_right ? left_right : right_right;
    const int32_t combined_bottom = left_bottom > right_bottom ? left_bottom : right_bottom;
    return (rm_frame_rect){x, y, combined_right - x, combined_bottom - y};
}

static uint64_t damage_area(rm_frame_rect rect) {
    return (uint64_t)rect.width * (uint64_t)rect.height;
}

static void add_damage(struct ferrari_damage_set* set, rm_frame_rect rect) {
    uint32_t index = 0;
    rect = clip_damage(rect);
    if (rect.width <= 0 || rect.height <= 0) return;
    while (index < set->count) {
        if (!damage_touches(set->rects[index], rect)) {
            ++index;
            continue;
        }
        rect = unite_damage(set->rects[index], rect);
        set->rects[index] = set->rects[set->count - 1U];
        --set->count;
        index = 0;
    }
    if (set->count < FERRARI_MAX_DAMAGE) {
        set->rects[set->count++] = rect;
        return;
    }

    /* Preserve exact coverage while bounding the wire protocol: merge the new
     * rectangle with the existing rectangle that adds the least extra area. */
    {
        uint32_t best = 0;
        uint64_t best_cost = UINT64_MAX;
        for (index = 0; index < set->count; ++index) {
            const rm_frame_rect combined = unite_damage(set->rects[index], rect);
            const uint64_t cost = damage_area(combined) - damage_area(set->rects[index]);
            if (cost < best_cost) {
                best = index;
                best_cost = cost;
            }
        }
        set->rects[best] = unite_damage(set->rects[best], rect);
    }
}

static void set_full_damage(struct ferrari_damage_set* set) {
    set->count = 1;
    set->rects[0] = (rm_frame_rect){0, 0, FERRARI_WIDTH, FERRARI_HEIGHT};
}

static int32_t floor_to_int(double value) {
    const int32_t truncated = (int32_t)value;
    return (double)truncated > value ? truncated - 1 : truncated;
}

static int32_t ceil_to_int(double value) {
    const int32_t truncated = (int32_t)value;
    return (double)truncated < value ? truncated + 1 : truncated;
}

static rm_frame_rect display_frame_damage(const hwc_layer_1_t* layer) {
    return (rm_frame_rect){layer->displayFrame.left, layer->displayFrame.top,
                           layer->displayFrame.right - layer->displayFrame.left,
                           layer->displayFrame.bottom - layer->displayFrame.top};
}

static void add_layer_damage(struct ferrari_damage_set* set, const hwc_layer_1_t* layer) {
    const rm_frame_rect display = display_frame_damage(layer);
    const hwc_region_t* surface = &layer->surfaceDamage;
    uint32_t index;
    const double crop_width = layer->sourceCropf.right - layer->sourceCropf.left;
    const double crop_height = layer->sourceCropf.bottom - layer->sourceCropf.top;
    if (display.width <= 0 || display.height <= 0) return;
    if (surface->numRects == 0 || surface->rects == NULL || layer->transform != 0 ||
        crop_width <= 0.0 || crop_height <= 0.0) {
        add_damage(set, display);
        return;
    }
    if (surface->numRects == 1 && surface->rects[0].left == surface->rects[0].right &&
        surface->rects[0].top == surface->rects[0].bottom) return;

    for (index = 0; index < surface->numRects; ++index) {
        const hwc_rect_t source = surface->rects[index];
        const double left = source.left > layer->sourceCropf.left
                                ? source.left : layer->sourceCropf.left;
        const double top = source.top > layer->sourceCropf.top
                               ? source.top : layer->sourceCropf.top;
        const double right = source.right < layer->sourceCropf.right
                                 ? source.right : layer->sourceCropf.right;
        const double bottom = source.bottom < layer->sourceCropf.bottom
                                  ? source.bottom : layer->sourceCropf.bottom;
        int32_t mapped_left;
        int32_t mapped_top;
        int32_t mapped_right;
        int32_t mapped_bottom;
        if (right <= left || bottom <= top) continue;
        mapped_left = floor_to_int(display.x +
            (left - layer->sourceCropf.left) * display.width / crop_width);
        mapped_top = floor_to_int(display.y +
            (top - layer->sourceCropf.top) * display.height / crop_height);
        mapped_right = ceil_to_int(display.x +
            (right - layer->sourceCropf.left) * display.width / crop_width);
        mapped_bottom = ceil_to_int(display.y +
            (bottom - layer->sourceCropf.top) * display.height / crop_height);
        if (mapped_left < display.x) mapped_left = display.x;
        if (mapped_top < display.y) mapped_top = display.y;
        if (mapped_right > display.x + display.width) mapped_right = display.x + display.width;
        if (mapped_bottom > display.y + display.height) mapped_bottom = display.y + display.height;
        add_damage(set, (rm_frame_rect){mapped_left, mapped_top,
                                        mapped_right - mapped_left,
                                        mapped_bottom - mapped_top});
    }
}

static void collect_damage(const hwc_display_contents_1_t* contents,
                           const hwc_layer_1_t* source_layer, int force_full,
                           struct ferrari_damage_set* set) {
    memset(set, 0, sizeof(*set));
    if (force_full) {
        set_full_damage(set);
        return;
    }
    /* HWC2On1Adapter marks HWC_GEOMETRY_CHANGED whenever SurfaceFlinger
     * rewrites a geometry field, even when the value is unchanged.  On this
     * client-composed display that happens during ordinary content updates
     * and would widen every otherwise-bounded frame to the whole panel.
     *
     * The source layer's damage is the authoritative correctness signal here:
     * SurfaceFlinger declares unknown/full client-target damage for real
     * geometry changes, and add_layer_damage() already maps zero rectangles to
     * the complete display frame.  A promoted direct layer is constrained to
     * an opaque, untransformed, full-panel mapping.  Therefore the adapter's
     * coarse flag cannot add safety beyond the damage declaration, but it can
     * destroy all damage-guided differ savings.
     */
    (void)contents;
    /* For client composition, BufferQueue's framebuffer-target damage is the
     * accumulated region needed to bring the particular rotating target up to
     * date. Unioning only the current app-layer damage loses changes made while
     * that target was idle, and stale tiles then alternate as SF reuses it.
     * A promoted overlay is its own source and keeps using layer damage. */
    if (source_layer != NULL) add_layer_damage(set, source_layer);
}

static uint16_t pack_rgb565(uint8_t red, uint8_t green, uint8_t blue) {
    return (uint16_t)(((uint16_t)(red >> 3U) << 11U) |
                      ((uint16_t)(green >> 2U) << 5U) |
                      (uint16_t)(blue >> 3U));
}

static void copy_damage(uint8_t* destination, const uint8_t* source,
                        const struct ferrari_damage_set* damage,
                        int source_format, uint32_t destination_format,
                        int source_stride) {
    const int source_bpp = ferrari_format_bytes_per_pixel(source_format);
    const int destination_bpp = ferrari_wire_bytes_per_pixel(destination_format);
    uint32_t rect_index;
    if (source_bpp == 0) return;
    for (rect_index = 0; rect_index < damage->count; ++rect_index) {
        const rm_frame_rect rect = damage->rects[rect_index];
        int32_t y;
        for (y = rect.y; y < rect.y + rect.height; ++y) {
            const size_t destination_offset =
                ((size_t)y * FERRARI_WIDTH + (size_t)rect.x) *
                (size_t)destination_bpp;
            const size_t source_offset =
                ((size_t)y * (size_t)source_stride + (size_t)rect.x) *
                (size_t)source_bpp;
            if (source_format == HAL_PIXEL_FORMAT_RGB_565 &&
                destination_format == RM_FRAME_PIXEL_FORMAT_RGB565) {
                memcpy(destination + destination_offset, source + source_offset,
                       (size_t)rect.width * 2U);
                continue;
            }
            if (source_format == HAL_PIXEL_FORMAT_BGRA_8888 &&
                destination_format == RM_FRAME_PIXEL_FORMAT_XRGB8888) {
                memcpy(destination + destination_offset, source + source_offset,
                       (size_t)rect.width * 4U);
                continue;
            }
            for (int32_t x = 0; x < rect.width; ++x) {
                const uint8_t* source_pixel = source + source_offset +
                    (size_t)x * (size_t)source_bpp;
                uint8_t red;
                uint8_t green;
                uint8_t blue;
                if (source_format == HAL_PIXEL_FORMAT_RGB_565) {
                    uint16_t packed;
                    memcpy(&packed, source_pixel, sizeof(packed));
                    {
                        const uint8_t r5 = (uint8_t)((packed >> 11U) & 0x1fU);
                        const uint8_t g6 = (uint8_t)((packed >> 5U) & 0x3fU);
                        const uint8_t b5 = (uint8_t)(packed & 0x1fU);
                        red = (uint8_t)((r5 << 3U) | (r5 >> 2U));
                        green = (uint8_t)((g6 << 2U) | (g6 >> 4U));
                        blue = (uint8_t)((b5 << 3U) | (b5 >> 2U));
                    }
                } else if (source_format == HAL_PIXEL_FORMAT_RGBA_8888) {
                    red = source_pixel[0];
                    green = source_pixel[1];
                    blue = source_pixel[2];
                } else {
                    blue = source_pixel[0];
                    green = source_pixel[1];
                    red = source_pixel[2];
                }
                if (destination_format == RM_FRAME_PIXEL_FORMAT_RGB565) {
                    const uint16_t packed = pack_rgb565(red, green, blue);
                    memcpy(destination + destination_offset + (size_t)x * 2U,
                           &packed, sizeof(packed));
                } else {
                    uint8_t* destination_pixel = destination + destination_offset +
                        (size_t)x * 4U;
                    destination_pixel[0] = blue;
                    destination_pixel[1] = green;
                    destination_pixel[2] = red;
                    destination_pixel[3] = 0xffU;
                }
            }
        }
    }
}

/* DMA-BUF exporters are allowed to report st_size == 0. The DMA-BUF ABI
 * provides SEEK_END specifically so userspace can discover the allocation
 * size; regular memfds take the cheaper fstat path. Never send a descriptor
 * to the host unless one of those mechanisms proves that a complete native
 * frame is addressable. */
static int descriptor_contains_bytes(int fd, size_t required_bytes) {
    struct stat status;
    off_t end;
    if (fd < 0 || fstat(fd, &status) != 0) return 0;
    if (status.st_size >= 0 && (uint64_t)status.st_size >= (uint64_t)required_bytes)
        return 1;
    end = lseek(fd, 0, SEEK_END);
    if (end >= 0) (void)lseek(fd, 0, SEEK_SET);
    return end >= 0 && (uint64_t)end >= (uint64_t)required_bytes;
}

static int query_redroid_buffer(struct ferrari_hwc_context* context,
                                buffer_handle_t handle,
                                struct redroid_buffer_info* info) {
    int result;
    int bytes_per_pixel = 0;
    size_t required_bytes = 0;
    uint32_t reasons = 0;
    if (info == NULL) return 0;
    memset(info, 0, sizeof(*info));
    info->fd = -1;
    if (handle == NULL) return 0;
    if (context->gralloc->perform == NULL) {
        reasons |= FERRARI_PROBE_NO_PERFORM;
        result = -ENOSYS;
    } else {
        result = context->gralloc->perform(context->gralloc,
                                           REDROID_GRALLOC_PERFORM_GET_BUFFER_INFO,
                                           handle, info);
        if (result != 0) reasons |= FERRARI_PROBE_PERFORM_FAILED;
    }
    if (result == 0) {
        bytes_per_pixel = ferrari_format_bytes_per_pixel(info->format);
        if (!info->linear) reasons |= FERRARI_PROBE_NOT_LINEAR;
        if (info->fd < 0) reasons |= FERRARI_PROBE_BAD_FD;
        if (info->offset != 0) reasons |= FERRARI_PROBE_BAD_OFFSET;
        if (info->width != FERRARI_WIDTH || info->height != FERRARI_HEIGHT)
            reasons |= FERRARI_PROBE_BAD_GEOMETRY;
        if (bytes_per_pixel == 0) reasons |= FERRARI_PROBE_BAD_FORMAT;
        if (info->stride < FERRARI_WIDTH || bytes_per_pixel == 0 ||
            (uint64_t)info->stride * (uint32_t)bytes_per_pixel >
                FERRARI_MAX_STRIDE_BYTES) {
            reasons |= FERRARI_PROBE_BAD_STRIDE;
        } else {
            required_bytes = (size_t)info->stride * (size_t)bytes_per_pixel *
                             FERRARI_HEIGHT;
        }
        if (required_bytes == 0 || info->size < 0 ||
            (size_t)info->size < required_bytes)
            reasons |= FERRARI_PROBE_BAD_SIZE;
        if (info->format != HAL_PIXEL_FORMAT_BGRA_8888 &&
            info->format != HAL_PIXEL_FORMAT_RGBA_8888 &&
            info->format != HAL_PIXEL_FORMAT_RGB_565)
            reasons |= FERRARI_PROBE_BAD_FORMAT;
        if (info->fd >= 0 && required_bytes != 0 &&
            !descriptor_contains_bytes(info->fd, required_bytes))
            reasons |= FERRARI_PROBE_BAD_FSTAT;
    }
    context->direct_probe_result = result;
    context->direct_probe_reasons = reasons;
    context->direct_probe_data_owner = 0;
    context->direct_probe_info = *info;
    return reasons == 0 && result == 0;
}

static int query_gbm_buffer(struct ferrari_hwc_context* context,
                            buffer_handle_t handle,
                            struct redroid_buffer_info* info) {
    const native_handle_t* native = handle;
    const struct gralloc_handle_t* gbm;
    int stride_bytes;
    int bytes_per_pixel;
    size_t required_bytes = 0;
    uint32_t reasons = 0;
    if (handle == NULL || info == NULL ||
        native->numFds != GRALLOC_HANDLE_NUM_FDS ||
        native->numInts != GRALLOC_HANDLE_NUM_INTS)
        return 0;
    gbm = gralloc_handle(handle);
    if (gbm->magic != GRALLOC_HANDLE_MAGIC || gbm->version != GRALLOC_HANDLE_VERSION)
        return 0;
    stride_bytes = (int)gbm->stride;
    memset(info, 0, sizeof(*info));
    info->fd = -1;
    info->width = (int)gbm->width;
    info->height = (int)gbm->height;
    info->format = (int)gbm->format;
    info->usage = (int)gbm->usage;
    info->offset = 0;
    if (gbm->width != FERRARI_WIDTH || gbm->height != FERRARI_HEIGHT)
        reasons |= FERRARI_PROBE_BAD_GEOMETRY;
    bytes_per_pixel = ferrari_format_bytes_per_pixel((int)gbm->format);
    if (bytes_per_pixel == 0)
        reasons |= FERRARI_PROBE_BAD_FORMAT;
    if (bytes_per_pixel == 0 ||
        stride_bytes < FERRARI_WIDTH * bytes_per_pixel ||
        stride_bytes % bytes_per_pixel != 0) {
        reasons |= FERRARI_PROBE_BAD_STRIDE;
    } else {
        info->stride = stride_bytes / bytes_per_pixel;
        if ((uint32_t)stride_bytes > FERRARI_MAX_STRIDE_BYTES) {
            reasons |= FERRARI_PROBE_BAD_STRIDE;
        } else {
            required_bytes = (size_t)stride_bytes * FERRARI_HEIGHT;
        }
    }
    if (gbm->modifier != DRM_FORMAT_MOD_LINEAR) reasons |= FERRARI_PROBE_NOT_LINEAR;
    if (gbm->prime_fd < 0) reasons |= FERRARI_PROBE_BAD_FD;
    if (gbm->prime_fd >= 0 && required_bytes != 0 &&
        !descriptor_contains_bytes(gbm->prime_fd, required_bytes))
        reasons |= FERRARI_PROBE_BAD_FSTAT;

    /* Geometry/format/stride metadata remains useful to the gralloc lock
     * staging path. Linear buffers may carry GPU row padding: protocol v3
     * forwards that stride to displayd. Tiled buffers still need gralloc. */
    if (gbm->width != FERRARI_WIDTH || gbm->height != FERRARI_HEIGHT ||
        (gbm->format != HAL_PIXEL_FORMAT_BGRA_8888 &&
         gbm->format != HAL_PIXEL_FORMAT_RGBA_8888 &&
         gbm->format != HAL_PIXEL_FORMAT_RGB_565) ||
        bytes_per_pixel == 0 ||
        stride_bytes < FERRARI_WIDTH * bytes_per_pixel ||
        stride_bytes % bytes_per_pixel != 0 ||
        (uint32_t)stride_bytes > FERRARI_MAX_STRIDE_BYTES) {
        context->direct_probe_result = 0;
        context->direct_probe_reasons = reasons;
        context->direct_probe_data_owner = gbm->data_owner;
        context->direct_probe_info = *info;
        return 0;
    }
    if (reasons == 0) {
        info->fd = gbm->prime_fd;
        info->size = (int)required_bytes;
        info->linear = 1;
    }

    context->direct_probe_result = 0;
    context->direct_probe_reasons = reasons;
    context->direct_probe_data_owner = gbm->data_owner;
    context->direct_probe_info = *info;
    return 1;
}

/* The stock redroid gralloc handle: one fd, then magic/flags/size/offset as
 * the first ints (vendor/redroid gralloc_priv.h at the pinned tag). It
 * carries no geometry, but the only buffer this probe is used for is the
 * framebuffer target, whose geometry is fixed by the display config. Its
 * otherwise-unrecorded format is the boot-pinned SurfaceFlinger client-target
 * property. Parsing the
 * handle directly restores the direct-FD path without shipping a replacement
 * gralloc module, whose replacement is not reliable at boot. */
#define REDROID_CLASSIC_HANDLE_MAGIC 0x3141592
#define REDROID_CLASSIC_HANDLE_INTS 8
#define REDROID_CLASSIC_FLAG_FRAMEBUFFER 1

static int query_classic_redroid_buffer(struct ferrari_hwc_context* context,
                                        buffer_handle_t handle,
                                        struct redroid_buffer_info* info) {
    const native_handle_t* native = handle;
    uint32_t reasons = 0;
    int bytes_per_pixel;
    size_t required_bytes;
    if (handle == NULL || info == NULL) return 0;
    memset(info, 0, sizeof(*info));
    info->fd = -1;
    if (native->numFds != 1 || native->numInts != REDROID_CLASSIC_HANDLE_INTS ||
        native->data[1] != REDROID_CLASSIC_HANDLE_MAGIC)
        return 0; /* not a stock redroid handle; not even worth reporting */
    info->fd = native->data[0];
    info->width = FERRARI_WIDTH;
    info->height = FERRARI_HEIGHT;
    info->stride = FERRARI_WIDTH;
    info->format = context->client_target_565
        ? HAL_PIXEL_FORMAT_RGB_565 : HAL_PIXEL_FORMAT_RGBA_8888;
    bytes_per_pixel = ferrari_format_bytes_per_pixel(info->format);
    required_bytes = FERRARI_FRAME_PIXELS * (size_t)bytes_per_pixel;
    info->offset = native->data[4];
    info->size = native->data[3];
    info->linear = (native->data[2] & REDROID_CLASSIC_FLAG_FRAMEBUFFER) == 0;
    if (!info->linear) reasons |= FERRARI_PROBE_NOT_LINEAR;
    if (info->fd < 0) reasons |= FERRARI_PROBE_BAD_FD;
    if (info->offset != 0) reasons |= FERRARI_PROBE_BAD_OFFSET;
    if (info->size < 0 || (size_t)info->size < required_bytes)
        reasons |= FERRARI_PROBE_BAD_SIZE;
    if (info->fd >= 0 && !descriptor_contains_bytes(info->fd, required_bytes))
        reasons |= FERRARI_PROBE_BAD_FSTAT;
    context->direct_probe_result = 0;
    context->direct_probe_reasons = reasons;
    context->direct_probe_data_owner = 0;
    context->direct_probe_info = *info;
    if (reasons != 0) {
        info->fd = -1;
        return 0;
    }
    return 1;
}

static int query_source_buffer(struct ferrari_hwc_context* context,
                               buffer_handle_t handle,
                               struct redroid_buffer_info* info,
                               int allow_classic_client_target) {
    if (query_redroid_buffer(context, handle, info)) return 1;
    if (allow_classic_client_target &&
        query_classic_redroid_buffer(context, handle, info)) return 1;
    return query_gbm_buffer(context, handle, info);
}

/* Per-layer import deliberately excludes the stock classic reDroid handle: it
 * contains no width, height, stride, or format, so treating a status bar as a
 * full display allocation would recreate the same out-of-bounds ambiguity the
 * wire descriptors are designed to remove. perform() and Mesa GBM handles both
 * carry complete geometry and are safe to validate here. */
static int layer_is_direct_candidate(struct ferrari_hwc_context* context,
                                     const hwc_layer_1_t* layer,
                                     struct redroid_buffer_info* info) {
    if (layer == NULL || layer->handle == NULL ||
        (layer->flags & HWC_SKIP_LAYER) != 0 || layer->transform != 0 ||
        layer->blending != HWC_BLENDING_NONE || layer->planeAlpha != 255 ||
        layer->displayFrame.left != 0 || layer->displayFrame.top != 0 ||
        layer->displayFrame.right != FERRARI_WIDTH ||
        layer->displayFrame.bottom != FERRARI_HEIGHT)
        return 0;
    if (!query_source_buffer(context, layer->handle, info, 0) || info->fd < 0 ||
        !info->linear || info->stride < FERRARI_WIDTH)
        return 0;
    return layer->sourceCropf.left == 0.0f && layer->sourceCropf.top == 0.0f &&
           layer->sourceCropf.right == (float)info->width &&
           layer->sourceCropf.bottom == (float)info->height;
}

/* Kill switch, re-read per prepare like the direct-FD switch above. A property
 * read at 15 Hz costs nothing and makes the experiment reversible on a running
 * device: no redeploy, no container restart, no second binary. */
static int retained_bars_property_enabled(void) {
    char value[PROP_VALUE_MAX] = {0};
    const int length = __system_property_get(FERRARI_RETAINED_BARS_PROPERTY, value);
    if (length <= 0) return 1;
    return strcmp(value, "0") != 0 && strcasecmp(value, "false") != 0 &&
           strcasecmp(value, "off") != 0 && strcasecmp(value, "no") != 0;
}

static void note_retain_rejection(struct ferrari_hwc_context* context,
                                  enum ferrari_retain_reject reason) {
    if ((unsigned)reason < FERRARI_RETAIN_REJECT_COUNT)
        ++context->retain_rejections[reason];
}

/* Bridges one composer layer into the plain values the shared eligibility
 * rules are written over, so those rules can be tested without a composer. */
static struct rm_layer_facts layer_facts(const hwc_layer_1_t* layer) {
    struct rm_layer_facts facts;
    memset(&facts, 0, sizeof(facts));
    facts.left = layer->displayFrame.left;
    facts.top = layer->displayFrame.top;
    facts.right = layer->displayFrame.right;
    facts.bottom = layer->displayFrame.bottom;
    facts.transform = layer->transform;
    facts.blending = (int32_t)layer->blending;
    facts.plane_alpha = layer->planeAlpha;
    facts.skip = (layer->flags & HWC_SKIP_LAYER) != 0;
    facts.has_handle = layer->handle != NULL;
    facts.damage_rect_count = layer->surfaceDamage.numRects;
    facts.buffer_requeued = layer->acquireFenceFd >= 0;
    facts.handle = (const void*)layer->handle;
    return facts;
}

static int layer_is_system_strip(const hwc_layer_1_t* layer,
                                 enum ferrari_retain_reject* reason) {
    const struct rm_layer_facts facts = layer_facts(layer);
    enum rm_retain_reject shared = RM_RETAIN_REJECT_NONE;
    const int result = rm_layer_is_system_strip(&facts, FERRARI_WIDTH,
                                                FERRARI_HEIGHT, &shared);
    *reason = (enum ferrari_retain_reject)shared;
    return result;
}

static enum rm_strip_change strip_change_reason(const struct ferrari_strip* previous,
                                                const hwc_layer_1_t* layer) {
    const struct rm_layer_facts facts = layer_facts(layer);
    struct rm_retained_strip retained;
    retained.present = previous->present;
    retained.top = previous->top;
    retained.bottom = previous->bottom;
    retained.handle = (const void*)previous->handle;
    return rm_strip_change_reason(&retained, &facts);
}

static void remember_strip(struct ferrari_strip* strip, const hwc_layer_1_t* layer) {
    strip->present = 1;
    strip->top = layer->displayFrame.top;
    strip->bottom = layer->displayFrame.bottom;
    strip->handle = layer->handle;
}

/* Caller holds present_mutex. Any change to the strips invalidates a baseline
 * captured for the previous arrangement. */
static void invalidate_retained_baseline_locked(struct ferrari_hwc_context* context) {
    ++context->strip_generation;
    context->baseline_valid = 0;
}

/* Removes the retained strip bands from the application layer's damage so app
 * pixels behind the bars can never overwrite the retained bar image. */
static void clip_damage_to_retained_area(struct ferrari_damage_set* set,
                                         int32_t top_height, int32_t bottom_top) {
    uint32_t index = 0;
    uint32_t kept = 0;
    for (index = 0; index < set->count; ++index) {
        rm_frame_rect rect = set->rects[index];
        int32_t rect_top = rect.y;
        int32_t rect_bottom = rect.y + rect.height;
        if (rect_top < top_height) rect_top = top_height;
        if (bottom_top > 0 && rect_bottom > bottom_top) rect_bottom = bottom_top;
        if (rect_bottom <= rect_top) continue;
        rect.y = rect_top;
        rect.height = rect_bottom - rect_top;
        set->rects[kept++] = rect;
    }
    set->count = kept;
}

static void* vsync_main(void* opaque) {
    struct ferrari_hwc_context* context = opaque;
    uint64_t next_vsync_ns = 0;
    pthread_mutex_lock(&context->state_mutex);
    while (!context->stopping) {
        while (!context->stopping && !context->vsync_enabled) {
            next_vsync_ns = 0;
            pthread_cond_wait(&context->condition, &context->state_mutex);
        }
        if (context->stopping) break;
        const uint64_t period_ns = context->vsync_period_ns;
        if (next_vsync_ns == 0) next_vsync_ns = monotonic_ns() + period_ns;
        const struct timespec deadline = timespec_from_ns(next_vsync_ns);
        const int result = pthread_cond_timedwait(&context->condition,
                                                  &context->state_mutex, &deadline);
        if (context->stopping || !context->vsync_enabled) continue;
        if (result != ETIMEDOUT) {
            /* setActiveConfig wakes this wait. Anchor the new cadence at now;
             * carrying an old 15 Hz deadline into 30 Hz (or vice versa) makes
             * the first callback late and defeats the touch-latency win. */
            next_vsync_ns = 0;
            continue;
        }
        const uint64_t actual_ns = monotonic_ns();
        const uint64_t late_ns = actual_ns > next_vsync_ns ? actual_ns - next_vsync_ns : 0;
        uint64_t missed = 0;
        next_vsync_ns += period_ns;
        while (next_vsync_ns <= actual_ns) {
            next_vsync_ns += period_ns;
            ++missed;
        }
        ++context->vsync_callbacks;
        context->vsync_missed += missed;
        if (late_ns > context->vsync_late_max_ns) context->vsync_late_max_ns = late_ns;
        const hwc_procs_t* procs = context->procs;
        pthread_mutex_unlock(&context->state_mutex);
        if (procs != NULL && procs->vsync != NULL)
            procs->vsync(procs, HWC_DISPLAY_PRIMARY, (int64_t)actual_ns);
        pthread_mutex_lock(&context->state_mutex);
    }
    pthread_mutex_unlock(&context->state_mutex);
    return NULL;
}

static int ferrari_prepare(hwc_composer_device_1_t* device, size_t num_displays,
                           hwc_display_contents_1_t** displays) {
    struct ferrari_hwc_context* context = to_context(device);
    size_t display_index;
    if (displays == NULL) return -EINVAL;
    for (display_index = 0; display_index < num_displays; ++display_index) {
        hwc_display_contents_1_t* contents = displays[display_index];
        size_t layer_index;
        int direct_available = 0;
        int gpu_full = 0;
        struct ferrari_display_profile display_profile;
        enum ferrari_layer_render_path requested_layer_render =
            FERRARI_LAYER_RENDER_ESTABLISHED;
        hwc_layer_1_t* direct_layer = NULL;
        struct redroid_buffer_info direct_info;
        memset(&display_profile, 0, sizeof(display_profile));
        display_profile.render_path = FERRARI_LAYER_RENDER_ESTABLISHED;
        if (contents == NULL) continue;
        if (display_index == HWC_DISPLAY_PRIMARY) {
            display_profile = selected_display_profile();
            requested_layer_render = display_profile.render_path;
            pthread_mutex_lock(&context->present_mutex);
            direct_available = direct_fd_enabled() && context->broker_connected &&
                context->client_supports_direct;
            ++context->layer_count_histogram[
                contents->numHwLayers < 8U ? contents->numHwLayers : 7U];
            context->retain_bars_this_frame = 0;
            context->layer_render_this_frame = FERRARI_LAYER_RENDER_ESTABLISHED;
            if (gpu_full_transition_requires_exact(
                    context->requested_layer_render_path,
                    requested_layer_render)) {
                if (!context->needs_full_refresh) context->needs_exact_repair = 1;
                context->baseline_valid = 0;
                context->baseline_request_pending = 1;
                ++context->gpu_full_switches;
            }
            context->requested_layer_render_path = requested_layer_render;
            if (requested_layer_render == FERRARI_LAYER_RENDER_GPU_FULL) {
                context->layer_render_this_frame = FERRARI_LAYER_RENDER_GPU_FULL;
                ++context->gpu_full_candidates;
                gpu_full = 1;
            }
            pthread_mutex_unlock(&context->present_mutex);
        }
        if (!gpu_full && direct_available &&
            contents->numHwLayers == 2U) {
            for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index) {
                hwc_layer_1_t* candidate = &contents->hwLayers[layer_index];
                if (candidate->compositionType != HWC_FRAMEBUFFER_TARGET) {
                    if (layer_is_direct_candidate(context, candidate, &direct_info))
                        direct_layer = candidate;
                    break;
                }
            }
        } else if (!gpu_full &&
                   display_index == HWC_DISPLAY_PRIMARY &&
                   contents->numHwLayers > 2U) {
            /* Retained system bars. An ordinary application with a status and
             * navigation bar has three content layers, which forces
             * SurfaceFlinger to composite the whole panel on the GPU for every
             * frame. When the bars are provably unchanged, the panel already
             * holds them: send only the application layer and leave those
             * bands alone. */
            hwc_layer_1_t* app_layer = NULL;
            hwc_layer_1_t* top_strip = NULL;
            hwc_layer_1_t* bottom_strip = NULL;
            enum ferrari_retain_reject reason = FERRARI_RETAIN_REJECT_COUNT;
            int eligible = 1;
            int retained_bars_enabled;
            int repair_pending;
            int baseline_valid;
            uint64_t strip_generation;
            pthread_mutex_lock(&context->present_mutex);
            retained_bars_enabled = context->retained_bars_enabled &&
                                    retained_bars_property_enabled();
            repair_pending = context->needs_full_refresh || context->needs_exact_repair;
            baseline_valid = context->baseline_valid &&
                context->baseline_generation == context->strip_generation;
            strip_generation = context->strip_generation;
            pthread_mutex_unlock(&context->present_mutex);
            (void)strip_generation;
            if (!retained_bars_enabled) {
                eligible = 0;
                reason = FERRARI_RETAIN_REJECT_DISABLED;
            } else if (!direct_available) {
                eligible = 0;
                reason = FERRARI_RETAIN_REJECT_NO_DIRECT;
            } else if (contents->numHwLayers > 4U) {
                /* One application layer, two bars and the target. Anything
                 * further - a dialog, the shade, an IME - is not this. */
                eligible = 0;
                reason = FERRARI_RETAIN_REJECT_LAYER_COUNT;
            }
            for (layer_index = 0; eligible && layer_index < contents->numHwLayers;
                 ++layer_index) {
                hwc_layer_1_t* layer = &contents->hwLayers[layer_index];
                enum ferrari_retain_reject strip_reason = FERRARI_RETAIN_REJECT_GEOMETRY;
                if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) continue;
                if (layer_is_direct_candidate(context, layer, &direct_info)) {
                    if (app_layer != NULL) {
                        eligible = 0;
                        reason = FERRARI_RETAIN_REJECT_EXTRA_LAYER;
                        break;
                    }
                    app_layer = layer;
                    continue;
                }
                if (!layer_is_system_strip(layer, &strip_reason)) {
                    eligible = 0;
                    reason = strip_reason;
                    break;
                }
                if (layer->displayFrame.top == 0) {
                    if (top_strip != NULL) {
                        eligible = 0;
                        reason = FERRARI_RETAIN_REJECT_EXTRA_LAYER;
                        break;
                    }
                    top_strip = layer;
                } else {
                    if (bottom_strip != NULL) {
                        eligible = 0;
                        reason = FERRARI_RETAIN_REJECT_EXTRA_LAYER;
                        break;
                    }
                    bottom_strip = layer;
                }
            }
            if (eligible && app_layer == NULL) {
                eligible = 0;
                reason = FERRARI_RETAIN_REJECT_NO_APP_LAYER;
            }
            if (eligible) {
                pthread_mutex_lock(&context->present_mutex);
                /* Any change to a bar - new handle, new geometry, or a newly
                 * queued buffer in a reused slot - must be composed normally
                 * and re-baselined. surfaceDamage alone is sticky in HWC1;
                 * the fresh acquire fence is what distinguishes a real queue
                 * from an idle layer repeating its old declaration. */
                const enum rm_strip_change top_change = top_strip != NULL
                    ? strip_change_reason(&context->retain_top, top_strip)
                    : RM_STRIP_UNCHANGED;
                const enum rm_strip_change bottom_change = bottom_strip != NULL
                    ? strip_change_reason(&context->retain_bottom, bottom_strip)
                    : RM_STRIP_UNCHANGED;
                if ((top_strip != NULL && top_strip->surfaceDamage.numRects != 0 &&
                     top_change == RM_STRIP_UNCHANGED) ||
                    (bottom_strip != NULL && bottom_strip->surfaceDamage.numRects != 0 &&
                     bottom_change == RM_STRIP_UNCHANGED))
                    ++context->strip_stale_damage;
                if (top_change != RM_STRIP_UNCHANGED ||
                    bottom_change != RM_STRIP_UNCHANGED ||
                    (top_strip == NULL) != (!context->retain_top.present) ||
                    (bottom_strip == NULL) != (!context->retain_bottom.present)) {
                    /* A presence mismatch with both strips otherwise unchanged
                     * is an appearance or disappearance, which is what ABSENT
                     * describes. */
                    ++context->strip_changes[
                        top_change != RM_STRIP_UNCHANGED ? top_change
                        : bottom_change != RM_STRIP_UNCHANGED ? bottom_change
                        : RM_STRIP_CHANGE_ABSENT];
                    if (top_strip != NULL) remember_strip(&context->retain_top, top_strip);
                    else context->retain_top.present = 0;
                    if (bottom_strip != NULL)
                        remember_strip(&context->retain_bottom, bottom_strip);
                    else context->retain_bottom.present = 0;
                    invalidate_retained_baseline_locked(context);
                    eligible = 0;
                    reason = FERRARI_RETAIN_REJECT_CHANGED_STRIP;
                } else if (repair_pending) {
                    /* An exact repair scans the whole source buffer. Composing
                     * normally for this frame is what keeps that scan from
                     * reading application pixels behind the bars. */
                    eligible = 0;
                    reason = FERRARI_RETAIN_REJECT_REPAIR_REQUEST;
                } else if (!baseline_valid) {
                    context->baseline_request_pending = 1;
                    eligible = 0;
                    reason = FERRARI_RETAIN_REJECT_NO_BASELINE;
                } else {
                    context->retain_bars_this_frame = 1;
                    context->retain_top.present = top_strip != NULL;
                    context->retain_bottom.present = bottom_strip != NULL;
                }
                pthread_mutex_unlock(&context->present_mutex);
            }
            if (eligible) {
                direct_layer = app_layer;
            } else {
                pthread_mutex_lock(&context->present_mutex);
                note_retain_rejection(context, reason);
                pthread_mutex_unlock(&context->present_mutex);
            }
        }
        {
            /* While bars are retained every content layer is ours: the
             * application because we send its buffer, the bars because the
             * panel already holds them. Marking them all handled is what stops
             * SurfaceFlinger composing the whole panel on the GPU. */
            int retained = 0;
            if (display_index == HWC_DISPLAY_PRIMARY) {
                pthread_mutex_lock(&context->present_mutex);
                retained = context->retain_bars_this_frame;
                gpu_full = context->layer_render_this_frame ==
                           FERRARI_LAYER_RENDER_GPU_FULL;
                pthread_mutex_unlock(&context->present_mutex);
            }
            for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index) {
                hwc_layer_1_t* layer = &contents->hwLayers[layer_index];
                if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) continue;
                layer->compositionType = gpu_full
                    ? HWC_FRAMEBUFFER
                    : (layer == direct_layer || retained)
                        ? HWC_OVERLAY : HWC_FRAMEBUFFER;
                layer->hints = 0;
            }
        }
        if (direct_layer != NULL) {
            pthread_mutex_lock(&context->present_mutex);
            ++context->direct_layer_candidates;
            pthread_mutex_unlock(&context->present_mutex);
        }
    }
    return 0;
}

/* Runs one direct present at a time while set() remains nonblocking. The real
 * completion fence returned to SurfaceFlinger is signalled only after the host
 * ACK proves displayd has ended CPU access to the DMA-BUF. */
static void* present_worker_main(void* opaque) {
    struct ferrari_hwc_context* context = opaque;
    for (;;) {
        struct ferrari_present_job job;
        uint64_t acquire_begin_ns;
        uint64_t acquire_wait_ns = 0;
        uint64_t now;
        uint64_t ipc_begin_ns;
        uint64_t ipc_ns = 0;
        int result;
        int broker_failure = 0;
        int blanked;
        char error[160] = {0};

        memset(&job, 0, sizeof(job));
        job.frame_fd = -1;
        job.acquire_fence_fd = -1;
        pthread_mutex_lock(&context->present_mutex);
        while (!context->present_worker_stop && !context->pending_direct.valid)
            pthread_cond_wait(&context->present_available, &context->present_mutex);
        if (context->present_worker_stop) {
            if (context->pending_direct.valid) {
                signal_completion_locked(context,
                                         &context->pending_direct.completion_handle,
                                         -ECANCELED);
                close_present_job(&context->pending_direct);
            }
            pthread_mutex_unlock(&context->present_mutex);
            break;
        }
        job = context->pending_direct;
        context->pending_direct.valid = 0;
        context->pending_direct.frame_fd = -1;
        context->pending_direct.acquire_fence_fd = -1;
        context->pending_direct.completion_handle = 0;
        context->present_in_flight = 1;
        context->in_flight_completion_handle = job.completion_handle;
        now = monotonic_ns();
        if (now >= job.timestamp_ns)
            accumulate_timing(&context->queue_wait_ns,
                              &context->queue_wait_max_ns,
                              now - job.timestamp_ns);
        pthread_mutex_unlock(&context->present_mutex);

        acquire_begin_ns = monotonic_ns();
        result = wait_and_close_fence(&job.acquire_fence_fd);
        acquire_wait_ns = monotonic_ns() - acquire_begin_ns;
        if (result == 0) {
            /* The idle broker watchdog can discover a dead peer while this
             * job is still waiting for its producer. In that case it has
             * already failed every host-completion fence open. Do not
             * reconnect and present this now-cancelled stale allocation. */
            pthread_mutex_lock(&context->present_mutex);
            if (context->in_flight_completion_handle != job.completion_handle)
                result = -ECANCELED;
            pthread_mutex_unlock(&context->present_mutex);
        }
        if (result == 0) {
            pthread_mutex_lock(&context->state_mutex);
            blanked = context->blanked || context->stopping;
            pthread_mutex_unlock(&context->state_mutex);
            if (blanked) result = -ECANCELED;
        }
        if (result == 0) {
            pthread_mutex_lock(&context->client_mutex);
            now = monotonic_ns();
            if (ensure_frame_client(context, now) == 0) {
                uint64_t sequence;
                pthread_mutex_lock(&context->present_mutex);
                sequence = ++context->sequence;
                pthread_mutex_unlock(&context->present_mutex);
                ipc_begin_ns = monotonic_ns();
                result = rm_frame_client_present_direct_format(
                    context->frame_client, sequence, job.timestamp_ns,
                    job.frame_fd, job.row_stride_bytes, job.pixel_format,
                    job.hints, job.damage.rects, job.damage.count,
                    acquire_wait_ns, error, sizeof(error));
                ipc_ns = monotonic_ns() - ipc_begin_ns;
                if (result < 0) {
                    broker_failure = 1;
                    disconnect_frame_client(context, now);
                }
            } else {
                result = -ENOTCONN;
                broker_failure = 1;
            }
            pthread_mutex_unlock(&context->client_mutex);
        }
        close_present_job(&job);

        pthread_mutex_lock(&context->present_mutex);
        if (broker_failure && context->in_flight_completion_handle != 0)
            fail_all_completions_locked(context, result < 0 ? result : -EIO);
        signal_completion_locked(context, &job.completion_handle,
                                 result < 0 ? result : 0);
        context->in_flight_completion_handle = 0;
        context->present_in_flight = 0;
        accumulate_timing(&context->acquire_wait_ns, &context->acquire_wait_max_ns,
                          acquire_wait_ns);
        /* Split so the cost of a client composition can be compared against an
         * application layer sent straight through. */
        if (job.establishes_baseline_generation != 0 || !job.retained_bars)
            context->acquire_wait_target_ns += acquire_wait_ns;
        else
            context->acquire_wait_layer_ns += acquire_wait_ns;
        if (job.retained_bars) {
            ++context->retained_frames;
            ++context->direct_layer_frames;
        }
        if (result >= 0)
            note_gpu_render_success_locked(context, job.layer_render_path);
        accumulate_timing(&context->ipc_ns, &context->ipc_max_ns, ipc_ns);
        now = monotonic_ns();
        if (now >= job.timestamp_ns)
            accumulate_timing(&context->present_age_ns,
                              &context->present_age_max_ns,
                              now - job.timestamp_ns);
        if (result >= 0) {
            ++context->presented_frames;
            ++context->direct_frames;
            context->last_present_ns = job.timestamp_ns;
            /* The host has this composition. Only now may later frames rely on
             * the bars already being on the panel, and only if the arrangement
             * has not changed since the frame was queued. */
            if (job.establishes_baseline_generation != 0 &&
                job.establishes_baseline_generation == context->strip_generation) {
                context->baseline_generation = job.establishes_baseline_generation;
                context->baseline_valid = 1;
            }
            if (result == RM_FRAME_PRESENT_REPAINT_REQUESTED)
                arm_host_repaint(context, monotonic_ns());
            /* A host push may have arrived while this present was in flight. */
            if (rm_frame_client_take_exact_repaint(context->frame_client))
                service_host_push(context, monotonic_ns());
        } else {
            ++context->dropped_frames;
            note_gpu_render_failure_locked(context, job.layer_render_path);
            context->needs_full_refresh = 1;
            context->needs_exact_repair = 0;
            if (result != -ENOTCONN)
                log_frame_error(context, monotonic_ns(), "frame presentation", error);
        }
        pthread_cond_broadcast(&context->present_available);
        pthread_mutex_unlock(&context->present_mutex);
    }
    return NULL;
}

/* Request a SurfaceFlinger composition when the broker needs a reconnect or
 * displayd asks for the exact terminal frame of a motion stream. The
 * invalidate callback must not run under any of our locks. */
static void* nudge_main(void* opaque) {
    struct ferrari_hwc_context* context = opaque;
    int announced = 0;
    pthread_mutex_lock(&context->present_mutex);
    while (!context->nudge_stop) {
        const uint64_t now = monotonic_ns();
        const uint64_t repaint_due = context->host_repaint_due_ns;
        const uint64_t earliest_due = repaint_due;
        {
            /* Even an idle SurfaceFlinger must notice displayd disappearing.
             * There is no unsolicited protocol traffic, so a non-consuming
             * socket probe once per second is sufficient and costs no panel
             * work. Without it broker_connected could remain true forever and
             * no invalidate would ever be scheduled. */
            uint64_t deadline_ns = context->broker_connected && earliest_due != 0
                ? earliest_due : now + FERRARI_NUDGE_INTERVAL_NS;
            const uint64_t health_due = now + FERRARI_NUDGE_INTERVAL_NS;
            if (context->broker_connected && health_due < deadline_ns)
                deadline_ns = health_due;
            if (!context->broker_connected && earliest_due != 0 &&
                earliest_due < deadline_ns)
                deadline_ns = earliest_due;
            const struct timespec deadline = timespec_from_ns(deadline_ns);
            const int result = pthread_cond_timedwait(&context->nudge_condition,
                                                      &context->present_mutex, &deadline);
            if (context->nudge_stop || result != ETIMEDOUT) continue;
        }
        if (context->broker_connected) {
            int disconnected = 0;
            int host_wants_exact = 0;
            pthread_mutex_unlock(&context->present_mutex);
            pthread_mutex_lock(&context->client_mutex);
            /* No present is outstanding here, so any readable packet is an
             * unsolicited host request. This is what lets displayd repair an
             * incomplete canonical image while nothing on screen is moving. */
            host_wants_exact = rm_frame_client_poll_exact_repaint(context->frame_client);
            disconnected = rm_frame_client_is_disconnected(context->frame_client);
            if (disconnected)
                disconnect_frame_client(context, monotonic_ns());
            pthread_mutex_unlock(&context->client_mutex);
            pthread_mutex_lock(&context->present_mutex);
            if (disconnected) continue;
            if (host_wants_exact && !context->needs_full_refresh) {
                context->needs_exact_repair = 1;
                ++context->host_repaint_requests;
                /* Due immediately: the host asked because nothing else is
                 * going to redraw. */
                context->host_repaint_due_ns = monotonic_ns();
            }
            announced = 0;
        }
        const uint64_t expired_at = monotonic_ns();
        const int reconnect = !context->broker_connected;
        const int host_repaint = context->host_repaint_due_ns != 0 &&
            expired_at >= context->host_repaint_due_ns;
        if (host_repaint) {
            context->host_repaint_due_ns = 0;
            if (context->client_supports_exact_repair &&
                !context->needs_full_refresh) {
                context->needs_exact_repair = 1;
            } else {
                /* Mixed-version fallback retains the old conservative full
                 * refresh. A matched pair always takes the exact-repair arm. */
                context->needs_full_refresh = 1;
                context->needs_exact_repair = 0;
            }
            ++context->host_repaint_requests;
        }
        if (!reconnect && !host_repaint) continue;
        pthread_mutex_unlock(&context->present_mutex);
        {
            const hwc_procs_t* procs;
            pthread_mutex_lock(&context->state_mutex);
            procs = context->procs;
            pthread_mutex_unlock(&context->state_mutex);
            if (procs != NULL && procs->invalidate != NULL) {
                if (reconnect && !announced) {
                    announced = 1;
                    ALOGI("frame broker reconnect nudge: repainting until the link returns");
                }
                procs->invalidate(procs);
            }
        }
        pthread_mutex_lock(&context->present_mutex);
    }
    pthread_mutex_unlock(&context->present_mutex);
    return NULL;
}

/* Drop any queued direct frame and wait until the in-flight one (if any) has
 * been acknowledged. Used before blanking and at teardown so no present can
 * land after the panel was told to stop. */
static void drain_direct_presents(struct ferrari_hwc_context* context) {
    pthread_mutex_lock(&context->present_mutex);
    if (context->pending_direct.valid) {
        signal_completion_locked(context,
                                 &context->pending_direct.completion_handle,
                                 -ECANCELED);
        close_present_job(&context->pending_direct);
        pthread_cond_broadcast(&context->present_available);
    }
    while (context->present_in_flight)
        pthread_cond_wait(&context->present_available, &context->present_mutex);
    pthread_mutex_unlock(&context->present_mutex);
}

static int ferrari_present_primary(struct ferrari_hwc_context* context,
                                   hwc_display_contents_1_t* contents) {
    hwc_layer_1_t* target = NULL;
    hwc_layer_1_t* direct_layer = NULL;
    hwc_layer_1_t* source_layer;
    struct redroid_buffer_info source_info;
    struct ferrari_damage_set damage;
    uint64_t now;
    uint64_t acquire_begin_ns;
    uint64_t acquire_wait_ns;
    uint64_t copy_begin_ns;
    uint64_t copy_ns = 0;
    uint64_t ipc_begin_ns;
    uint64_t ipc_ns;
    uint32_t hints;
    size_t layer_index;
    void* source = NULL;
    void* destination = NULL;
    size_t destination_bytes = 0;
    char error[160] = {0};
    int source_stride = FERRARI_WIDTH;
    int source_format = 0;
    int source_bytes_per_pixel = 0;
    uint32_t source_wire_format = 0;
    int use_direct = 0;
    int blanked;
    int result;
    int retain_bars = 0;
    int gpu_full = 0;
    int complete_gpu = 0;
    enum ferrari_layer_render_path render_path =
        FERRARI_LAYER_RENDER_ESTABLISHED;
    int32_t retained_top_height = 0;
    int32_t retained_bottom_top = 0;
    uint64_t baseline_generation = 0;

    contents->retireFenceFd = -1;
    pthread_mutex_lock(&context->present_mutex);
    render_path = context->layer_render_this_frame;
    gpu_full = render_path == FERRARI_LAYER_RENDER_GPU_FULL;
    /* Color #6 is the only complete-target path left; the name is kept for
     * the checks below, which read as "SurfaceFlinger composed everything". */
    complete_gpu = gpu_full;
    retain_bars = context->retain_bars_this_frame;
    retained_top_height = context->retain_top.present ? context->retain_top.bottom : 0;
    retained_bottom_top =
        context->retain_bottom.present ? context->retain_bottom.top : 0;
    pthread_mutex_unlock(&context->present_mutex);
    for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index) {
        hwc_layer_1_t* layer = &contents->hwLayers[layer_index];
        layer->releaseFenceFd = -1;
        if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) {
            target = layer;
        } else if (layer->compositionType == HWC_OVERLAY) {
            /* With retained bars several layers are handled by us; only the
             * full-panel application layer carries the pixels we send. */
            if (direct_layer == NULL ||
                (layer->displayFrame.bottom - layer->displayFrame.top) >
                    (direct_layer->displayFrame.bottom - direct_layer->displayFrame.top))
                direct_layer = layer;
        }
    }
    /* Color #6 always consumes SurfaceFlinger's complete client target. A
     * stray overlay can never replace it with an app-only buffer. */
    if (complete_gpu) direct_layer = NULL;
    source_layer = direct_layer != NULL ? direct_layer : target;
    if (source_layer == NULL || source_layer->handle == NULL) {
        for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index)
            close_fence(&contents->hwLayers[layer_index].acquireFenceFd);
        if (complete_gpu) {
            pthread_mutex_lock(&context->present_mutex);
            if (rm_gpu_full_empty_initial_target(
                    contents->numHwLayers, target != NULL && source_layer == target,
                    source_layer != NULL && source_layer->handle != NULL,
                    context->presented_frames)) {
                ++context->gpu_full_initial_empty_targets;
            } else {
                ++context->gpu_full_missing_targets;
                context->gpu_full_last_missing_layers = contents->numHwLayers;
                ++context->dropped_frames;
                note_gpu_render_failure_locked(context, render_path);
                log_frame_error(context, monotonic_ns(), "client target",
                                "missing buffer for a non-empty or established display");
            }
            context->needs_full_refresh = 1;
            context->needs_exact_repair = 0;
            pthread_mutex_unlock(&context->present_mutex);
        }
        return 0;
    }
    for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index) {
        hwc_layer_1_t* layer = &contents->hwLayers[layer_index];
        if (layer == source_layer) continue;
        if (retain_bars && layer->compositionType == HWC_OVERLAY) {
            /* Nothing read this buffer, so its acquire fence is already its
             * release fence: BufferQueue reuse stays ordered without a wait. */
            layer->releaseFenceFd = layer->acquireFenceFd;
            layer->acquireFenceFd = -1;
            continue;
        }
        close_fence(&layer->acquireFenceFd);
    }
    pthread_mutex_lock(&context->state_mutex);
    blanked = context->blanked;
    pthread_mutex_unlock(&context->state_mutex);
    if (blanked) {
        /* We did not consume the buffer. Passing its acquire fence through as
         * the release/retire fence keeps BufferQueue reuse ordered without
         * waiting in HWC. */
        if (direct_layer != NULL)
            source_layer->releaseFenceFd = source_layer->acquireFenceFd;
        else
            contents->retireFenceFd = source_layer->acquireFenceFd;
        source_layer->acquireFenceFd = -1;
        return 0;
    }

    memset(&source_info, 0, sizeof(source_info));
    source_info.fd = -1;
    if (direct_layer != NULL) {
        if (!layer_is_direct_candidate(context, direct_layer, &source_info)) {
            close_fence(&source_layer->acquireFenceFd);
            pthread_mutex_lock(&context->present_mutex);
            ++context->dropped_frames;
            context->needs_full_refresh = 1;
            context->needs_exact_repair = 0;
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
    } else {
        if (!query_source_buffer(context, source_layer->handle, &source_info, 1)) {
            /* The lock path can still consume an opaque classic handle. The
             * client-target property is the only format metadata it has. */
            source_info.format = context->client_target_565
                ? HAL_PIXEL_FORMAT_RGB_565 : HAL_PIXEL_FORMAT_BGRA_8888;
            source_info.stride = FERRARI_WIDTH;
        }
    }

    now = monotonic_ns();
    source_format = source_info.format;
    source_bytes_per_pixel = ferrari_format_bytes_per_pixel(source_format);
    source_wire_format = ferrari_wire_pixel_format(source_format);
    if (source_info.stride >= FERRARI_WIDTH) source_stride = source_info.stride;

    /* Direct frames never wait or touch the socket from this thread. The
     * output fence is the merge of the producer acquire fence and a genuine
     * host-consumption sync_file; the worker signals the latter after ACK. */
    if (direct_fd_enabled() && source_info.fd >= 0 &&
        source_bytes_per_pixel != 0 && source_wire_format != 0) {
        int dup_fd;
        int completion_fd;
        int output_fence_fd;
        uint64_t completion_handle = 0;
        pthread_mutex_lock(&context->present_mutex);
        if (!context->client_supports_direct) {
            pthread_mutex_unlock(&context->present_mutex);
            goto staging;
        }
        if (source_wire_format == RM_FRAME_PIXEL_FORMAT_RGB565 &&
            !context->client_supports_rgb565) {
            pthread_mutex_unlock(&context->present_mutex);
            goto staging;
        }
        {
            /* A frame that must re-establish the baseline sends the whole
             * panel, so the host's canonical copy holds correct bar pixels
             * before anything is retained against it. */
            const int baseline_frame = !complete_gpu && !retain_bars &&
                                       direct_layer == NULL &&
                                       context->baseline_request_pending;
            collect_damage(contents, source_layer,
                           context->needs_full_refresh || context->needs_exact_repair ||
                               baseline_frame,
                           &damage);
            if (gpu_full) {
                if (rm_gpu_full_should_present(damage.count))
                    set_full_damage(&damage);
                else
                    ++context->gpu_full_unchanged_skips;
            }
            if (retain_bars)
                clip_damage_to_retained_area(&damage, retained_top_height,
                                             retained_bottom_top);
        }
        if (damage.count == 0) {
            if (direct_layer != NULL)
                source_layer->releaseFenceFd = source_layer->acquireFenceFd;
            else
                contents->retireFenceFd = source_layer->acquireFenceFd;
            source_layer->acquireFenceFd = -1;
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
        dup_fd = fcntl(source_info.fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd >= 0) {
            uint32_t index;
            completion_fd = create_completion_fence_locked(
                context, direct_layer != NULL ? "ferrari-layer" : "ferrari-target",
                &completion_handle);
            if (completion_fd < 0) {
                close(dup_fd);
                context->needs_full_refresh = 1;
                context->needs_exact_repair = 0;
                pthread_mutex_unlock(&context->present_mutex);
                goto staging;
            }
            output_fence_fd = completion_fd;
            if (source_layer->acquireFenceFd >= 0) {
                output_fence_fd = sync_merge("ferrari-host-consume",
                                             source_layer->acquireFenceFd,
                                             completion_fd);
                close(completion_fd);
                if (output_fence_fd < 0) {
                    signal_completion_locked(context, &completion_handle, -EIO);
                    close(dup_fd);
                    context->needs_full_refresh = 1;
                    context->needs_exact_repair = 0;
                    pthread_mutex_unlock(&context->present_mutex);
                    goto staging;
                }
            }
            hints = frame_hints(context, now, !retain_bars);
            if (retain_bars) {
                /* A repair must scan a complete composition. Keep it armed:
                 * the next prepare sees it pending and composes normally. */
                hints &= ~(uint32_t)(RM_FRAME_HINT_FORCE_FULL |
                                     RM_FRAME_HINT_EXACT_REPAIR);
            }
            /* A retained application buffer cannot satisfy a whole-scene
             * repair, so frame_hints deliberately left the request armed.
             * Every other direct frame claimed its request atomically. */
            /* A complete client composition is what makes retention safe: the
             * host's canonical image only holds correct bar pixels once one has
             * been acknowledged. Tag it with the arrangement it captures so a
             * topology change in flight cannot validate the wrong baseline. */
            if (!complete_gpu && !retain_bars && direct_layer == NULL &&
                context->baseline_request_pending) {
                baseline_generation = context->strip_generation;
                context->baseline_request_pending = 0;
            }
            if (context->pending_direct.valid) {
                /* Latest wins; the superseded frame's damage still has to
                 * reach the panel, so it rides along with this one. */
                for (index = 0; index < context->pending_direct.damage.count; ++index)
                    add_damage(&damage, context->pending_direct.damage.rects[index]);
                if (retain_bars) {
                    /* The superseded frame may have been the composed repair
                     * the host asked for; its buffer is gone. Re-arm the
                     * repair instead of letting this retained frame inherit
                     * the flag: a retained present carries the application
                     * layer's own buffer, whose bands under the bars hold app
                     * pixels, and a host that trusts the flag scans them as
                     * whole-panel truth - writing app pixels into its
                     * canonical bar image and painting them over the on-glass
                     * bars. The armed repair makes the next prepare compose
                     * normally, so the repair still goes out one frame later
                     * on a buffer whose every pixel is real. */
                    const uint32_t inherited = context->pending_direct.hints &
                        (RM_FRAME_HINT_FORCE_FULL | RM_FRAME_HINT_EXACT_REPAIR);
                    if ((inherited & RM_FRAME_HINT_FORCE_FULL) != 0)
                        context->needs_full_refresh = 1;
                    else if ((inherited & RM_FRAME_HINT_EXACT_REPAIR) != 0 &&
                             !context->needs_full_refresh)
                        context->needs_exact_repair = 1;
                } else {
                    hints |= context->pending_direct.hints &
                        (RM_FRAME_HINT_FORCE_FULL | RM_FRAME_HINT_EXACT_REPAIR);
                }
                if ((hints & RM_FRAME_HINT_FORCE_FULL) != 0)
                    hints &= ~RM_FRAME_HINT_EXACT_REPAIR;
                /* Host never saw this allocation. Signal only the host half;
                 * the fence returned to SF is merged with its acquire fence,
                 * so GPU production still completes before reuse. */
                signal_completion_locked(
                    context, &context->pending_direct.completion_handle, 0);
                close_present_job(&context->pending_direct);
                ++context->coalesced_frames;
            }
            context->pending_direct.valid = 1;
            context->pending_direct.layer_render_path = render_path;
            context->pending_direct.frame_fd = dup_fd;
            context->pending_direct.acquire_fence_fd = source_layer->acquireFenceFd;
            source_layer->acquireFenceFd = -1;
            context->pending_direct.completion_handle = completion_handle;
            context->pending_direct.row_stride_bytes =
                (uint32_t)source_info.stride * (uint32_t)source_bytes_per_pixel;
            context->pending_direct.pixel_format = source_wire_format;
            context->pending_direct.hints = hints;
            context->pending_direct.timestamp_ns = now;
            context->pending_direct.establishes_baseline_generation = baseline_generation;
            context->pending_direct.retained_bars = retain_bars;
            context->pending_direct.damage = damage;
            if (direct_layer != NULL)
                source_layer->releaseFenceFd = output_fence_fd;
            else
                contents->retireFenceFd = output_fence_fd;
            pthread_cond_broadcast(&context->present_available);
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
        /* dup failed: fall back to the synchronous staging path. */
        context->needs_full_refresh = 1;
        context->needs_exact_repair = 0;
        pthread_mutex_unlock(&context->present_mutex);
    }

staging:
    acquire_begin_ns = monotonic_ns();
    result = wait_and_close_fence(&source_layer->acquireFenceFd);
    acquire_wait_ns = monotonic_ns() - acquire_begin_ns;
    if (result != 0) {
        pthread_mutex_lock(&context->present_mutex);
        ++context->dropped_frames;
        note_gpu_render_failure_locked(context, render_path);
        context->needs_full_refresh = 1;
        context->needs_exact_repair = 0;
        log_frame_error(context, monotonic_ns(), "client target fence", strerror(-result));
        pthread_mutex_unlock(&context->present_mutex);
        return 0;
    }
    pthread_mutex_lock(&context->client_mutex);
    now = monotonic_ns();
    if (ensure_frame_client(context, now) != 0) {
        pthread_mutex_unlock(&context->client_mutex);
        pthread_mutex_lock(&context->present_mutex);
        ++context->dropped_frames;
        note_gpu_render_failure_locked(context, render_path);
        pthread_mutex_unlock(&context->present_mutex);
        return 0;
    }
    pthread_mutex_lock(&context->present_mutex);
    collect_damage(contents, source_layer,
                   context->needs_full_refresh || context->needs_exact_repair,
                   &damage);
    if (gpu_full) {
        if (rm_gpu_full_should_present(damage.count))
            set_full_damage(&damage);
        else
            ++context->gpu_full_unchanged_skips;
    }
    pthread_mutex_unlock(&context->present_mutex);
    if (damage.count == 0) {
        pthread_mutex_unlock(&context->client_mutex);
        return 0;
    }
    use_direct = 0;
    if (direct_layer != NULL) {
        /* An overlay-promoted layer can only be presented directly; without a
         * usable descriptor the frame is dropped and the next one repaints. */
        pthread_mutex_unlock(&context->client_mutex);
        pthread_mutex_lock(&context->present_mutex);
        ++context->dropped_frames;
        context->needs_full_refresh = 1;
        context->needs_exact_repair = 0;
        pthread_mutex_unlock(&context->present_mutex);
        return 0;
    }
    {
        /* Presentation is synchronous. A single complete staging allocation
         * is sufficient and is updated only in the damaged rows. */
        destination = rm_frame_client_buffer(context->frame_client, 0, &destination_bytes);
        const int destination_bytes_per_pixel =
            ferrari_wire_bytes_per_pixel(context->client_staging_format);
        const size_t expected_destination_bytes =
            FERRARI_FRAME_PIXELS * (size_t)destination_bytes_per_pixel;
        if (destination == NULL || destination_bytes != expected_destination_bytes ||
            source_bytes_per_pixel == 0) {
            disconnect_frame_client(context, now);
            pthread_mutex_unlock(&context->client_mutex);
            pthread_mutex_lock(&context->present_mutex);
            ++context->dropped_frames;
            note_gpu_render_failure_locked(context, render_path);
            log_frame_error(context, now, "frame broker buffer", "unexpected frame size");
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
        copy_begin_ns = monotonic_ns();
        result = context->gralloc->lock(context->gralloc, source_layer->handle,
                                        GRALLOC_USAGE_SW_READ_OFTEN,
                                        0, 0, FERRARI_WIDTH, FERRARI_HEIGHT, &source);
        if (result != 0 || source == NULL) {
            pthread_mutex_unlock(&context->client_mutex);
            pthread_mutex_lock(&context->present_mutex);
            ++context->dropped_frames;
            note_gpu_render_failure_locked(context, render_path);
            context->needs_full_refresh = 1;
            context->needs_exact_repair = 0;
            log_frame_error(context, now, "gralloc lock",
                            strerror(result < 0 ? -result : result));
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
        copy_damage(destination, source, &damage, source_format,
                    context->client_staging_format, source_stride);
        result = context->gralloc->unlock(context->gralloc, source_layer->handle);
        copy_ns = monotonic_ns() - copy_begin_ns;
        if (result != 0) {
            pthread_mutex_unlock(&context->client_mutex);
            pthread_mutex_lock(&context->present_mutex);
            ++context->dropped_frames;
            note_gpu_render_failure_locked(context, render_path);
            context->needs_full_refresh = 1;
            context->needs_exact_repair = 0;
            log_frame_error(context, now, "gralloc unlock",
                            strerror(result < 0 ? -result : result));
            pthread_mutex_unlock(&context->present_mutex);
            return 0;
        }
    }

    pthread_mutex_lock(&context->present_mutex);
    hints = frame_hints(context, now, 1);
    ++context->sequence;
    pthread_mutex_unlock(&context->present_mutex);
    ipc_begin_ns = monotonic_ns();
    result = rm_frame_client_present_timed(
        context->frame_client, context->sequence, now, 0, hints,
        damage.rects, damage.count, acquire_wait_ns, copy_ns,
        error, sizeof(error));
    ipc_ns = monotonic_ns() - ipc_begin_ns;
    if (result < 0) disconnect_frame_client(context, now);
    pthread_mutex_unlock(&context->client_mutex);

    pthread_mutex_lock(&context->present_mutex);
    accumulate_timing(&context->acquire_wait_ns, &context->acquire_wait_max_ns,
                      acquire_wait_ns);
    accumulate_timing(&context->copy_ns, &context->copy_max_ns, copy_ns);
    accumulate_timing(&context->ipc_ns, &context->ipc_max_ns, ipc_ns);
    if (result < 0) {
        ++context->dropped_frames;
        note_gpu_render_failure_locked(context, render_path);
        context->needs_full_refresh = 1;
        context->needs_exact_repair = 0;
        context->baseline_valid = 0;
        context->baseline_request_pending = 1;
        log_frame_error(context, now, "frame presentation", error);
    } else {
        ++context->presented_frames;
        ++context->staging_frames;
        note_gpu_render_success_locked(context, render_path);
        context->last_present_ns = now;
        /* Repaint flags were consumed atomically when this frame took its
         * hints. Do not clear them here: a host request may have arrived while
         * the staging IPC was in flight and belongs to the next frame. */
        if (result == RM_FRAME_PRESENT_REPAINT_REQUESTED)
            arm_host_repaint(context, monotonic_ns());
        /* A host push may have arrived while this present was in flight. */
        if (rm_frame_client_take_exact_repaint(context->frame_client))
            service_host_push(context, monotonic_ns());
    }
    pthread_mutex_unlock(&context->present_mutex);
    (void)use_direct;
    return 0;
}

static int ferrari_set(hwc_composer_device_1_t* device, size_t num_displays,
                       hwc_display_contents_1_t** displays) {
    size_t display_index;
    if (displays == NULL) return -EINVAL;
    for (display_index = 0; display_index < num_displays; ++display_index) {
        hwc_display_contents_1_t* contents = displays[display_index];
        if (contents == NULL) continue;
        if (display_index == HWC_DISPLAY_PRIMARY)
            ferrari_present_primary(to_context(device), contents);
        else {
            size_t layer_index;
            contents->retireFenceFd = -1;
            for (layer_index = 0; layer_index < contents->numHwLayers; ++layer_index) {
                close_fence(&contents->hwLayers[layer_index].acquireFenceFd);
                contents->hwLayers[layer_index].releaseFenceFd = -1;
            }
        }
    }
    return 0;
}

static int ferrari_event_control(hwc_composer_device_1_t* device, int display,
                                 int event, int enabled) {
    struct ferrari_hwc_context* context = to_context(device);
    if (display != HWC_DISPLAY_PRIMARY || event != HWC_EVENT_VSYNC ||
        (enabled != 0 && enabled != 1)) return -EINVAL;
    pthread_mutex_lock(&context->state_mutex);
    context->vsync_enabled = enabled;
    pthread_cond_broadcast(&context->condition);
    pthread_mutex_unlock(&context->state_mutex);
    return 0;
}

static int ferrari_set_power_mode(hwc_composer_device_1_t* device, int display, int mode) {
    struct ferrari_hwc_context* context = to_context(device);
    int blank;
    int resumed;
    if (display != HWC_DISPLAY_PRIMARY) return -EINVAL;
    switch (mode) {
        case HWC_POWER_MODE_OFF: blank = 1; break;
        case HWC_POWER_MODE_NORMAL:
        case HWC_POWER_MODE_DOZE:
        case HWC_POWER_MODE_DOZE_SUSPEND: blank = 0; break;
        default: return -EINVAL;
    }
    pthread_mutex_lock(&context->state_mutex);
    resumed = context->blanked && !blank;
    context->blanked = blank;
    pthread_mutex_unlock(&context->state_mutex);
    if (blank) {
        pthread_mutex_lock(&context->present_mutex);
        context->host_repaint_due_ns = 0;
        context->needs_exact_repair = 0;
        pthread_cond_broadcast(&context->nudge_condition);
        pthread_mutex_unlock(&context->present_mutex);
        /* No queued frame may reach the panel after the display was told to
         * blank; the host paints its standby artwork past this point. */
        drain_direct_presents(context);
    }
    if (resumed) {
        pthread_mutex_lock(&context->present_mutex);
        context->needs_full_refresh = 1;
        context->needs_exact_repair = 0;
        pthread_mutex_unlock(&context->present_mutex);
    }
    return 0;
}

static int ferrari_query(hwc_composer_device_1_t* device, int what, int* value) {
    struct ferrari_hwc_context* context = to_context(device);
    if (value == NULL) return -EINVAL;
    switch (what) {
        case HWC_BACKGROUND_LAYER_SUPPORTED: *value = 0; return 0;
        case HWC_VSYNC_PERIOD:
            pthread_mutex_lock(&context->state_mutex);
            *value = (int)context->vsync_period_ns;
            pthread_mutex_unlock(&context->state_mutex);
            return 0;
        case HWC_DISPLAY_TYPES_SUPPORTED: *value = HWC_DISPLAY_PRIMARY_BIT; return 0;
        default: return -EINVAL;
    }
}

static void ferrari_register_procs(hwc_composer_device_1_t* device,
                                   const hwc_procs_t* procs) {
    struct ferrari_hwc_context* context = to_context(device);
    pthread_mutex_lock(&context->state_mutex);
    context->procs = procs;
    pthread_mutex_unlock(&context->state_mutex);
}

static void ferrari_dump(hwc_composer_device_1_t* device, char* buffer, int length) {
    struct ferrari_hwc_context* context = to_context(device);
    uint64_t presented;
    uint64_t dropped;
    uint64_t direct;
    uint64_t staging;
    uint64_t layers;
    uint64_t candidates;
    uint64_t gpu_full_frames;
    uint64_t gpu_full_candidates;
    uint64_t gpu_full_failures;
    uint64_t gpu_full_initial_empty_targets;
    uint64_t gpu_full_missing_targets;
    uint32_t gpu_full_last_missing_layers;
    uint64_t gpu_full_switches;
    uint64_t gpu_full_unchanged_skips;
    enum ferrari_layer_render_path requested_render;
    int retained_enabled;
    uint64_t retained_frames;
    int retained_baseline;
    uint64_t retained_generation;
    uint64_t retain_rejects[FERRARI_RETAIN_REJECT_COUNT];
    uint64_t strip_changes[RM_STRIP_CHANGE_COUNT];
    uint64_t strip_stale_damage;
    uint64_t layer_counts[8];
    uint64_t acquire_target;
    uint64_t acquire_layer;
    uint64_t acquire_total;
    uint64_t acquire_max;
    uint64_t copy_total;
    uint64_t copy_max;
    uint64_t ipc_total;
    uint64_t ipc_max;
    uint64_t vsync_callbacks;
    uint64_t vsync_missed;
    uint64_t vsync_late_max;
    uint64_t vsync_period;
    uint64_t config_switches;
    uint64_t host_repaint_acks;
    uint64_t host_repaint_requests;
    uint64_t host_repaint_due;
    int exact_repair_pending;
    int exact_repair_capable;
    int active_config;
    int connected;
    int probe_result;
    int probe_data_owner;
    uint32_t probe_reasons;
    struct redroid_buffer_info probe_info;
    uint64_t coalesced;
    uint64_t queue_wait_total;
    uint64_t queue_wait_max;
    uint64_t present_age_total;
    uint64_t present_age_max;
    uint64_t fences_created;
    uint64_t fences_signaled;
    uint64_t fence_errors;
    uint64_t fence_watchdog;
    int present_in_flight;
    int present_pending;
    if (buffer == NULL || length <= 0) return;
    pthread_mutex_lock(&context->present_mutex);
    presented = context->presented_frames;
    dropped = context->dropped_frames;
    direct = context->direct_frames;
    staging = context->staging_frames;
    layers = context->direct_layer_frames;
    candidates = context->direct_layer_candidates;
    gpu_full_frames = context->gpu_full_frames;
    gpu_full_candidates = context->gpu_full_candidates;
    gpu_full_failures = context->gpu_full_failures;
    gpu_full_initial_empty_targets = context->gpu_full_initial_empty_targets;
    gpu_full_missing_targets = context->gpu_full_missing_targets;
    gpu_full_last_missing_layers = context->gpu_full_last_missing_layers;
    gpu_full_switches = context->gpu_full_switches;
    gpu_full_unchanged_skips = context->gpu_full_unchanged_skips;
    retained_enabled = context->retained_bars_enabled && retained_bars_property_enabled();
    retained_frames = context->retained_frames;
    retained_baseline = context->baseline_valid &&
                        context->baseline_generation == context->strip_generation;
    retained_generation = context->strip_generation;
    memcpy(retain_rejects, context->retain_rejections, sizeof(retain_rejects));
    memcpy(strip_changes, context->strip_changes, sizeof(strip_changes));
    strip_stale_damage = context->strip_stale_damage;
    memcpy(layer_counts, context->layer_count_histogram, sizeof(layer_counts));
    acquire_target = context->acquire_wait_target_ns;
    acquire_layer = context->acquire_wait_layer_ns;
    acquire_total = context->acquire_wait_ns;
    acquire_max = context->acquire_wait_max_ns;
    copy_total = context->copy_ns;
    copy_max = context->copy_max_ns;
    ipc_total = context->ipc_ns;
    ipc_max = context->ipc_max_ns;
    probe_result = context->direct_probe_result;
    probe_reasons = context->direct_probe_reasons;
    probe_data_owner = context->direct_probe_data_owner;
    probe_info = context->direct_probe_info;
    coalesced = context->coalesced_frames;
    queue_wait_total = context->queue_wait_ns;
    queue_wait_max = context->queue_wait_max_ns;
    present_age_total = context->present_age_ns;
    present_age_max = context->present_age_max_ns;
    fences_created = context->release_fences_created;
    fences_signaled = context->release_fences_signaled;
    fence_errors = context->release_fence_errors;
    fence_watchdog = context->release_fence_watchdog_signals;
    present_in_flight = context->present_in_flight;
    present_pending = context->pending_direct.valid;
    host_repaint_acks = context->host_repaint_acks;
    host_repaint_requests = context->host_repaint_requests;
    host_repaint_due = context->host_repaint_due_ns;
    exact_repair_pending = context->needs_exact_repair;
    exact_repair_capable = context->client_supports_exact_repair;
    pthread_mutex_unlock(&context->present_mutex);
    pthread_mutex_lock(&context->client_mutex);
    connected = context->frame_client != NULL;
    pthread_mutex_unlock(&context->client_mutex);
    pthread_mutex_lock(&context->state_mutex);
    vsync_callbacks = context->vsync_callbacks;
    vsync_missed = context->vsync_missed;
    vsync_late_max = context->vsync_late_max_ns;
    vsync_period = context->vsync_period_ns;
    config_switches = context->config_switches;
    active_config = context->active_config;
    pthread_mutex_unlock(&context->state_mutex);
    requested_render = selected_layer_render_path();
    snprintf(buffer, (size_t)length,
             "%s HWC 1.5: %dx%d@15/30Hz dpi=%d protocol=%u broker=%s directFd=%s "
             "presented=%" PRIu64 " dropped=%" PRIu64 " direct=%" PRIu64
             " staging=%" PRIu64 " coalesced=%" PRIu64 " directLayers=%" PRIu64
             " layerCandidates=%" PRIu64 "\n"
             "renderPath requested=%s\n"
             "gpuFull frames=%" PRIu64 " candidates=%" PRIu64
             " failures=%" PRIu64 " switches=%" PRIu64
             " unchangedSkips=%" PRIu64
             " completeTarget=yes fullDamage=yes retainedBars=no\n"
             "clientTarget initialEmpty=%" PRIu64 " missing=%" PRIu64
             " lastMissingLayers=%" PRIu32 "\n"
             "retainedBars enabled=%s retained=%" PRIu64 " baseline=%s generation=%"
             PRIu64 " rejects[disabled=%" PRIu64 " noDirect=%" PRIu64 " layerCount=%"
             PRIu64 " noApp=%" PRIu64 " extraLayer=%" PRIu64 " blending=%" PRIu64
             " geometry=%" PRIu64 " transform=%" PRIu64 " format=%" PRIu64
             " changedStrip=%" PRIu64 " noBaseline=%" PRIu64 " repair=%" PRIu64 "]\n"
             "stripChanges absent=%" PRIu64 " handle=%" PRIu64 " geometry=%" PRIu64
             " requeued=%" PRIu64 " staleDamage=%" PRIu64 "\n"
             "layerCounts 0=%" PRIu64 " 1=%" PRIu64 " 2=%" PRIu64 " 3=%" PRIu64
             " 4=%" PRIu64 " 5=%" PRIu64 " 6=%" PRIu64 " 7+=%" PRIu64 "\n"
             "acquireSplitNs clientTarget=%" PRIu64 " appLayer=%" PRIu64 "\n"
             "timingNs acquireTotal=%" PRIu64 " acquireMax=%" PRIu64
             " copyTotal=%" PRIu64 " copyMax=%" PRIu64
             " ipcTotal=%" PRIu64 " ipcMax=%" PRIu64 "\n"
             "vsync activeConfig=%d periodNs=%" PRIu64 " switches=%" PRIu64
             " callbacks=%" PRIu64 " missed=%" PRIu64 " lateMaxNs=%" PRIu64 "\n"
             "hostRepaint pending=%s settleMs=%" PRIu64 " acks=%" PRIu64
             " requests=%" PRIu64
             " exactPending=%s exactCapable=%s\n"
             "asyncPresent inFlight=%s pending=%s fencesCreated=%" PRIu64
             " fencesSignaled=%" PRIu64 " fenceErrors=%" PRIu64
             " watchdogSignals=%" PRIu64 "\n"
             "asyncTimingNs queueWaitTotal=%" PRIu64 " queueWaitMax=%" PRIu64
             " presentAgeTotal=%" PRIu64 " presentAgeMax=%" PRIu64 "\n"
             "directProbe result=%d reasons=0x%x info={w=%d h=%d stride=%d fmt=%d "
             "usage=0x%x offset=%d size=%d fd=%d linear=%d owner=0x%x}\n",
             RM_HWC_DEVICE_LABEL, FERRARI_WIDTH, FERRARI_HEIGHT,
             FERRARI_DPI_THOUSANDTHS / 1000, RM_FRAME_PROTOCOL_VERSION,
             connected ? "connected" : "disconnected",
             direct_fd_enabled() ? "enabled" : "staging",
             presented, dropped,
             direct, staging, coalesced, layers, candidates,
             layer_render_path_name(requested_render),
             gpu_full_frames, gpu_full_candidates, gpu_full_failures,
             gpu_full_switches, gpu_full_unchanged_skips,
             gpu_full_initial_empty_targets, gpu_full_missing_targets,
             gpu_full_last_missing_layers,
             retained_enabled ? "yes" : "no", retained_frames,
             retained_baseline ? "valid" : "invalid", retained_generation,
             retain_rejects[FERRARI_RETAIN_REJECT_DISABLED],
             retain_rejects[FERRARI_RETAIN_REJECT_NO_DIRECT],
             retain_rejects[FERRARI_RETAIN_REJECT_LAYER_COUNT],
             retain_rejects[FERRARI_RETAIN_REJECT_NO_APP_LAYER],
             retain_rejects[FERRARI_RETAIN_REJECT_EXTRA_LAYER],
             retain_rejects[FERRARI_RETAIN_REJECT_BLENDING],
             retain_rejects[FERRARI_RETAIN_REJECT_GEOMETRY],
             retain_rejects[FERRARI_RETAIN_REJECT_TRANSFORM],
             retain_rejects[FERRARI_RETAIN_REJECT_FORMAT],
             retain_rejects[FERRARI_RETAIN_REJECT_CHANGED_STRIP],
             retain_rejects[FERRARI_RETAIN_REJECT_NO_BASELINE],
             retain_rejects[FERRARI_RETAIN_REJECT_REPAIR_REQUEST],
             strip_changes[RM_STRIP_CHANGE_ABSENT],
             strip_changes[RM_STRIP_CHANGE_HANDLE],
             strip_changes[RM_STRIP_CHANGE_GEOMETRY],
             strip_changes[RM_STRIP_CHANGE_REQUEUED],
             strip_stale_damage,
             layer_counts[0], layer_counts[1], layer_counts[2], layer_counts[3],
             layer_counts[4], layer_counts[5], layer_counts[6], layer_counts[7],
             acquire_target, acquire_layer,
             acquire_total, acquire_max,
             copy_total, copy_max, ipc_total, ipc_max, active_config, vsync_period,
             config_switches, vsync_callbacks, vsync_missed, vsync_late_max,
             host_repaint_due != 0 ? "yes" : "no",
             (uint64_t)(FERRARI_HOST_REPAINT_SETTLE_NS / 1000000ULL),
             host_repaint_acks,
             host_repaint_requests, exact_repair_pending ? "yes" : "no",
             exact_repair_capable ? "yes" : "no",
             present_in_flight ? "yes" : "no", present_pending ? "yes" : "no",
             fences_created, fences_signaled, fence_errors, fence_watchdog,
             queue_wait_total, queue_wait_max, present_age_total, present_age_max,
             probe_result, probe_reasons, probe_info.width, probe_info.height,
             probe_info.stride, probe_info.format, probe_info.usage,
             probe_info.offset, probe_info.size, probe_info.fd,
             probe_info.linear, (unsigned int)probe_data_owner);
}

static int ferrari_get_display_configs(hwc_composer_device_1_t* device, int display,
                                       uint32_t* configs, size_t* count) {
    size_t capacity;
    size_t written;
    (void)device;
    if (count == NULL || display != HWC_DISPLAY_PRIMARY) return -EINVAL;
    if (configs == NULL) {
        *count = FERRARI_CONFIG_COUNT;
        return 0;
    }
    capacity = *count;
    written = capacity < FERRARI_CONFIG_COUNT ? capacity : FERRARI_CONFIG_COUNT;
    if (written >= 1U) configs[0] = 0;
    if (written >= 2U) configs[1] = 1;
    *count = written;
    return 0;
}

static int ferrari_get_display_attributes(hwc_composer_device_1_t* device, int display,
                                          uint32_t config, const uint32_t* attributes,
                                          int32_t* values) {
    size_t index;
    (void)device;
    if (display != HWC_DISPLAY_PRIMARY || config >= FERRARI_CONFIG_COUNT ||
        attributes == NULL || values == NULL)
        return -EINVAL;
    for (index = 0; attributes[index] != HWC_DISPLAY_NO_ATTRIBUTE; ++index) {
        switch (attributes[index]) {
            case HWC_DISPLAY_VSYNC_PERIOD:
                values[index] = config == 0 ? (int32_t)FERRARI_LOW_VSYNC_PERIOD_NS
                                             : (int32_t)FERRARI_HIGH_VSYNC_PERIOD_NS;
                break;
            case HWC_DISPLAY_WIDTH: values[index] = FERRARI_WIDTH; break;
            case HWC_DISPLAY_HEIGHT: values[index] = FERRARI_HEIGHT; break;
            case HWC_DISPLAY_DPI_X:
            case HWC_DISPLAY_DPI_Y: values[index] = FERRARI_DPI_THOUSANDTHS; break;
            default: return -EINVAL;
        }
    }
    return 0;
}

static int ferrari_get_active_config(hwc_composer_device_1_t* device, int display) {
    struct ferrari_hwc_context* context = to_context(device);
    int active;
    if (display != HWC_DISPLAY_PRIMARY) return HWC_ERROR;
    pthread_mutex_lock(&context->state_mutex);
    active = context->active_config;
    pthread_mutex_unlock(&context->state_mutex);
    return active;
}

static int ferrari_set_active_config(hwc_composer_device_1_t* device, int display, int index) {
    struct ferrari_hwc_context* context = to_context(device);
    int changed = 0;
    if (display != HWC_DISPLAY_PRIMARY || index < 0 ||
        (uint32_t)index >= FERRARI_CONFIG_COUNT)
        return -EINVAL;
    pthread_mutex_lock(&context->state_mutex);
    if (context->active_config != index) {
        context->active_config = index;
        context->vsync_period_ns = index == 0 ? FERRARI_LOW_VSYNC_PERIOD_NS
                                              : FERRARI_HIGH_VSYNC_PERIOD_NS;
        ++context->config_switches;
        changed = 1;
        pthread_cond_broadcast(&context->condition);
    }
    pthread_mutex_unlock(&context->state_mutex);
    (void)changed;
    return 0;
}

static int ferrari_close(hw_device_t* device) {
    struct ferrari_hwc_context* context = (struct ferrari_hwc_context*)device;
    if (context == NULL) return 0;
    pthread_mutex_lock(&context->state_mutex);
    context->stopping = 1;
    context->vsync_enabled = 0;
    pthread_cond_broadcast(&context->condition);
    pthread_mutex_unlock(&context->state_mutex);
    pthread_join(context->vsync_thread, NULL);
    if (context->present_thread_started) {
        pthread_mutex_lock(&context->present_mutex);
        context->present_worker_stop = 1;
        /* Teardown is fail-open for SurfaceFlinger. The worker may be waiting
         * on a producer fence or a broker ACK; signal every host-consumption
         * fence before joining it so BufferQueue cannot deadlock behind a HAL
         * which is itself trying to shut down. A late worker completion sees
         * ENOENT and is harmless. */
        fail_all_completions_locked(context, -ECANCELED);
        pthread_cond_broadcast(&context->present_available);
        pthread_cond_broadcast(&context->nudge_condition);
        pthread_mutex_unlock(&context->present_mutex);
        pthread_join(context->present_thread, NULL);
    }
    if (context->nudge_thread_started) {
        pthread_mutex_lock(&context->present_mutex);
        context->nudge_stop = 1;
        pthread_cond_broadcast(&context->nudge_condition);
        pthread_mutex_unlock(&context->present_mutex);
        pthread_join(context->nudge_thread, NULL);
    }
    pthread_mutex_lock(&context->client_mutex);
    rm_frame_client_close(context->frame_client);
    context->frame_client = NULL;
    pthread_mutex_unlock(&context->client_mutex);
    if (context->fence_controller_fd >= 0) {
        close(context->fence_controller_fd);
        context->fence_controller_fd = -1;
    }
    pthread_cond_destroy(&context->condition);
    pthread_cond_destroy(&context->present_available);
    pthread_cond_destroy(&context->nudge_condition);
    pthread_mutex_destroy(&context->client_mutex);
    pthread_mutex_destroy(&context->present_mutex);
    pthread_mutex_destroy(&context->state_mutex);
    free(context);
    return 0;
}

static int ferrari_open(const hw_module_t* module, const char* name, hw_device_t** output) {
    const hw_module_t* gralloc_module = NULL;
    struct ferrari_hwc_context* context;
    pthread_condattr_t condition_attributes;
    int result;
    if (name == NULL || output == NULL || strcmp(name, HWC_HARDWARE_COMPOSER) != 0)
        return -EINVAL;
    result = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gralloc_module);
    if (result != 0 || gralloc_module == NULL) {
        ALOGE("cannot load gralloc module: %s", strerror(result < 0 ? -result : result));
        return result != 0 ? result : -ENODEV;
    }

    context = calloc(1, sizeof(*context));
    if (context == NULL) return -ENOMEM;
    context->fence_controller_fd = open(RM_SYNC_FENCE_DEVICE,
                                        O_RDWR | O_CLOEXEC);
    if (context->fence_controller_fd < 0) {
        result = -errno;
        ALOGE("cannot open real release-fence provider %s: %s",
              RM_SYNC_FENCE_DEVICE, strerror(errno));
        free(context);
        return result;
    }
    context->pending_direct.frame_fd = -1;
    context->pending_direct.acquire_fence_fd = -1;
    context->gralloc = (const gralloc_module_t*)gralloc_module;
    context->active_config = 0;
    context->vsync_period_ns = FERRARI_LOW_VSYNC_PERIOD_NS;
    context->requested_layer_render_path = FERRARI_LAYER_RENDER_ESTABLISHED;
    context->retained_bars_enabled = 1;
    context->strip_generation = 1;
    context->baseline_request_pending = 1;
    context->needs_full_refresh = 1;
    context->client_supports_direct = 1;
    // Buffer metadata is queried before the broker worker is guaranteed to
    // have connected. Seed the property-derived format here as well as in
    // ensure_frame_client(); otherwise a first classic/fallback client target
    // can be interpreted as four-byte BGRA before its two-byte allocation has
    // ever reached the transport handshake.
    context->client_target_565 = ferrari_client_target_uses_rgb565();
    context->client_staging_format = context->client_target_565
        ? RM_FRAME_PIXEL_FORMAT_RGB565 : RM_FRAME_PIXEL_FORMAT_XRGB8888;
    context->client_supports_exact_repair = 1;
    pthread_mutex_init(&context->state_mutex, NULL);
    pthread_mutex_init(&context->present_mutex, NULL);
    pthread_mutex_init(&context->client_mutex, NULL);
    pthread_condattr_init(&condition_attributes);
    pthread_condattr_setclock(&condition_attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&context->condition, &condition_attributes);
    pthread_cond_init(&context->present_available, &condition_attributes);
    pthread_cond_init(&context->nudge_condition, &condition_attributes);
    pthread_condattr_destroy(&condition_attributes);

    context->device.common.tag = HARDWARE_DEVICE_TAG;
    context->device.common.version = HWC_DEVICE_API_VERSION_1_5;
    context->device.common.module = (hw_module_t*)module;
    context->device.common.close = ferrari_close;
    context->device.prepare = ferrari_prepare;
    context->device.set = ferrari_set;
    context->device.eventControl = ferrari_event_control;
    context->device.setPowerMode = ferrari_set_power_mode;
    context->device.query = ferrari_query;
    context->device.registerProcs = ferrari_register_procs;
    context->device.dump = ferrari_dump;
    context->device.getDisplayConfigs = ferrari_get_display_configs;
    context->device.getDisplayAttributes = ferrari_get_display_attributes;
    context->device.getActiveConfig = ferrari_get_active_config;
    context->device.setActiveConfig = ferrari_set_active_config;

    result = pthread_create(&context->vsync_thread, NULL, vsync_main, context);
    if (result != 0) {
        pthread_cond_destroy(&context->condition);
        pthread_cond_destroy(&context->present_available);
        pthread_cond_destroy(&context->nudge_condition);
        pthread_mutex_destroy(&context->client_mutex);
        pthread_mutex_destroy(&context->present_mutex);
        pthread_mutex_destroy(&context->state_mutex);
        close(context->fence_controller_fd);
        free(context);
        return -result;
    }
    result = pthread_create(&context->present_thread, NULL, present_worker_main, context);
    if (result != 0) {
        pthread_mutex_lock(&context->state_mutex);
        context->stopping = 1;
        pthread_cond_broadcast(&context->condition);
        pthread_mutex_unlock(&context->state_mutex);
        pthread_join(context->vsync_thread, NULL);
        pthread_cond_destroy(&context->condition);
        pthread_cond_destroy(&context->present_available);
        pthread_cond_destroy(&context->nudge_condition);
        pthread_mutex_destroy(&context->client_mutex);
        pthread_mutex_destroy(&context->present_mutex);
        pthread_mutex_destroy(&context->state_mutex);
        close(context->fence_controller_fd);
        free(context);
        return -result;
    }
    context->present_thread_started = 1;
    result = pthread_create(&context->nudge_thread, NULL, nudge_main, context);
    if (result != 0) {
        pthread_mutex_lock(&context->state_mutex);
        context->stopping = 1;
        pthread_cond_broadcast(&context->condition);
        pthread_mutex_unlock(&context->state_mutex);
        pthread_join(context->vsync_thread, NULL);
        pthread_mutex_lock(&context->present_mutex);
        context->present_worker_stop = 1;
        pthread_cond_broadcast(&context->present_available);
        pthread_mutex_unlock(&context->present_mutex);
        pthread_join(context->present_thread, NULL);
        pthread_cond_destroy(&context->condition);
        pthread_cond_destroy(&context->present_available);
        pthread_cond_destroy(&context->nudge_condition);
        pthread_mutex_destroy(&context->client_mutex);
        pthread_mutex_destroy(&context->present_mutex);
        pthread_mutex_destroy(&context->state_mutex);
        close(context->fence_controller_fd);
        free(context);
        return -result;
    }
    context->nudge_thread_started = 1;
    *output = &context->device.common;
    return 0;
}

static struct hw_module_methods_t ferrari_module_methods = {
    .open = ferrari_open,
};

hwc_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWC_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWC_HARDWARE_MODULE_ID,
        .name = "reMarkable " RM_HWC_DEVICE_LABEL " frame-broker composer",
        .author = "reMarkable-Android",
        .methods = &ferrari_module_methods,
    },
};
