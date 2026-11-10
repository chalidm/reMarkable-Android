// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace rm::android {

enum class UpdateMode {
    mono_fast,
    mono_quality,
    // Vendor UI waveform with the source pixels left in colour. This is for
    // tiny, isolated clock/battery/caret transactions: it updates the changed
    // pixels without repeatedly re-driving a coloured background through the
    // Content waveform. It is an internal actuator, never a selectable mode.
    ui_preserve_color,
    // Static-UI waveform with source colour bytes preserved. Exact-small
    // updates use this only inside the neutral Android system strips, where a
    // compact padded drive is more reliable than submitting individual
    // one-pixel glyph runs through the Pen waveform. It is backend-internal
    // and never a selectable policy mode.
    system_ui_preserve_color,
    color,
    color_full,
};

// User-selected waveform override, applied per foreground app by the E-Ink
// Center through rm-androidd. `automatic` restores the content-driven policy.
enum class PolicyOverride {
    automatic,
    mono_fast,
    mono_quality,
    color,
    // Legacy partial-waveform mode names still parse as `color`, so saved
    // per-app choices migrate safely.
    color_full_gpu_ghost,
};

[[nodiscard]] inline constexpr bool is_color_override(PolicyOverride mode) noexcept {
    return mode == PolicyOverride::color ||
           mode == PolicyOverride::color_full_gpu_ghost;
}

// Unlike a monochrome waveform, a monochrome override is an output contract:
// every pixel submitted while it is selected must be luminance-only, including
// explicit/full cleanups whose physical actuator is still color_full.
[[nodiscard]] inline constexpr bool is_monochrome_override(
    PolicyOverride mode) noexcept {
    return mode == PolicyOverride::mono_fast ||
           mode == PolicyOverride::mono_quality;
}

// Color #6 describes frame *delivery*, not waveform policy. HWC composes every
// layer into one complete client target - no retained bars, no direct-layer
// handoff or secondary scene - and displayd consequently trusts no producer
// damage hint: it compares the whole frame against its canonical copy and uses
// that exact result. Nothing else in the pipeline reads producer damage shape,
// which is what makes this the visually cleanest colour mode.
//
// Its waveform stance is unchanged for material scenes: whatever comes to
// rest on the glass is cleaned with the whole-panel pigment cycle, which is
// why this is the only colour mode that leaves no residual ghost. A bounded
// clock/battery/caret exception is derived from this same complete scan and
// uses a localized partial waveform; it never trusts producer damage. Cleaning
// per *frame* was the defect - see the loading-stage note below.
[[nodiscard]] inline constexpr bool is_complete_scan_override(
    PolicyOverride mode) noexcept {
    return mode == PolicyOverride::color_full_gpu_ghost;
}

// The explicitly clean colour choice shares the foreground ledger that decides
// *when* a whole-panel cleanup is owed: a launch or component edge, evidenced
// by real changed area and a trailing quiet window, never by elapsed time.
// Color #6 cleans every settled change, and consults the ledger for one thing
// only: while a transition is still assembling its first screen, those stages
// are deposited rather than cleaned, so a launch costs one flash instead of
// one per loading stage.
[[nodiscard]] inline constexpr bool is_activity_clean_override(
    PolicyOverride mode) noexcept {
    return mode == PolicyOverride::color_full_gpu_ghost;
}

// Foreground launch/component evidence may earn a terminal cleanup in every
// colour mode. Flicker-reduced uses a higher debt threshold than the
// explicitly clean choice, so it still avoids flashes for isolated/static
// repaints while bounding multi-stage loading ghosting.
[[nodiscard]] inline constexpr bool is_activity_refresh_override(
    PolicyOverride mode) noexcept {
    return mode == PolicyOverride::color || is_activity_clean_override(mode);
}

/** The waveform classes that render the panel without colour. Their pixels are
 *  flattened to luminance on the way to the panel, so switching in or out of
 *  one is the only mode change that requires the image to be re-copied. */
[[nodiscard]] inline constexpr bool is_monochrome_mode(UpdateMode mode) noexcept {
    return mode == UpdateMode::mono_fast || mode == UpdateMode::mono_quality;
}

// Host-internal content hint. displayd derives it from the producer's declared
// damage before TileDiffer widens that damage to whole tiles, and masks it out
// of anything a guest sends, so classification never depends on tile rounding.
inline constexpr std::uint32_t hint_status_bar_only = 1U << 30;

