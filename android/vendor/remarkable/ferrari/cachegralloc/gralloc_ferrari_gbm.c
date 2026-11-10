/*
 * Copyright (C) 2026 Chalid Raqami
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * A narrow wrapper around the pinned reDroid GBM gralloc. Only the native
 * SurfaceFlinger client target changes: it is allocated as a linear cached
 * etnaviv GEM object, then registered with the untouched upstream GBM module.
 * Every other allocation and every mapping operation remains upstream-owned.
 */

#include <android/gralloc_handle.h>
#include <cutils/native_handle.h>
#include <dlfcn.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/etnaviv_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define FERRARI_WIDTH 1620
#define FERRARI_HEIGHT 2160
#define FERRARI_STRIDE_ALIGNMENT_PIXELS 16U
#define FERRARI_HANDLE_OWNER 0x46474348 /* "FGCH" */
#define GRALLOC_MODULE_PERFORM_GET_DRM_FD 0x40000002
#define REDROID_GRALLOC_PERFORM_GET_BUFFER_INFO 0x524d0001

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

struct ferrari_module {
    gralloc_module_t base;
    pthread_mutex_t mutex;
    void* upstream_dso;
    const gralloc_module_t* upstream;
};

struct ferrari_alloc_device {
    alloc_device_t base;
    alloc_device_t* upstream;
};

static int close_gem_handle(int drm_fd, uint32_t handle) {
    struct drm_gem_close close_arg;
    memset(&close_arg, 0, sizeof(close_arg));
    close_arg.handle = handle;
    return ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &close_arg);
}

static uint32_t bytes_per_pixel(int format) {
    switch (format) {
    case HAL_PIXEL_FORMAT_RGB_565:
        return 2U;
    case HAL_PIXEL_FORMAT_BGRA_8888:
    case HAL_PIXEL_FORMAT_RGBA_8888:
        return 4U;
    default:
        return 0U;
    }
}

static int ensure_upstream(struct ferrari_module* module) {
    int result = 0;
    pthread_mutex_lock(&module->mutex);
    if (module->upstream == NULL) {
#if defined(__LP64__)
        static const char path[] = "/vendor/lib64/hw/gralloc.gbm.so";
#else
        static const char path[] = "/vendor/lib/hw/gralloc.gbm.so";
#endif
        const hw_module_t* common;
        module->upstream_dso = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (module->upstream_dso == NULL) {
            ALOGE("cannot load pinned GBM gralloc: %s", dlerror());
            result = -ENOENT;
        } else {
            common = (const hw_module_t*)dlsym(module->upstream_dso,
                                                HAL_MODULE_INFO_SYM_AS_STR);
            if (common == NULL || common->id == NULL ||
                strcmp(common->id, GRALLOC_HARDWARE_MODULE_ID) != 0) {
                ALOGE("pinned GBM gralloc exports an invalid HAL module");
                dlclose(module->upstream_dso);
                module->upstream_dso = NULL;
                result = -EINVAL;
            } else {
                module->upstream = (const gralloc_module_t*)common;
            }
        }
    }
    pthread_mutex_unlock(&module->mutex);
    return result;
}

static int upstream_drm_fd(struct ferrari_module* module) {
    int drm_fd = -1;
    if (ensure_upstream(module) != 0 || module->upstream->perform == NULL)
        return -1;
    if (module->upstream->perform(module->upstream,
                                  GRALLOC_MODULE_PERFORM_GET_DRM_FD,
                                  &drm_fd) != 0)
        return -1;
    return drm_fd;
}

static int is_cached_client_target_request(int width, int height, int format,
                                           int usage) {
    return width == FERRARI_WIDTH && height == FERRARI_HEIGHT &&
           (format == HAL_PIXEL_FORMAT_BGRA_8888 ||
            format == HAL_PIXEL_FORMAT_RGBA_8888 ||
            format == HAL_PIXEL_FORMAT_RGB_565) &&
           (usage & GRALLOC_USAGE_HW_FB) != 0 &&
           (usage & GRALLOC_USAGE_HW_RENDER) != 0;
}

