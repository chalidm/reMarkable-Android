/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright (C) 2026 Chalid Raqami */
#ifndef RM_GPU_FULL_POLICY_H
#define RM_GPU_FULL_POLICY_H

#include <stdint.h>

/* Color #6 deliberately makes the host's panel-visible full-scene comparison
 * authoritative. HWC1's explicit-unchanged sentinel is only producer metadata:
 * geometry, composition, or an under-declared layer can still change the
 * complete GPU target. Always transmit that target and let displayd compare
 * all RGB pixels, ignore alpha/X churn, and decide whether any panel work is
 * warranted. This restores the mode's no-damage-check contract without
 * restoring idle flashes. */
static inline int rm_gpu_full_should_present(uint32_t producer_damage_count) {
    (void)producer_damage_count;
    return 1;
}

/* HWC2On1Adapter always appends a framebuffer target, even with zero app
 * layers. Before the first client composition its handle is null: there are
 * no pixels to present yet, rather than a lost frame. Do not generalize this
 * exception to missing targets, app layers, or a renderer already in use. */
static inline int rm_gpu_full_empty_initial_target(
        uint32_t layer_count, int framebuffer_target, int has_handle,
        uint64_t presented_frames) {
    return layer_count == 1U && framebuffer_target && !has_handle &&
           presented_frames == 0U;
}

#endif /* RM_GPU_FULL_POLICY_H */
