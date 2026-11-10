// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
// Eligibility rules for keeping the system bars on the panel.
//
// A wrong answer here does not degrade gracefully: retaining a bar that has
// actually changed leaves a stale clock or battery icon on glass, and
// retaining anything that is not a bar lets application pixels overwrite a
// surface SurfaceFlinger believes it owns. Every rule is therefore exercised
// against the shapes real layers take on this panel.

extern "C" {
#include "rm_gpu_full_policy.h"
#include "rm_repaint_policy.h"
#include "rm_retain_policy.h"
}

#include <iostream>
#include <string>

namespace {

constexpr int32_t kPanelWidth = 1620;
constexpr int32_t kPanelHeight = 2160;

int failures = 0;

void check(bool condition, const std::string& what) {
    std::cout << (condition ? "ok   " : "FAIL ") << what << '\n';
    if (!condition) ++failures;
}

// The real geometry this port produces: a 36 dp collapsed status bar and the
// navigation bar, over a full-panel application layer.
rm_layer_facts status_bar(const void* handle = reinterpret_cast<const void*>(0x1)) {
    rm_layer_facts layer{};
    layer.left = 0;
    layer.top = 0;
    layer.right = kPanelWidth;
    layer.bottom = 51;
    layer.blending = RM_BLENDING_NONE;
    layer.plane_alpha = 255;
    layer.has_handle = 1;
    layer.handle = handle;
    return layer;
}

rm_layer_facts navigation_bar(const void* handle = reinterpret_cast<const void*>(0x2)) {
    rm_layer_facts layer = status_bar(handle);
    layer.top = 2074;
    layer.bottom = kPanelHeight;
    return layer;
}

bool is_strip(const rm_layer_facts& layer, rm_retain_reject& reason) {
    return rm_layer_is_system_strip(&layer, kPanelWidth, kPanelHeight, &reason) != 0;
}

} // namespace