static buffer_handle_t allocate_cached_client_target(struct ferrari_module* module,
                                                      int width, int height,
                                                      int format, int usage,
                                                      int* out_stride) {
    const uint32_t aligned_width =
        ((uint32_t)width + FERRARI_STRIDE_ALIGNMENT_PIXELS - 1U) &
        ~(FERRARI_STRIDE_ALIGNMENT_PIXELS - 1U);
    const uint32_t pixel_bytes = bytes_per_pixel(format);
    const uint32_t stride_bytes = aligned_width * pixel_bytes;
    const uint64_t size = (uint64_t)stride_bytes * (uint32_t)height;
    struct drm_etnaviv_gem_new create_arg;
    struct drm_prime_handle prime_arg;
    native_handle_t* native;
    struct gralloc_handle_t* handle;
    int drm_fd;
    int result;

    if (out_stride == NULL || pixel_bytes == 0 || size == 0 || size > SIZE_MAX) {
        errno = EINVAL;
        return NULL;
    }
    drm_fd = upstream_drm_fd(module);
    if (drm_fd < 0) {
        errno = ENODEV;
        return NULL;
    }

    memset(&create_arg, 0, sizeof(create_arg));
    create_arg.size = size;
    create_arg.flags = ETNA_BO_CACHED;
    if (ioctl(drm_fd, DRM_IOCTL_ETNAVIV_GEM_NEW, &create_arg) != 0)
        return NULL;

    memset(&prime_arg, 0, sizeof(prime_arg));
    prime_arg.handle = create_arg.handle;
    prime_arg.flags = DRM_CLOEXEC | DRM_RDWR;
    if (ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime_arg) != 0) {
        const int saved = errno;
        (void)close_gem_handle(drm_fd, create_arg.handle);
        errno = saved;
        return NULL;
    }
    (void)close_gem_handle(drm_fd, create_arg.handle);

    native = gralloc_handle_create(width, height, format, usage);
    if (native == NULL) {
        close(prime_arg.fd);
        errno = ENOMEM;
        return NULL;
    }
    handle = gralloc_handle(native);
    handle->prime_fd = prime_arg.fd;
    handle->stride = stride_bytes;
    handle->data_owner = FERRARI_HANDLE_OWNER;
    handle->modifier = DRM_FORMAT_MOD_LINEAR;
    handle->reserved = 0;

    result = module->upstream->registerBuffer(module->upstream, native);
    if (result != 0) {
        native_handle_close(native);
        native_handle_delete(native);
        errno = result < 0 ? -result : result;
        return NULL;
    }
    *out_stride = (int)aligned_width;
    ALOGI("allocated cached linear client target %dx%d format=%d bpp=%u stride=%u size=%llu usage=0x%x",
          width, height, format, pixel_bytes, stride_bytes,
          (unsigned long long)size, usage);
    return native;
}

static int ferrari_register_buffer(const gralloc_module_t* base,
                                    buffer_handle_t handle) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    if (ensure_upstream(module) != 0) return -ENODEV;
    return module->upstream->registerBuffer(module->upstream, handle);
}

static int ferrari_unregister_buffer(const gralloc_module_t* base,
                                      buffer_handle_t handle) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    if (ensure_upstream(module) != 0) return -ENODEV;
    return module->upstream->unregisterBuffer(module->upstream, handle);
}

static int ferrari_lock(const gralloc_module_t* base, buffer_handle_t handle,
                         int usage, int x, int y, int width, int height,
                         void** address) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    if (ensure_upstream(module) != 0) return -ENODEV;
    return module->upstream->lock(module->upstream, handle, usage, x, y,
                                  width, height, address);
}

static int ferrari_unlock(const gralloc_module_t* base, buffer_handle_t handle) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    if (ensure_upstream(module) != 0) return -ENODEV;
    return module->upstream->unlock(module->upstream, handle);
}

static int ferrari_lock_ycbcr(const gralloc_module_t* base,
                               buffer_handle_t handle, int usage,
                               int x, int y, int width, int height,
                               struct android_ycbcr* ycbcr) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    if (ensure_upstream(module) != 0 || module->upstream->lock_ycbcr == NULL)
        return -ENOSYS;
    return module->upstream->lock_ycbcr(module->upstream, handle, usage,
                                        x, y, width, height, ycbcr);
}

static int ferrari_perform(const gralloc_module_t* base, int operation, ...) {
    struct ferrari_module* module = (struct ferrari_module*)base;
    va_list arguments;
    if (operation == REDROID_GRALLOC_PERFORM_GET_BUFFER_INFO) {
        buffer_handle_t native;
        struct redroid_buffer_info* output;
        const struct gralloc_handle_t* handle;
        uint32_t pixel_bytes;
        uint64_t size;
        va_start(arguments, operation);
        native = va_arg(arguments, buffer_handle_t);
        output = va_arg(arguments, struct redroid_buffer_info*);
        va_end(arguments);
        if (native == NULL || output == NULL ||
            native->numFds != GRALLOC_HANDLE_NUM_FDS ||
            native->numInts != GRALLOC_HANDLE_NUM_INTS)
            return -EINVAL;
        handle = gralloc_handle(native);
        if (handle->magic != GRALLOC_HANDLE_MAGIC ||
            handle->version != GRALLOC_HANDLE_VERSION)
            return -EINVAL;
        pixel_bytes = bytes_per_pixel((int)handle->format);
        if (pixel_bytes == 0 || handle->stride % pixel_bytes != 0)
            return -EINVAL;
        size = (uint64_t)handle->stride * handle->height;
        if (size > INT32_MAX) return -EOVERFLOW;
        *output = (struct redroid_buffer_info){
            (int)handle->width, (int)handle->height,
            (int)(handle->stride / pixel_bytes), (int)handle->format,
            (int)handle->usage, 0, (int)size, handle->prime_fd,
            handle->modifier == DRM_FORMAT_MOD_LINEAR ? 1 : 0};
        return 0;
    }
    if (operation == GRALLOC_MODULE_PERFORM_GET_DRM_FD) {
        int* output;
        if (ensure_upstream(module) != 0 || module->upstream->perform == NULL)
            return -ENODEV;
        va_start(arguments, operation);
        output = va_arg(arguments, int*);
        va_end(arguments);
        return module->upstream->perform(module->upstream, operation, output);
    }
    return -EINVAL;
}

