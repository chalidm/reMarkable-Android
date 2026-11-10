/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright (C) 2026 Chalid Raqami */
#ifndef RM_RETAIN_POLICY_H
#define RM_RETAIN_POLICY_H

/* Eligibility rules for keeping the system bars on the panel.
 *
 * These are the decisions that determine whether an application layer may be
 * sent on its own while the status and navigation bars stay as they already
 * are on glass. Getting one wrong does not degrade gracefully - it leaves a
 * stale bar, or lets application pixels overwrite one - so they are expressed
 * over plain values rather than composer structures, and tested directly.
 */

#include <stdint.h>

enum rm_retain_reject {
    RM_RETAIN_REJECT_NONE = 0,
    RM_RETAIN_REJECT_DISABLED,
    RM_RETAIN_REJECT_NO_DIRECT,
    RM_RETAIN_REJECT_LAYER_COUNT,
    RM_RETAIN_REJECT_NO_APP_LAYER,
    RM_RETAIN_REJECT_EXTRA_LAYER,
    RM_RETAIN_REJECT_BLENDING,
    RM_RETAIN_REJECT_GEOMETRY,
    RM_RETAIN_REJECT_TRANSFORM,
    RM_RETAIN_REJECT_FORMAT,
    RM_RETAIN_REJECT_CHANGED_STRIP,
    RM_RETAIN_REJECT_NO_BASELINE,
    RM_RETAIN_REJECT_REPAIR_REQUEST,
    RM_RETAIN_REJECT_COUNT
};

/* Everything about one composer layer this decision depends on. */
struct rm_layer_facts {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
    uint32_t transform;
    int32_t blending;      /* HWC_BLENDING_NONE is 0x0100. */
    uint32_t plane_alpha;
    int skip;
    int has_handle;
    uint32_t damage_rect_count;
    /* A fresh producer buffer/fence was queued for this composition even if
     * BufferQueue reused the same slot and therefore the same handle. */
    int buffer_requeued;
    const void* handle;
};

#define RM_BLENDING_NONE 0x0100

/* A system strip is a full-width band anchored to the top or the bottom of the
 * panel, opaque, unscaled and untransformed. A popup, dialog, IME, scrim or
 * any floating surface is deliberately not one: those must be composed
 * normally, because the panel image underneath them is not available to
 * SurfaceFlinger. */
static inline int rm_layer_is_system_strip(const struct rm_layer_facts* layer,
                                           int32_t panel_width, int32_t panel_height,
                                           enum rm_retain_reject* reason) {
    if (layer->left != 0 || layer->right != panel_width || layer->bottom <= layer->top) {
        *reason = RM_RETAIN_REJECT_GEOMETRY;
        return 0;
    }
    if (layer->top != 0 && layer->bottom != panel_height) {
        *reason = RM_RETAIN_REJECT_GEOMETRY;
        return 0;
    }
    /* Too tall to be a bar. Retaining a band this size would hide a real
     * sibling surface behind it. */
    if (layer->bottom - layer->top >= panel_height / 4) {
        *reason = RM_RETAIN_REJECT_GEOMETRY;
        return 0;
    }
    if (layer->transform != 0) {
        *reason = RM_RETAIN_REJECT_TRANSFORM;
        return 0;
    }
    if (layer->blending != RM_BLENDING_NONE || layer->plane_alpha != 255) {
        *reason = RM_RETAIN_REJECT_BLENDING;
        return 0;
    }
    if (layer->skip || !layer->has_handle) {
        *reason = RM_RETAIN_REJECT_FORMAT;
        return 0;
    }
    *reason = RM_RETAIN_REJECT_NONE;
    return 1;
}

/* What was retained last time, so an unchanged strip can be recognized. */
struct rm_retained_strip {
    int present;
    int32_t top;
    int32_t bottom;
    const void* handle;
};

/* Why a strip could not be treated as unchanged. A retention that never
 * engages is otherwise indistinguishable from one that engages and does
 * nothing, and the three causes call for completely different fixes: a bar
 * that really is redrawing, a bar that moved, or a buffer identity that is not
 * stable across compositions even though the content is. */
enum rm_strip_change {
    RM_STRIP_UNCHANGED = 0,
    RM_STRIP_CHANGE_ABSENT,
    RM_STRIP_CHANGE_HANDLE,
    RM_STRIP_CHANGE_GEOMETRY,
    RM_STRIP_CHANGE_REQUEUED,
    RM_STRIP_CHANGE_COUNT
};

/* A strip may be left on the panel only while its content is provably
 * unchanged: the same buffer, in the same place.
 *
 * Declared damage is deliberately NOT consulted. In HWC1 a layer's
 * surfaceDamage is sticky - it carries the damage of whichever frame last
 * produced the buffer, and is not cleared for a layer that simply was not
 * requeued - so an idle bar keeps reporting the damage of its own last redraw
 * forever. Measured on device: the bars reported damage on 29 evaluations
 * against 7 actual buffer changes, which alone prevented retention from ever
 * engaging. Buffer identity is the common fast test. BufferQueue may,
 * however, dequeue and redraw the same slot after it becomes available; that
 * is the same handle carrying a fresh acquire fence. Such a requeue must be
 * composed so a status-clock tick reaches the host. Sticky damage without a
 * fresh buffer remains harmless and retainable. */
static inline enum rm_strip_change rm_strip_change_reason(
        const struct rm_retained_strip* previous, const struct rm_layer_facts* layer) {
    if (!previous->present) return RM_STRIP_CHANGE_ABSENT;
    if (previous->top != layer->top || previous->bottom != layer->bottom)
        return RM_STRIP_CHANGE_GEOMETRY;
    if (previous->handle != layer->handle) return RM_STRIP_CHANGE_HANDLE;
    if (layer->buffer_requeued) return RM_STRIP_CHANGE_REQUEUED;
    return RM_STRIP_UNCHANGED;
}

static inline int rm_strip_is_unchanged(const struct rm_retained_strip* previous,
                                        const struct rm_layer_facts* layer) {
    return rm_strip_change_reason(previous, layer) == RM_STRIP_UNCHANGED;
}

#endif /* RM_RETAIN_POLICY_H */