int main() {
    check(rm_gpu_full_should_present(0) && rm_gpu_full_should_present(1) &&
              rm_gpu_full_should_present(64),
          "GPU-full sends every complete target to the host RGB scene gate");
    check(rm_gpu_full_empty_initial_target(1, 1, 0, 0),
          "target-only initialization has no client pixels to drop");
    check(!rm_gpu_full_empty_initial_target(0, 0, 0, 0) &&
              !rm_gpu_full_empty_initial_target(1, 0, 0, 0) &&
              !rm_gpu_full_empty_initial_target(2, 1, 0, 0) &&
              !rm_gpu_full_empty_initial_target(1, 1, 0, 1) &&
              !rm_gpu_full_empty_initial_target(1, 1, 1, 0),
          "missing app/runtime buffers remain failures; real targets must present");

    {
        const auto exact = rm_claim_repaint(0, 1, 1);
        check(exact.claim == RM_REPAINT_CLAIM_EXACT &&
                  exact.full_pending == 0 && exact.exact_pending == 0,
              "a staging frame atomically claims its exact repaint");
        const auto newer_request = rm_claim_repaint(
            exact.full_pending, 1, 0);
        check(newer_request.claim == RM_REPAINT_CLAIM_EXACT &&
                  newer_request.exact_pending == 1,
              "a repaint arriving during staging IPC remains pending");
        const auto retained = rm_claim_repaint(0, 1, 0);
        check(retained.claim == RM_REPAINT_CLAIM_EXACT &&
                  retained.exact_pending == 1,
              "a retained app-only frame cannot consume an exact repair");
        const auto full = rm_claim_repaint(1, 1, 1);
        check(full.claim == RM_REPAINT_CLAIM_FULL &&
                  full.full_pending == 0 && full.exact_pending == 0,
              "a claimed full repaint supersedes an older exact repaint");
    }

    rm_retain_reject reason = RM_RETAIN_REJECT_NONE;

    check(is_strip(status_bar(), reason) && reason == RM_RETAIN_REJECT_NONE,
          "the collapsed status bar is a retainable strip");
    check(is_strip(navigation_bar(), reason),
          "the navigation bar is a retainable strip");

    // A translucent bar has to be composed against what is beneath it, and the
    // panel image is not available to SurfaceFlinger.
    {
        rm_layer_facts translucent = status_bar();
        translucent.blending = 0x0105;  // HWC_BLENDING_PREMULT
        check(!is_strip(translucent, reason) && reason == RM_RETAIN_REJECT_BLENDING,
              "a translucent bar is refused and reported as blending");
        rm_layer_facts faded = status_bar();
        faded.plane_alpha = 200;
        check(!is_strip(faded, reason) && reason == RM_RETAIN_REJECT_BLENDING,
              "a bar with plane alpha below opaque is refused");
    }

    // Popups, dialogs and the IME are the dangerous case: they are not
    // full-width, not anchored, or simply too large to be a bar.
    {
        rm_layer_facts popup = status_bar();
        popup.left = 200;
        popup.right = 1400;
        popup.top = 400;
        popup.bottom = 900;
        check(!is_strip(popup, reason) && reason == RM_RETAIN_REJECT_GEOMETRY,
              "a floating dialog is never treated as a system strip");

        rm_layer_facts ime = status_bar();
        ime.top = 1400;
        ime.bottom = kPanelHeight;
        check(!is_strip(ime, reason) && reason == RM_RETAIN_REJECT_GEOMETRY,
              "a full-width keyboard is too tall to retain");

        rm_layer_facts floating = status_bar();
        floating.top = 300;
        floating.bottom = 340;
        check(!is_strip(floating, reason) && reason == RM_RETAIN_REJECT_GEOMETRY,
              "a full-width band that touches neither edge is refused");
    }

    {
        rm_layer_facts rotated = status_bar();
        rotated.transform = 4;
        check(!is_strip(rotated, reason) && reason == RM_RETAIN_REJECT_TRANSFORM,
              "a transformed bar is refused");
        rm_layer_facts skipped = status_bar();
        skipped.skip = 1;
        check(!is_strip(skipped, reason) && reason == RM_RETAIN_REJECT_FORMAT,
              "a layer SurfaceFlinger asked us to skip is refused");
        rm_layer_facts handleless = status_bar();
        handleless.has_handle = 0;
        check(!is_strip(handleless, reason) && reason == RM_RETAIN_REJECT_FORMAT,
              "a bar without a buffer is refused");
    }

    // Unchanged means the same buffer, in the same place, with nothing
    // declared. Anything else must be composed and re-baselined.
    {
        const void* handle = reinterpret_cast<const void*>(0x1);
        rm_retained_strip retained{};
        retained.present = 1;
        retained.top = 0;
        retained.bottom = 51;
        retained.handle = handle;

        rm_layer_facts unchanged = status_bar(handle);
        check(rm_strip_is_unchanged(&retained, &unchanged) != 0,
              "an identical bar buffer with no damage may stay on the panel");

        // HWC1 surface damage is sticky: it carries the damage of whichever
        // frame last produced the buffer and is not cleared for a layer that
        // was not requeued, so an idle bar reports its own last redraw
        // forever. Buffer identity is the sound test; damage is not.
        rm_layer_facts redrawn = status_bar(handle);
        redrawn.damage_rect_count = 1;
        check(rm_strip_is_unchanged(&retained, &redrawn) != 0,
              "stale damage on an identical buffer does not disqualify a bar");

        rm_layer_facts same_slot_update = redrawn;
        same_slot_update.buffer_requeued = 1;
        check(rm_strip_change_reason(&retained, &same_slot_update) ==
                  RM_STRIP_CHANGE_REQUEUED,
              "a freshly queued same-slot clock update is not retained");

        rm_layer_facts swapped = status_bar(reinterpret_cast<const void*>(0x99));
        check(rm_strip_is_unchanged(&retained, &swapped) == 0,
              "a new bar buffer is not retained even without declared damage");

        rm_layer_facts moved = status_bar(handle);
        moved.bottom = 64;
        check(rm_strip_is_unchanged(&retained, &moved) == 0,
              "a bar that changed height is not retained");

        rm_retained_strip absent{};
        check(rm_strip_is_unchanged(&absent, &unchanged) == 0,
              "nothing is retained before a bar has been seen at all");

        // Why a strip counts as changed decides what to do about it: a bar
        // that is really redrawing is the caller's own doing, while a buffer
        // identity that is not stable across compositions is not, and the two
        // are indistinguishable in a bare reject count.
        check(rm_strip_change_reason(&retained, &unchanged) == RM_STRIP_UNCHANGED,
              "an identical bar reports no change at all");
        check(rm_strip_change_reason(&absent, &unchanged) == RM_STRIP_CHANGE_ABSENT,
              "a never-seen bar is attributed to absence, not to content");
        check(rm_strip_change_reason(&retained, &swapped) == RM_STRIP_CHANGE_HANDLE,
              "a different buffer is attributed to the handle");
        check(rm_strip_change_reason(&retained, &moved) == RM_STRIP_CHANGE_GEOMETRY,
              "a resized bar is attributed to geometry");
        check(rm_strip_change_reason(&retained, &redrawn) == RM_STRIP_UNCHANGED,
              "stale damage alone is not a change");
        check(rm_strip_change_reason(&retained, &same_slot_update) ==
                  RM_STRIP_CHANGE_REQUEUED,
              "a fresh acquire fence distinguishes redraw from sticky damage");

        // A real redraw arrives as a new buffer, and that is what disqualifies
        // the bar - with or without the damage that accompanies it.
        rm_layer_facts requeued = status_bar(reinterpret_cast<const void*>(0x77));
        requeued.damage_rect_count = 1;
        check(rm_strip_change_reason(&retained, &requeued) == RM_STRIP_CHANGE_HANDLE,
              "a genuine redraw is caught by its new buffer, not by its damage");
    }

    if (failures != 0) {
        std::cerr << failures << " retained-bar eligibility checks failed\n";
        return 1;
    }
    std::cout << "retained system bar policy tests passed\n";
    return 0;
}