static int ferrari_alloc(alloc_device_t* base, int width, int height,
                          int format, int usage, buffer_handle_t* out_handle,
                          int* out_stride) {
    struct ferrari_alloc_device* device = (struct ferrari_alloc_device*)base;
    struct ferrari_module* module = (struct ferrari_module*)base->common.module;
    buffer_handle_t handle = NULL;
    int saved = 0;
    if (out_handle == NULL || out_stride == NULL) return -EINVAL;
    if (is_cached_client_target_request(width, height, format, usage)) {
        handle = allocate_cached_client_target(module, width, height, format,
                                               usage, out_stride);
        if (handle != NULL) {
            *out_handle = handle;
            return 0;
        }
        saved = errno;
        ALOGE("cached client-target allocation failed (%s); using upstream WC buffer",
              strerror(saved));
    }
    return device->upstream->alloc(device->upstream, width, height, format,
                                   usage, out_handle, out_stride);
}

static int ferrari_free(alloc_device_t* base, buffer_handle_t handle) {
    struct ferrari_alloc_device* device = (struct ferrari_alloc_device*)base;
    struct ferrari_module* module = (struct ferrari_module*)base->common.module;
    const native_handle_t* native = handle;
    if (native != NULL && native->numFds == GRALLOC_HANDLE_NUM_FDS &&
        native->numInts == GRALLOC_HANDLE_NUM_INTS) {
        struct gralloc_handle_t* gbm = gralloc_handle(handle);
        if (gbm->magic == GRALLOC_HANDLE_MAGIC &&
            gbm->version == GRALLOC_HANDLE_VERSION &&
            gbm->data_owner == FERRARI_HANDLE_OWNER) {
            int result = module->upstream->unregisterBuffer(module->upstream, handle);
            native_handle_close(handle);
            native_handle_delete((native_handle_t*)handle);
            return result;
        }
    }
    return device->upstream->free(device->upstream, handle);
}

static int ferrari_close(hw_device_t* common) {
    struct ferrari_alloc_device* device = (struct ferrari_alloc_device*)common;
    int result = 0;
    if (device->upstream != NULL)
        result = device->upstream->common.close(&device->upstream->common);
    free(device);
    return result;
}

static int ferrari_open(const hw_module_t* common, const char* name,
                         hw_device_t** out_device) {
    struct ferrari_module* module = (struct ferrari_module*)common;
    struct ferrari_alloc_device* device;
    hw_device_t* upstream_common = NULL;
    int result;
    if (out_device == NULL || strcmp(name, GRALLOC_HARDWARE_GPU0) != 0)
        return -EINVAL;
    result = ensure_upstream(module);
    if (result != 0) return result;
    result = module->upstream->common.methods->open(&module->upstream->common,
                                                     name, &upstream_common);
    if (result != 0) return result;
    device = (struct ferrari_alloc_device*)calloc(1, sizeof(*device));
    if (device == NULL) {
        upstream_common->close(upstream_common);
        return -ENOMEM;
    }
    device->upstream = (alloc_device_t*)upstream_common;
    device->base.common.tag = HARDWARE_DEVICE_TAG;
    device->base.common.version = 0;
    device->base.common.module = &module->base.common;
    device->base.common.close = ferrari_close;
    device->base.alloc = ferrari_alloc;
    device->base.free = ferrari_free;
    *out_device = &device->base.common;
    return 0;
}

static hw_module_methods_t ferrari_methods = {
    .open = ferrari_open,
};

struct ferrari_module HAL_MODULE_INFO_SYM = {
    .base = {
        .common = {
            .tag = HARDWARE_MODULE_TAG,
            // Match the pinned upstream module. Its synchronous lock API is
            // deliberate; advertising 0.3 with null async hooks would make
            // callers believe fence-taking entry points are available.
            .module_api_version = GRALLOC_MODULE_API_VERSION_0_1,
            .hal_api_version = HARDWARE_HAL_API_VERSION,
            .id = GRALLOC_HARDWARE_MODULE_ID,
            .name = "Ferrari cached GBM allocator",
            .author = "reMarkable Android port",
            .methods = &ferrari_methods,
        },
        .registerBuffer = ferrari_register_buffer,
        .unregisterBuffer = ferrari_unregister_buffer,
        .lock = ferrari_lock,
        .unlock = ferrari_unlock,
        .perform = ferrari_perform,
        .lock_ycbcr = ferrari_lock_ycbcr,
    },
    .mutex = PTHREAD_MUTEX_INITIALIZER,
};