// True when every declared rectangle lies inside the top strip. An empty
// damage list is not status-bar-only: it carries no evidence either way.
[[nodiscard]] bool damage_is_status_bar_only(std::span<const Rect> damage,
                                             std::uint32_t strip_height) noexcept;

// True when any rectangle overlaps the top strip or the bottom strip.
[[nodiscard]] bool damage_touches_system_strips(std::span<const Rect> damage,
                                                std::int32_t content_top,
                                                std::int32_t content_bottom) noexcept;

// True when any rectangle lies entirely inside the top strip or entirely
// inside the bottom strip - the shape of a genuine bar redraw. Deliberately
// not mere overlap: a fullscreen application window extends under the bars,
// so its full-window damage rectangle overlaps the strips on every repaint
// without saying anything about the bars themselves - and treating that as
// bar intent is what still let launch-storm frames drive bar slivers.
[[nodiscard]] bool damage_declares_system_strips(std::span<const Rect> damage,
                                                 std::int32_t content_top,
                                                 std::int32_t content_bottom) noexcept;

// Clip every rectangle to the content band between the system strips,
// dropping what falls entirely inside a strip. The differ works on 32-pixel
// tiles and both bar edges sit mid-tile, so an application repaint in a
// boundary tile otherwise re-drives a sliver of bar pixels with the app's
// waveform on every nearby content change - the bars visibly flickering
// along with content they are not part of.
void clip_damage_to_content_band(std::vector<Rect>& damage,
                                 std::int32_t content_top,
                                 std::int32_t content_bottom) noexcept;

// Exact union area inside the application content band. Unlike a
// status-bar-only boolean, this handles bottom-bar-only and mixed
// content/strip presents without charging either system strip to app debt.
[[nodiscard]] std::uint64_t damage_area_in_content_band(
    std::span<const Rect> damage, std::int32_t content_top,
    std::int32_t content_bottom) noexcept;

// A whole-panel settled endpoint follows substantive application pixels, not
// producer transactions. System-strip traffic (for example a clock tick) and
// byte-identical frames may still arrive while a terminal clean is executing,
// but neither may earn a second whole-panel flash afterwards.
[[nodiscard]] bool damage_rearms_settled_full_refresh(
    std::span<const Rect> changed_damage,
    std::span<const Rect> producer_damage,
    std::int32_t content_top, std::int32_t content_bottom,
    std::uint64_t minimum_content_pixels) noexcept;

struct SystemBandDamage {
    std::vector<Rect> content;
    std::vector<Rect> strips;
};

// Split normalized damage exactly at the real system-strip boundaries. This
// is intentionally independent of TileDiffer's tile grid: both Ferrari bar
// edges lie inside a 32-pixel tile.
[[nodiscard]] SystemBandDamage split_damage_at_system_bands(
    std::span<const Rect> damage, std::int32_t content_top,
    std::int32_t content_bottom) noexcept;

// Turn exact changed-pixel fragments in the top/bottom Android system strips
// into small panel-safe drive regions. The ACEP engine accepts one-pixel
// rectangles but does not reliably actuate a clock glyph when it is submitted
// as many independent horizontal runs. Nearby fragments are first grouped,
// then padded and aligned without ever crossing into application content.
[[nodiscard]] std::vector<Rect> reliable_system_strip_damage(
    std::span<const Rect> damage, std::int32_t content_top,
    std::int32_t content_bottom) noexcept;

