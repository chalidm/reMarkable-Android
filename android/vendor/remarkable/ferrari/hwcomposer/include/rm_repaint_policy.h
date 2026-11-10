/*
 * Copyright 2026 Chalid Raqami
 * SPDX-License-Identifier: Apache-2.0
 *
 * Small, lock-agnostic repaint-state transition shared by HWC and its host
 * regression test.  The caller must serialize the state it passes here.
 */
#pragma once

enum rm_repaint_claim {
    RM_REPAINT_CLAIM_NONE = 0,
    RM_REPAINT_CLAIM_EXACT,
    RM_REPAINT_CLAIM_FULL,
};

struct rm_repaint_transition {
    enum rm_repaint_claim claim;
    int full_pending;
    int exact_pending;
};

/* Claim exactly the repaint represented by the frame that is about to be
 * submitted.  Clearing it before the caller drops its lock is intentional:
 * a new request arriving while that frame is in flight then remains pending
 * for the following frame instead of being erased by the old frame's ACK. */
static inline struct rm_repaint_transition rm_claim_repaint(
        int full_pending, int exact_pending, int consume) {
    struct rm_repaint_transition result;
    result.claim = full_pending ? RM_REPAINT_CLAIM_FULL
                                : (exact_pending ? RM_REPAINT_CLAIM_EXACT
                                                 : RM_REPAINT_CLAIM_NONE);
    result.full_pending = full_pending;
    result.exact_pending = exact_pending;
    if (!consume) return result;
    if (result.claim == RM_REPAINT_CLAIM_FULL) {
        result.full_pending = 0;
        result.exact_pending = 0;
    } else if (result.claim == RM_REPAINT_CLAIM_EXACT) {
        result.exact_pending = 0;
    }
    return result;
}