struct PolicyConfig {
    // Eight panel-equivalents bounds physical pigment debt before it becomes
    // plainly visible on image-heavy pages. The independent 30-second floor
    // below still prevents a sequence of full-colour flashes.
    std::uint64_t full_refresh_changed_pixels{
        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * 8};
    // Deliberately not lowered alongside the pixel threshold. Present count is
    // a backstop for content that never accumulates area - many tiny updates -
    // and tightening both at once compounds into a visibly higher flash rate
    // without evidence that presentation count alone tracks pigment debt.
    std::uint32_t full_refresh_present_count{900};
    std::uint64_t settle_interval_ns{180'000'000ULL};
    std::uint64_t full_refresh_idle_ns{500'000'000ULL};
    std::uint64_t minimum_full_refresh_interval_ns{30'000'000'000ULL};
    // Two large frames inside this window establish an animation. A lone
    // full-screen repaint remains a quality update instead of being mistaken
    // for motion.
    std::uint64_t animation_detection_window_ns{250'000'000ULL};
    std::uint64_t animation_quiet_interval_ns{250'000'000ULL};
    // Periodic small repaints - a blinking cursor, a settings page's scan
    // list ticking over, a progress spinner - flash visibly when each one is
    // driven with a quality waveform. Updates changing no more than this
    // fraction of the panel, arriving within this window of the previous
    // present, ride the flash-free fast waveform instead and are requalified
    // by the settle pass once the churn stops.
    double small_update_area_fraction{0.15};
    std::uint64_t small_update_window_ns{1'500'000'000ULL};
    // Backward-compatible tuning value used by displayd only as an anti-strobe
    // floor between two *damage-earned* foreground refreshes. It never makes a
    // refresh due merely because this interval elapsed.
    std::uint64_t override_full_refresh_interval_ns{6'000'000'000ULL};
    // The overlay's 36 dp collapsed status bar is resolved from the selected
    // target density. Periodic status icons must not become the
    // trigger for a whole-panel refresh. This is compared against the producer's
    // own damage rather than TileDiffer's output: rounding damage up to 32-pixel
    // tiles would classify the application's top twelve pixels as status bar.
    // Zero disables this specialization.
    std::uint32_t status_bar_height_pixels{kStatusBarHeight};
};

// User-tunable dynamic-mode config from the E-Ink Center, delivered over the
// control socket and reloaded by the display daemon (docs/EINK_UI.md).
struct DynamicModeConfig {
    DynamicModeConfig() = default;
    DynamicModeConfig(bool detect_enabled, double area_fraction,
                      bool refresh_enabled = true,
                      std::uint64_t refresh_interval_ns = 0) noexcept
        : animation_detect_enabled(detect_enabled),
          animation_area_fraction(area_fraction),
          auto_full_refresh_enabled(refresh_enabled),
          auto_full_refresh_interval_ns(refresh_interval_ns) {}

    // Animation detection: two nearby presents that each change at least this fraction
    // of the panel establish an animation. Keep mono_fast active briefly, then
    // requalify the settled pixels. 0 disables.
    bool animation_detect_enabled{false};
    double animation_area_fraction{0.5};
    // Damage-driven automatic de-ghosting. Disabling it stops debt-earned
    // panel cleans; the minimum spacing between two automatic full refreshes
    // is user-tunable. Elapsed time by itself never earns one. Explicit full
    // refreshes are unaffected.
    // 0 keeps whatever PolicyConfig::minimum_full_refresh_interval_ns says, so
    // an unconfigured policy behaves exactly as before.
    bool auto_full_refresh_enabled{true};
    std::uint64_t auto_full_refresh_interval_ns{0};
    // Live policy knobs exposed through the E-Ink Center tuning broker. Their
    // defaults exactly match PolicyConfig, so adding the runtime surface does
    // not alter production behaviour until a user deliberately moves a control.
    // Optional keeps source compatibility with existing callers that only
    // update the original four dynamic fields: omitted workbench values leave
    // a caller-supplied PolicyConfig untouched. DisplayTuning always fills
    // every one when displayd reloads the live file.
    std::optional<std::uint64_t> full_refresh_changed_pixels;
    std::optional<std::uint32_t> full_refresh_present_count;
    std::optional<std::uint64_t> settle_interval_ns;
    std::optional<std::uint64_t> full_refresh_idle_ns;
    std::optional<std::uint64_t> animation_detection_window_ns;
    std::optional<std::uint64_t> animation_quiet_interval_ns;
    std::optional<double> small_update_area_fraction;
    std::optional<std::uint64_t> small_update_window_ns;
    std::optional<std::uint64_t> override_full_refresh_interval_ns;
};

// Why a whole-panel refresh was queued. Kept with the job so the reason is
// still known when it completes, rather than inferred from timing afterwards.
enum class FullRefreshCause : std::uint8_t {
    none = 0,
    pixel_debt,        // Accumulated changed area crossed the threshold.
    present_count,     // The many-small-updates backstop fired.
    motion_debt,       // Ghost debt settled at the end of a motion session.
    manual,            // A person asked: navigation button or shade endpoint.
    resume,            // First frame after resume, or a policy reset.
    mode_change,       // A waveform or colour selection needs a clean repaint.
    activity_debt,     // A foreground app endpoint earned a screen clean.
    reader_debt,       // A configured number of reader pages reached glass.
    tap_count,         // A per-app completed-finger-tap threshold was reached.
};

[[nodiscard]] const char* full_refresh_cause_name(FullRefreshCause cause) noexcept;

// Whole-panel cleanup is a semantic obligation independent of the partial
// waveform used for ordinary content. Keeping the actuator separate lets
// Clean #1 and Clean #5 share the exact same frame and queue semantics.
enum class PanelCleanupMethod : std::uint8_t {
    none = 0,
    color_full,
    ghost_bleach_now,
    ghost_bleach_then_color_full,
};

// Color #6's terminal cleanup actuator.
//
// The whole-panel color_full waveform is itself a complete pigment cycle, so
// it clears ghosting on its own. Prefixing it with GhostControl's bleach pass
// therefore bought nothing visible while costing 60-100 ms on every accepted
// material scene. Plain color_full is the production actuator.
//
// Both GhostControl actuators stay reachable for panel diagnostics.
// ghost_bleach_only is deliberately not a usable render mode: GhostControl
// cleans pigment but never submits the framebuffer copied into Quill, and
// because the bounded partial exception covers only tiny changes, the clean is
// still the only path for material content to reach the glass - selecting
// bleach alone leaves ordinary scenes visually frozen.
enum class FullGpuCleanupStage : std::uint8_t {
    color_full_only = 0,
    ghost_bleach_then_color_full,
    ghost_bleach_only,
};

[[nodiscard]] inline constexpr PanelCleanupMethod full_gpu_cleanup_method(
    FullGpuCleanupStage stage) noexcept {
    switch (stage) {
    case FullGpuCleanupStage::ghost_bleach_then_color_full:
        return PanelCleanupMethod::ghost_bleach_then_color_full;
    case FullGpuCleanupStage::ghost_bleach_only:
        return PanelCleanupMethod::ghost_bleach_now;
    case FullGpuCleanupStage::color_full_only: break;
    }
    return PanelCleanupMethod::color_full;
}

// Deliberately a distinct variable from the retired
// RM_DISPLAYD_GPU_FULL_COLOR_STAGE: that one's values carried the opposite
// sense, so a stale `=1` drop-in left on a device must not silently re-arm the
// bleach prefix under the new default.
[[nodiscard]] FullGpuCleanupStage parse_full_gpu_cleanup_stage(
    const char* value) noexcept;

[[nodiscard]] const char* panel_cleanup_method_name(
    PanelCleanupMethod method) noexcept;

// Every automatic cleanup is the plain whole-panel colour-full waveform. The
// retired Clean #5 selected the stock BleachNow prefix here for its debt
// causes; the GhostControl actuators remain reachable only as Color #6 panel
// diagnostics (RM_DISPLAYD_GPU_GHOST_CLEANUP).
[[nodiscard]] inline constexpr PanelCleanupMethod automatic_cleanup_method(
    PolicyOverride, FullRefreshCause) noexcept {
    return PanelCleanupMethod::color_full;
}

struct PolicyDecision {
    UpdateMode mode{UpdateMode::mono_quality};
    bool defer_for_settle{};
    std::uint64_t settle_delay_ns{};
    // True only for the policy's debt-triggered de-ghosting pass. Manual,
    // resume, and motion-terminal full refreshes remain explicit even though
    // all of them clear the same physical ghost debt once the panel owner
    // confirms submission. displayd owns foreground-activity refreshes outside
    // this per-frame decision.
    bool automatic_full_refresh{};
    // Only meaningful when mode is color_full.
    FullRefreshCause full_refresh_cause{FullRefreshCause::none};
};

// Resolve Color clean's exact animation-settle probe. A changed snapshot is
// another animation frame: show it with mono-fast and request a later probe.
// Only a fresh snapshot which is RGB-identical to the canonical scene earns
// the one terminal full clean.
[[nodiscard]] PolicyDecision large_animation_probe_decision(
    bool visible_change, std::uint64_t quiet_interval_ns) noexcept;

// Producer damage is only admission evidence. SurfaceFlinger can conservatively
// declare a complete client target for a clock or status-icon transaction; only
// the RGB delta measured by the complete-scene scan may establish the fast
// animation path and its terminal pigment debt.
[[nodiscard]] bool large_animation_evidence_is_substantive(
    std::uint64_t rgb_changed_pixels, std::uint64_t panel_pixels,
    double area_fraction) noexcept;

struct LargeAnimationObservation {
    bool active{};
    bool entered{};
};

// Stateful cadence detector shared by the normal post-diff policy and by
// Color clean's pre-coalescing admission gate. The latter is essential: that
// mode deliberately keeps only the newest complete scene while idle, so a
// detector which runs only after the coalescer can never see two animation
// frames and therefore can never switch the panel to mono-fast.
class LargeAnimationDetector {
public:
    [[nodiscard]] LargeAnimationObservation observe(
        bool enabled, bool established_evidence,
        std::uint64_t changed_pixels, std::uint64_t panel_pixels,
        double area_fraction, std::uint64_t timestamp_ns,
        std::uint64_t detection_window_ns,
        std::uint64_t quiet_interval_ns) noexcept;
    void reset() noexcept;

private:
    std::uint64_t candidate_ns_{};
    std::uint64_t last_large_frame_ns_{};
    bool active_{};
};

class DisplayPolicy {
public:
    explicit DisplayPolicy(PolicyConfig config = {});
    /** The waveform an explicit override pins the panel to, or nothing when
     *  the policy is automatic - in which case the content decides and there
     *  is no single mode to apply ahead of the next frame. */
    [[nodiscard]] std::optional<UpdateMode> override_update_mode() const noexcept {
        switch (override_) {
        case PolicyOverride::mono_fast: return UpdateMode::mono_fast;
        case PolicyOverride::mono_quality: return UpdateMode::mono_quality;
        case PolicyOverride::color: return UpdateMode::color;
        case PolicyOverride::color_full_gpu_ghost: return UpdateMode::color_full;
        case PolicyOverride::automatic: break;
        }
        return std::nullopt;
    }
    [[nodiscard]] PolicyDecision decide(
        std::uint32_t hints, std::span<const Rect> damage,
        std::uint64_t timestamp_ns, bool established_animation = false);
    // Queue admission is not panel completion. Mark a selected full refresh
    // pending as soon as the bounded owner accepts its intent, then clear the
    // debt only when that owner reports a successful color_full submission.
    void mark_full_refresh_pending() noexcept { full_refresh_pending_ = true; }
    void record_completed(UpdateMode mode, std::uint64_t changed_pixels,
                          std::uint64_t timestamp_ns);
    // Once completed partial work has earned an automatic full refresh, return
    // the absolute steady-clock deadline at which both the panel and the last
    // interaction have been quiet long enough and the anti-strobe interval has
    // elapsed. displayd's refresh worker uses this to pay ghost debt even when
    // the guest sends no frame at the quiet boundary.
    [[nodiscard]] std::optional<std::uint64_t>
    automatic_full_refresh_deadline() const noexcept;
    // Which threshold currently owes a cleanup: accumulated area, or the
    // many-small-updates backstop. Reported so the flash rate can be attributed
    // rather than guessed at.
    [[nodiscard]] FullRefreshCause pending_full_refresh_cause() const noexcept;

private:
    [[nodiscard]] FullRefreshCause debt_cause_including(
        std::span<const Rect> damage) const noexcept;

public:
    // Kept as a small compatibility/test helper for synchronous callers.
    void record_applied(const PolicyDecision& decision, std::span<const Rect> damage,
                        std::uint64_t timestamp_ns);
    void reset_after_resume();
    // Base override, set per foreground app by the E-Ink Center watcher.
    void set_override(PolicyOverride override_mode) noexcept { override_ = override_mode; }
    [[nodiscard]] PolicyOverride override_mode() const noexcept { return override_; }
    // Transient override, driven by the tap-hold-slide gesture; takes
    // precedence over the base override while active.
    void set_transient_override(PolicyOverride override_mode) noexcept {
        transient_override_ = override_mode;
    }
    void set_dynamic_config(const DynamicModeConfig& config) noexcept;

private:
    PolicyConfig config_;
    DynamicModeConfig dynamic_{};
    PolicyOverride override_{PolicyOverride::automatic};
    PolicyOverride transient_override_{PolicyOverride::automatic};
    std::uint64_t cumulative_changed_pixels_{};
    std::uint32_t presents_since_full_{};
    std::uint64_t last_interactive_ns_{};
    std::uint64_t last_full_refresh_ns_{};
    std::uint64_t last_present_ns_{};
    LargeAnimationDetector animation_detector_;
    bool force_full_{true};
    bool full_refresh_pending_{};
};

[[nodiscard]] const char* update_mode_name(UpdateMode mode) noexcept;
[[nodiscard]] const char* policy_override_name(PolicyOverride override_mode) noexcept;
[[nodiscard]] bool parse_policy_override(std::string_view name, PolicyOverride& out) noexcept;
// Pinned colour and all activity-driven clean variants deposit ordinary
// content with the same partial colour waveform. Moving within that family
// must not invalidate an otherwise identical canonical frame.
[[nodiscard]] bool override_transition_requires_repaint(
    PolicyOverride from, PolicyOverride to) noexcept;
// Whether the canonical differ baseline must be dropped on this edge. Pixel
// conditioning is panel-copy-only, so ordinary mono/colour transitions never
// mutate or invalidate the canonical RGB scene. Only entering Color #6 keeps
// its established first-frame complete-scan reset.
[[nodiscard]] bool override_transition_requires_reset(
    PolicyOverride from, PolicyOverride to) noexcept;
// Whether one owner-thread completion has physically applied a pending mode
// switch to every panel pixel. Monochrome-clean deliberately requires a
// luminance-only color_full cycle: a partial/UI waveform can redraw grey
// values without removing the colour pigment left by the preceding mode.
[[nodiscard]] bool mode_transition_completion_serves(
    PolicyOverride target, UpdateMode completed, bool monochrome_output,
    bool whole_panel) noexcept;
// Exact correctness tails must never inherit color_full: they repair only the
// differ-proven region and leave activity/manual de-ghosting to its own policy.
[[nodiscard]] UpdateMode exact_repair_mode(PolicyOverride transient_override,
                                           PolicyOverride base_override,
                                           bool content_has_color) noexcept;
// A genuine scroll has deliberately used mono-fast on the panel. Its one
// terminal pass restores colour pigment state (or high-quality monochrome)
// over the moved region. A session whose accumulated fast-waveform damage
// crosses the ghost-debt threshold may instead request the whole-panel
// color_full waveform; ordinary and short-motion repairs never do.
[[nodiscard]] UpdateMode motion_settle_mode(PolicyOverride transient_override,
                                            PolicyOverride base_override,
                                            bool content_has_color,
                                            bool full_refresh = false) noexcept;
// A colour app's ordinary loading/animation frames stay on the colour
// waveform. The sole mono-fast exception is a MotionMode frame backed by real
// drag evidence; its exact terminal pass restores the moved region afterward.
[[nodiscard]] PolicyDecision constrain_color_destination(
    PolicyDecision decision, bool color_destination,
    bool evidence_backed_motion) noexcept;
[[nodiscard]] bool motion_ghost_debt_requires_full_refresh(
    std::uint64_t accumulated_damage_pixels,
    std::uint64_t threshold_pixels,
    bool has_degraded_content) noexcept;
// A large scroll commonly moves only the application band, not the status and
// navigation bars. Measuring its debt against eight *whole* panels therefore
// misses the eighth real pass by exactly the strip area. Once a session covers
// a substantive fraction of the panel, normalize the threshold to the region
// actually driven; keep the whole-panel threshold for small local motion so a
// tiny list or dialog cannot earn frequent full flashes.
[[nodiscard]] std::uint64_t motion_ghost_debt_threshold_for_session(
    std::uint64_t panel_pixels,
    std::uint64_t session_pixels,
    std::uint64_t debt_percent,
    std::uint64_t minimum_session_percent = 75U) noexcept;
// How much mono-fast pigment the panel has been given since it was last
// cleaned. The panel's counter only ever increases, so the debt is that
// counter measured against the baseline of the last clean.
//
// The refresh the gate earns is what pays the debt, and paying it has to move
// the baseline forward. Leaving the baseline behind means the same pigment is
// still owed at the very next settle, so a producer that keeps earning settles
// earns a whole-panel refresh every time and flashes in a loop.
class MotionGhostDebtLedger {
public:
    void reset(std::uint64_t completed_fast_pixels) noexcept {
        baseline_ = completed_fast_pixels;
    }
    [[nodiscard]] std::uint64_t debt(std::uint64_t completed_fast_pixels) const noexcept {
        return completed_fast_pixels >= baseline_
                   ? completed_fast_pixels - baseline_
                   : completed_fast_pixels;
    }
    void paid(std::uint64_t completed_fast_pixels) noexcept {
        baseline_ = completed_fast_pixels;
    }
    [[nodiscard]] std::uint64_t baseline() const noexcept { return baseline_; }

private:
    std::uint64_t baseline_{};
};
// Resolve an ordinary deferred requalify from current content without
// downgrading a full refresh explicitly selected by the ghost-debt gate.
[[nodiscard]] UpdateMode settled_requalify_mode(
    UpdateMode requested, bool content_has_color,
    bool monochrome_destination = false) noexcept;

} // namespace rm::android
