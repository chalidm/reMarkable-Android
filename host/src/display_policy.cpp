// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/display_policy.hpp"

#include <algorithm>
#include <limits>

namespace rm::android {
namespace {
std::uint64_t changed_pixels(std::span<const Rect> damage) {
    std::uint64_t total = 0;
    for (const auto& rect : damage) {
        if (!rect.empty()) total += static_cast<std::uint64_t>(rect.width) * rect.height;
    }
    return total;
}

std::uint64_t saturating_add(std::uint64_t value, std::uint64_t increment) {
    if (increment > std::numeric_limits<std::uint64_t>::max() - value)
        return std::numeric_limits<std::uint64_t>::max();
    return value + increment;
}
}

const char* full_refresh_cause_name(FullRefreshCause cause) noexcept {
    switch (cause) {
        case FullRefreshCause::pixel_debt: return "pixel-debt";
        case FullRefreshCause::present_count: return "present-count";
        case FullRefreshCause::motion_debt: return "motion-debt";
        case FullRefreshCause::manual: return "manual";
        case FullRefreshCause::resume: return "resume";
        case FullRefreshCause::mode_change: return "mode-change";
        case FullRefreshCause::activity_debt: return "activity-debt";
        case FullRefreshCause::reader_debt: return "reader-debt";
        case FullRefreshCause::tap_count: return "tap-count";
        case FullRefreshCause::none: break;
    }
    return "unclassified";
}

const char* panel_cleanup_method_name(PanelCleanupMethod method) noexcept {
    switch (method) {
    case PanelCleanupMethod::none: return "none";
    case PanelCleanupMethod::color_full: return "color-full";
    case PanelCleanupMethod::ghost_bleach_now: return "ghost-bleach-now";
    case PanelCleanupMethod::ghost_bleach_then_color_full:
        return "ghost-bleach-then-color-full";
    }
    return "none";
}

FullGpuCleanupStage parse_full_gpu_cleanup_stage(const char* value) noexcept {
    // Unset, empty, and every unrecognized spelling resolve to the production
    // actuator. A diagnostic must be asked for by name; it can never be
    // arrived at by typo.
    if (value == nullptr || value[0] == '\0') return FullGpuCleanupStage::color_full_only;
    const std::string_view text{value};
    if (text == "bleach+color" || text == "ghost-bleach-then-color-full")
        return FullGpuCleanupStage::ghost_bleach_then_color_full;
    if (text == "bleach" || text == "ghost-bleach-now")
        return FullGpuCleanupStage::ghost_bleach_only;
    return FullGpuCleanupStage::color_full_only;
}

FullRefreshCause DisplayPolicy::debt_cause_including(
    std::span<const Rect> damage) const noexcept {
    // The threshold test that triggers a debt refresh counts the frame in
    // hand, so the attribution has to count it too; otherwise the frame that
    // tips the balance is reported as having no cause at all.
    const auto pixel_threshold = config_.full_refresh_changed_pixels;
    const auto present_threshold = config_.full_refresh_present_count;
    if (cumulative_changed_pixels_ + changed_pixels(damage) >= pixel_threshold)
        return FullRefreshCause::pixel_debt;
    if (presents_since_full_ >= present_threshold)
        return FullRefreshCause::present_count;
    return FullRefreshCause::none;
}

FullRefreshCause DisplayPolicy::pending_full_refresh_cause() const noexcept {
    // Area debt is reported first: when both are due it is the one that
    // describes visible pigment load.
    const auto pixel_threshold = config_.full_refresh_changed_pixels;
    const auto present_threshold = config_.full_refresh_present_count;
    if (cumulative_changed_pixels_ >= pixel_threshold)
        return FullRefreshCause::pixel_debt;
    if (presents_since_full_ >= present_threshold)
        return FullRefreshCause::present_count;
    return FullRefreshCause::none;
}

bool damage_is_status_bar_only(std::span<const Rect> damage,
                               std::uint32_t strip_height) noexcept {
    if (strip_height == 0 || damage.empty()) return false;
    for (const auto& rect : damage) {
        if (rect.empty() || rect.y < 0 ||
            static_cast<std::int64_t>(rect.y) + rect.height > strip_height)
            return false;
    }
    return true;
}

bool damage_touches_system_strips(std::span<const Rect> damage,
                                  std::int32_t content_top,
                                  std::int32_t content_bottom) noexcept {
    for (const auto& rect : damage) {
        if (rect.empty()) continue;
        if (rect.y < content_top || rect.y + rect.height > content_bottom)
            return true;
    }
    return false;
}

bool damage_declares_system_strips(std::span<const Rect> damage,
                                   std::int32_t content_top,
                                   std::int32_t content_bottom) noexcept {
    for (const auto& rect : damage) {
        if (rect.empty()) continue;
        if (rect.y + rect.height <= content_top || rect.y >= content_bottom)
            return true;
    }
    return false;
}

void clip_damage_to_content_band(std::vector<Rect>& damage,
                                 std::int32_t content_top,
                                 std::int32_t content_bottom) noexcept {
    if (content_bottom <= content_top) return;
    std::size_t kept = 0;
    for (auto& rect : damage) {
        const auto top = std::max(rect.y, content_top);
        const auto bottom = std::min(rect.y + rect.height, content_bottom);
        if (bottom <= top) continue;
        damage[kept++] = {rect.x, top, rect.width, bottom - top};
    }
    damage.resize(kept);
}

std::uint64_t damage_area_in_content_band(std::span<const Rect> damage,
                                          std::int32_t content_top,
                                          std::int32_t content_bottom) noexcept {
    if (content_bottom <= content_top) return 0;
    std::vector<Rect> content(damage.begin(), damage.end());
    clip_damage_to_content_band(content, content_top, content_bottom);
    return damage_area(normalize_damage(content));
}

bool damage_rearms_settled_full_refresh(
    std::span<const Rect> changed_damage,
    std::span<const Rect> producer_damage,
    std::int32_t content_top, std::int32_t content_bottom,
    std::uint64_t minimum_content_pixels) noexcept {
    if (changed_damage.empty() || content_bottom <= content_top)
        return false;
    // A precise producer strip declaration wins over tile-rounded differ
    // damage which happens to straddle the application/bar boundary.
    if (!producer_damage.empty() &&
        damage_area_in_content_band(
            producer_damage, content_top, content_bottom) == 0) {
        return false;
    }
    return damage_area_in_content_band(
               changed_damage, content_top, content_bottom) >=
           std::max<std::uint64_t>(1, minimum_content_pixels);
}

SystemBandDamage split_damage_at_system_bands(
    std::span<const Rect> damage, std::int32_t content_top,
    std::int32_t content_bottom) noexcept {
    SystemBandDamage result;
    content_top = std::clamp<std::int32_t>(content_top, 0, kDisplayHeight);
    content_bottom = std::clamp<std::int32_t>(content_bottom, content_top,
                                             kDisplayHeight);
    for (const auto& candidate : normalize_damage(damage)) {
        const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
        if (rect.empty()) continue;
        const auto bottom = rect.y + rect.height;
        if (rect.y < content_top) {
            const auto strip_bottom = std::min(bottom, content_top);
            if (strip_bottom > rect.y)
                result.strips.push_back(
                    {rect.x, rect.y, rect.width, strip_bottom - rect.y});
        }
        const auto app_top = std::max(rect.y, content_top);
        const auto app_bottom = std::min(bottom, content_bottom);
        if (app_bottom > app_top)
            result.content.push_back(
                {rect.x, app_top, rect.width, app_bottom - app_top});
        if (bottom > content_bottom) {
            const auto strip_top = std::max(rect.y, content_bottom);
            if (bottom > strip_top)
                result.strips.push_back(
                    {rect.x, strip_top, rect.width, bottom - strip_top});
        }
    }
    result.content = normalize_damage(result.content);
    result.strips = normalize_damage(result.strips);
    return result;
}

std::vector<Rect> reliable_system_strip_damage(
    std::span<const Rect> damage, std::int32_t content_top,
    std::int32_t content_bottom) noexcept {
    constexpr std::int32_t drive_cell = 8;
    constexpr std::int32_t drive_padding = 8;
    content_top = std::clamp<std::int32_t>(content_top, 0, kDisplayHeight);
    content_bottom = std::clamp<std::int32_t>(
        content_bottom, content_top, kDisplayHeight);

    const auto split = split_damage_at_system_bands(
        damage, content_top, content_bottom);
    std::vector<Rect> top;
    std::vector<Rect> bottom;
    for (const auto& rect : split.strips) {
        if (rect.y + rect.height <= content_top)
            top.push_back(rect);
        else if (rect.y >= content_bottom)
            bottom.push_back(rect);
    }

    const auto align_down = [](std::int32_t value) {
        return value / drive_cell * drive_cell;
    };
    const auto align_up = [](std::int32_t value) {
        return (value + drive_cell - 1) / drive_cell * drive_cell;
    };
    const auto prepare_band = [&](std::vector<Rect> regions,
                                  std::int32_t band_top,
                                  std::int32_t band_bottom) {
        std::vector<Rect> prepared;
        for (const auto& rect : coalesce_damage_for_submission(regions)) {
            const auto left = align_down(std::max<std::int32_t>(
                0, rect.x - drive_padding));
            const auto right = std::min<std::int32_t>(
                kDisplayWidth,
                align_up(std::min<std::int32_t>(
                    kDisplayWidth, rect.x + rect.width + drive_padding)));
            const auto top_edge = std::max<std::int32_t>(
                band_top,
                align_down(std::max<std::int32_t>(
                    band_top, rect.y - drive_padding)));
            const auto bottom_edge = std::min<std::int32_t>(
                band_bottom,
                align_up(std::min<std::int32_t>(
                    band_bottom, rect.y + rect.height + drive_padding)));
            if (right > left && bottom_edge > top_edge)
                prepared.push_back(
                    {left, top_edge, right - left, bottom_edge - top_edge});
        }
        return normalize_damage(prepared);
    };

    auto result = prepare_band(std::move(top), 0, content_top);
    auto bottom_result = prepare_band(
        std::move(bottom), content_bottom, kDisplayHeight);
    result.insert(result.end(), bottom_result.begin(), bottom_result.end());
    return result;
}

DisplayPolicy::DisplayPolicy(PolicyConfig config) : config_(config) {}

PolicyDecision large_animation_probe_decision(
    bool visible_change, std::uint64_t quiet_interval_ns) noexcept {
    if (visible_change) {
        return {UpdateMode::color_full, true, quiet_interval_ns, false,
                FullRefreshCause::motion_debt};
    }
    return {UpdateMode::color_full, false, 0, false,
            FullRefreshCause::motion_debt};
}

bool large_animation_evidence_is_substantive(
    std::uint64_t rgb_changed_pixels, std::uint64_t panel_pixels,
    double area_fraction) noexcept {
    return panel_pixels != 0 && rgb_changed_pixels != 0 &&
        rgb_changed_pixels >=
            static_cast<std::uint64_t>(area_fraction * panel_pixels);
}

LargeAnimationObservation LargeAnimationDetector::observe(
    bool enabled, bool established_evidence,
    std::uint64_t changed, std::uint64_t panel_pixels,
    double area_fraction, std::uint64_t timestamp_ns,
    std::uint64_t detection_window_ns,
    std::uint64_t quiet_interval_ns) noexcept {
    if (!enabled) {
        reset();
        return {};
    }

    if (active_ && timestamp_ns >= last_large_frame_ns_ &&
        timestamp_ns - last_large_frame_ns_ >= quiet_interval_ns) {
        active_ = false;
        candidate_ns_ = 0;
    } else if (!active_ && candidate_ns_ != 0 &&
               timestamp_ns >= candidate_ns_ &&
               timestamp_ns - candidate_ns_ > detection_window_ns) {
        candidate_ns_ = 0;
    }

    const bool large = large_animation_evidence_is_substantive(
        changed, panel_pixels, area_fraction);
    const bool was_active = active_;
    if (established_evidence) {
        active_ = true;
        candidate_ns_ = timestamp_ns;
        last_large_frame_ns_ = timestamp_ns;
    } else if (large) {
        // A second, distinct frame establishes cadence. Re-observing the same
        // frame at two pipeline stages must not turn a lone repaint into an
        // animation.
        if (candidate_ns_ != 0 && timestamp_ns > candidate_ns_ &&
            timestamp_ns - candidate_ns_ <= detection_window_ns)
            active_ = true;
        candidate_ns_ = timestamp_ns;
        last_large_frame_ns_ = timestamp_ns;
    }
    return {active_, active_ && !was_active};
}

void LargeAnimationDetector::reset() noexcept {
    candidate_ns_ = 0;
    last_large_frame_ns_ = 0;
    active_ = false;
}

PolicyDecision DisplayPolicy::decide(std::uint32_t hints,
                                     std::span<const Rect> damage,
                                     std::uint64_t timestamp_ns,
                                     bool established_animation) {
    const bool explicitly_full = (hints & hint_force_full) != 0;
    if ((force_full_ || explicitly_full) && !full_refresh_pending_)
        return {UpdateMode::color_full, false, 0, false,
                force_full_ ? FullRefreshCause::resume : FullRefreshCause::manual};
    // A user override pins the waveform class outright. The transient gesture
    // override wins over the per-app base override. Explicit full refreshes
    // above stay available to clear ghosting, and record_applied keeps its
    // bookkeeping so returning to automatic behaves sanely.
    const PolicyOverride effective_override =
        is_complete_scan_override(override_)
            ? override_
            : transient_override_ != PolicyOverride::automatic
                ? transient_override_ : override_;
    // Shared by colour overrides and the automatic path: a repaint that
    // touches little of the panel and follows hard on the last one is content
    // churning, not the user reading a new page.
    const auto panel_pixels = static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight;
    const bool small_update = changed_pixels(damage) <=
        static_cast<std::uint64_t>(config_.small_update_area_fraction * panel_pixels);
    // Classified by displayd from the producer's damage; see
    // hint_status_bar_only. Deriving it here from `damage` would be wrong,
    // because that has already been rounded up to whole tiles.
    const bool status_bar_only = config_.status_bar_height_pixels != 0 &&
                                 (hints & hint_status_bar_only) != 0;
    const bool monochrome_status_bar = status_bar_only && (hints & hint_color) == 0;
    const bool rapid_update = last_present_ns_ != 0 && timestamp_ns >= last_present_ns_ &&
                              timestamp_ns - last_present_ns_ < config_.small_update_window_ns;
    const bool interactive = (hints & (hint_interactive | hint_animation | hint_ink)) != 0;
    if (interactive) last_interactive_ns_ = timestamp_ns;

    const bool threshold_full = cumulative_changed_pixels_ + changed_pixels(damage) >=
                                    config_.full_refresh_changed_pixels ||
                                presents_since_full_ >= config_.full_refresh_present_count;
    const auto elapsed = timestamp_ns > last_interactive_ns_
                             ? timestamp_ns - last_interactive_ns_ : 0;
    const bool idle_for_full = !interactive &&
        (last_interactive_ns_ == 0 || elapsed >= config_.full_refresh_idle_ns);
    const auto since_full = timestamp_ns > last_full_refresh_ns_
                                ? timestamp_ns - last_full_refresh_ns_ : 0;
    const auto minimum_interval = dynamic_.auto_full_refresh_interval_ns != 0
                                      ? dynamic_.auto_full_refresh_interval_ns
                                      : config_.minimum_full_refresh_interval_ns;
    const bool full_interval_elapsed = last_full_refresh_ns_ == 0 ||
                                       since_full >= minimum_interval;
    const bool debt_full_due = !status_bar_only && !full_refresh_pending_ &&
        dynamic_.auto_full_refresh_enabled && threshold_full && idle_for_full &&
        full_interval_elapsed;

    // Animation detection is a user-selected transient policy, not a fallback
    // for automatic mode.  Run it before the per-app override returns so it
    // can accelerate a large colour animation while preserving that app's
    // selected waveform for the one settled requalification.  Running it
    // after the override would let every selectable mode return first, and
    // colour would never set defer_for_settle: the setting would be a no-op
    // for exactly the image-heavy applications it targets.
    if (dynamic_.animation_detect_enabled) {
        const auto panel = static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight;
        const auto animation = animation_detector_.observe(
            true, established_animation, changed_pixels(damage), panel,
            dynamic_.animation_area_fraction, timestamp_ns,
            config_.animation_detection_window_ns,
            config_.animation_quiet_interval_ns);
        if (animation.active) {
            UpdateMode settled_mode{UpdateMode::mono_quality};
            switch (effective_override) {
            case PolicyOverride::mono_fast:
                // The selected mode is already the requested transient mode;
                // there is no slower state to restore after quiet.
                return {UpdateMode::mono_fast, false, 0};
            case PolicyOverride::mono_quality:
                settled_mode = UpdateMode::mono_quality;
                break;
            case PolicyOverride::color:
                settled_mode = UpdateMode::color;
                break;
            case PolicyOverride::color_full_gpu_ghost:
                settled_mode = UpdateMode::color_full;
                break;
            case PolicyOverride::automatic:
                settled_mode = (hints & hint_color) != 0 ? UpdateMode::color
                                                         : UpdateMode::mono_quality;
                break;
            }
            last_interactive_ns_ = timestamp_ns;
            return {settled_mode, true, config_.animation_quiet_interval_ns};
        }
    }

    switch (effective_override) {
    case PolicyOverride::automatic: break;
    case PolicyOverride::mono_fast: return {UpdateMode::mono_fast, false, 0};
    case PolicyOverride::mono_quality: return {UpdateMode::mono_quality, false, 0};
    case PolicyOverride::color:
        // Pinned colour selects the ordinary content waveform, not immunity
        // from de-ghosting. It therefore shares the automatic policy's debt
        // threshold while the two explicitly monochrome modes stay pinned.
        if (debt_full_due)
            return {UpdateMode::color_full, false, 0, true,
                    debt_cause_including(damage)};
        // The collapsed bar is deliberately pure black/white. Do not wake the
        // Gallery-3 colour engine for a clock, battery or radio glyph after a
        // complete refresh: that tiny follow-up was the operation which pulled
        // the freshly completed colour state darker. A genuinely coloured
        // status tile still carries hint_color and stays on the colour path.
        if (monochrome_status_bar)
            return {UpdateMode::mono_quality, false, 0};
        return {UpdateMode::color, false, 0};
    case PolicyOverride::color_full_gpu_ghost:
        // Color clean uses a whole-panel pigment cycle for material scenes.
        // displayd owns the two safe exceptions because only it has the facts:
        // loading stages come from the foreground ledger, while a bounded
        // clock/battery/caret update comes from the exact complete RGB scan's
        // exact changed-pixel regions. Policy remains conservative in isolation.
        return {UpdateMode::color_full, false, 0, false};
    }
    if (interactive) {
        const auto settled_mode = (hints & hint_color) != 0 ? UpdateMode::color
                                                            : UpdateMode::mono_quality;
        return {settled_mode, settled_mode != UpdateMode::color,
                settled_mode == UpdateMode::color ? 0
                                                  : config_.settle_interval_ns};
    }
    // The user can lengthen or switch off the automatic de-ghosting refresh;
    // an explicit request (hint_force_full / reset_after_resume) still wins
    // above, so a manual refresh is always available.
    if (debt_full_due) return {UpdateMode::color_full, false, 0, true};
    const bool settling = last_interactive_ns_ != 0 && elapsed < config_.settle_interval_ns;
    const auto delay = settling ? config_.settle_interval_ns - elapsed : 0;
    const auto settled_mode = (hints & hint_color) != 0 ? UpdateMode::color
                                                        : UpdateMode::mono_quality;
    if (settled_mode == UpdateMode::color)
        return {UpdateMode::color, false, 0};
    // Small repaint arriving on the heels of the previous present: a blinking
    // cursor, a scan list refreshing once a second. Driving each with the
    // quality waveform flashes the region at the repaint rate; take the
    // flash-free fast waveform now and let the settle requalify restore
    // crispness (and colour) when the churn pauses.
    if (small_update && rapid_update) return {settled_mode, true, config_.settle_interval_ns};
    return {settled_mode, settling, delay};
}

void DisplayPolicy::record_completed(UpdateMode mode, std::uint64_t pixels,
                                     std::uint64_t timestamp_ns) {
    last_present_ns_ = timestamp_ns;
    if (mode == UpdateMode::color_full) {
        cumulative_changed_pixels_ = 0;
        presents_since_full_ = 0;
        last_full_refresh_ns_ = timestamp_ns;
        force_full_ = false;
        full_refresh_pending_ = false;
        return;
    }
    cumulative_changed_pixels_ += pixels;
    ++presents_since_full_;
}

std::optional<std::uint64_t>
DisplayPolicy::automatic_full_refresh_deadline() const noexcept {
    const auto effective_override = is_complete_scan_override(override_)
        ? override_
        : transient_override_ != PolicyOverride::automatic
            ? transient_override_ : override_;
    if (effective_override != PolicyOverride::automatic &&
        effective_override != PolicyOverride::color)
        return std::nullopt;
    if (!dynamic_.auto_full_refresh_enabled || full_refresh_pending_)
        return std::nullopt;
    const auto pixel_threshold = config_.full_refresh_changed_pixels;
    const auto present_threshold = config_.full_refresh_present_count;
    if (cumulative_changed_pixels_ < pixel_threshold &&
        presents_since_full_ < present_threshold)
        return std::nullopt;

    // The E-Ink Center's configurable interval belongs to automatic and
    // flicker-reduced.
    const auto minimum_interval = dynamic_.auto_full_refresh_interval_ns != 0
        ? dynamic_.auto_full_refresh_interval_ns
        : config_.minimum_full_refresh_interval_ns;
    const auto idle_interval = config_.full_refresh_idle_ns;
    std::uint64_t deadline = 0;
    if (last_full_refresh_ns_ != 0)
        deadline = std::max(deadline,
                            saturating_add(last_full_refresh_ns_, minimum_interval));
    if (last_interactive_ns_ != 0)
        deadline = std::max(deadline,
                            saturating_add(last_interactive_ns_, idle_interval));
    // Non-interactive page-load frames can still arrive in a burst. Waiting
    // from the most recent *completed* panel update prevents a cleanup from
    // interrupting that burst merely because no touch hint was attached.
    if (last_present_ns_ != 0)
        deadline = std::max(deadline,
                            saturating_add(last_present_ns_, idle_interval));
    return deadline;
}

void DisplayPolicy::record_applied(const PolicyDecision& decision, std::span<const Rect> damage,
                                   std::uint64_t timestamp_ns) {
    if (decision.defer_for_settle) return;
    if (decision.mode == UpdateMode::color_full) mark_full_refresh_pending();
    record_completed(decision.mode, changed_pixels(damage), timestamp_ns);
}

void DisplayPolicy::reset_after_resume() {
    force_full_ = true;
    full_refresh_pending_ = false;
}

void DisplayPolicy::set_dynamic_config(const DynamicModeConfig& config) noexcept {
    dynamic_ = config;
    if (config.full_refresh_changed_pixels)
        config_.full_refresh_changed_pixels = *config.full_refresh_changed_pixels;
    if (config.full_refresh_present_count)
        config_.full_refresh_present_count = *config.full_refresh_present_count;
    if (config.settle_interval_ns) config_.settle_interval_ns = *config.settle_interval_ns;
    if (config.full_refresh_idle_ns) config_.full_refresh_idle_ns = *config.full_refresh_idle_ns;
    if (config.animation_detection_window_ns)
        config_.animation_detection_window_ns = *config.animation_detection_window_ns;
    if (config.animation_quiet_interval_ns)
        config_.animation_quiet_interval_ns = *config.animation_quiet_interval_ns;
    if (config.small_update_area_fraction)
        config_.small_update_area_fraction = *config.small_update_area_fraction;
    if (config.small_update_window_ns)
        config_.small_update_window_ns = *config.small_update_window_ns;
    if (config.override_full_refresh_interval_ns)
        config_.override_full_refresh_interval_ns = *config.override_full_refresh_interval_ns;
    if (!dynamic_.animation_detect_enabled) {
        animation_detector_.reset();
    }
}

const char* update_mode_name(UpdateMode mode) noexcept {
    switch (mode) {
    case UpdateMode::mono_fast: return "mono-fast";
    case UpdateMode::mono_quality: return "mono-quality";
    case UpdateMode::ui_preserve_color: return "ui-preserve-color";
    case UpdateMode::system_ui_preserve_color:
        return "system-ui-preserve-color";
    case UpdateMode::color: return "color";
    case UpdateMode::color_full: return "color-full";
    }
    return "unknown";
}

const char* policy_override_name(PolicyOverride override_mode) noexcept {
    switch (override_mode) {
    case PolicyOverride::automatic: return "auto";
    case PolicyOverride::mono_fast: return "mono_fast";
    case PolicyOverride::mono_quality: return "mono_quality";
    case PolicyOverride::color: return "color";
    case PolicyOverride::color_full_gpu_ghost: return "color_full_gpu_ghost";
    }
    return "auto";
}

bool parse_policy_override(std::string_view name, PolicyOverride& out) noexcept {
    if (name == "auto" || name == "automatic") { out = PolicyOverride::automatic; return true; }
    if (name == "mono_fast") { out = PolicyOverride::mono_fast; return true; }
    if (name == "mono_quality") { out = PolicyOverride::mono_quality; return true; }
    if (name == "color") { out = PolicyOverride::color; return true; }
    // Migrate legacy saved mode names to the flicker-reduced default rather
    // than failing the whole policy signal.
    if (name == "color_full" || name == "color_full_multi" ||
        name == "color_full_cpu" || name == "color_full_gpu" ||
        name == "color_full_ghost") {
        out = PolicyOverride::color;
        return true;
    }
    if (name == "color_full_gpu_ghost") {
        out = PolicyOverride::color_full_gpu_ghost;
        return true;
    }
    return false;
}

bool override_transition_requires_repaint(PolicyOverride from,
                                          PolicyOverride to) noexcept {
    if (from == to) return false;
    if (is_complete_scan_override(from) ||
        is_complete_scan_override(to))
        return true;
    return !(is_color_override(from) && is_color_override(to));
}

bool override_transition_requires_reset(PolicyOverride from,
                                        PolicyOverride to) noexcept {
    if (from == to) return false;
    return is_complete_scan_override(to);
}

bool mode_transition_completion_serves(PolicyOverride target,
                                       UpdateMode completed,
                                       bool monochrome_output,
                                       bool whole_panel) noexcept {
    if (!whole_panel) return false;
    switch (target) {
    case PolicyOverride::mono_quality:
        return monochrome_output && completed == UpdateMode::color_full;
    case PolicyOverride::mono_fast:
        return monochrome_output &&
            (completed == UpdateMode::mono_fast ||
             completed == UpdateMode::color_full);
    case PolicyOverride::color:
        return !monochrome_output &&
            (completed == UpdateMode::color ||
             completed == UpdateMode::color_full);
    case PolicyOverride::color_full_gpu_ghost:
        return !monochrome_output && completed == UpdateMode::color_full;
    case PolicyOverride::automatic:
        return false;
    }
    return false;
}

UpdateMode exact_repair_mode(PolicyOverride transient_override,
                             PolicyOverride base_override,
                             bool content_has_color) noexcept {
    const auto selected = is_complete_scan_override(base_override)
        ? base_override
        : transient_override != PolicyOverride::automatic
            ? transient_override : base_override;
    switch (selected) {
    case PolicyOverride::mono_fast: return UpdateMode::mono_fast;
    case PolicyOverride::mono_quality: return UpdateMode::mono_quality;
    case PolicyOverride::color: return UpdateMode::color;
    case PolicyOverride::color_full_gpu_ghost: return UpdateMode::color_full;
    case PolicyOverride::automatic:
        return content_has_color ? UpdateMode::color : UpdateMode::mono_quality;
    }
    return UpdateMode::mono_quality;
}

UpdateMode motion_settle_mode(PolicyOverride transient_override,
                              PolicyOverride base_override,
                              bool content_has_color,
                              bool full_refresh) noexcept {
    if (full_refresh) return UpdateMode::color_full;
    const auto selected = is_complete_scan_override(base_override)
        ? base_override
        : transient_override != PolicyOverride::automatic
            ? transient_override : base_override;
    switch (selected) {
    case PolicyOverride::mono_fast:
    case PolicyOverride::mono_quality:
        return UpdateMode::mono_quality;
    case PolicyOverride::color:
        return UpdateMode::color;
    // Color #6 deliberately pays the whole-panel clean at the end of a
    // gesture. The fast waveform that carried the drag is exactly what
    // leaves pigment behind, and cleaning it is what keeps this mode free of
    // the residue every other colour mode accumulates while scrolling.
    case PolicyOverride::color_full_gpu_ghost:
        return UpdateMode::color_full;
    case PolicyOverride::automatic:
        // Motion already accumulated the exact region which was flattened by
        // mono-fast.  Repaint that region with the colour waveform; selecting
        // color_full here discards the damage bound in QuillBackend and turns
        // every scroll into a whole-panel, non-preemptible flash.
        return content_has_color ? UpdateMode::color : UpdateMode::mono_quality;
    }
    return UpdateMode::mono_quality;
}

PolicyDecision constrain_color_destination(PolicyDecision decision,
                                           bool color_destination,
                                           bool evidence_backed_motion) noexcept {
    if (!color_destination) return decision;
    // A deferred decision is the large-animation classifier's explicit
    // mono-fast deposit plus a colour/quality settle.  Treat that classification
    // as evidence in its own right; clearing the defer bit here would keep
    // the E-Ink Center toggle from ever affecting colour applications.
    if (decision.defer_for_settle) return decision;
    if (decision.mode == UpdateMode::mono_fast && !evidence_backed_motion)
        return {UpdateMode::color, false, 0, false};
    if (decision.mode == UpdateMode::color ||
        decision.mode == UpdateMode::color_full) {
        decision.defer_for_settle = false;
        decision.settle_delay_ns = 0;
    }
    return decision;
}

bool motion_ghost_debt_requires_full_refresh(
    std::uint64_t accumulated_damage_pixels,
    std::uint64_t threshold_pixels,
    bool has_degraded_content) noexcept {
    return has_degraded_content && threshold_pixels != 0 &&
           accumulated_damage_pixels >= threshold_pixels;
}

std::uint64_t motion_ghost_debt_threshold_for_session(
    std::uint64_t panel_pixels,
    std::uint64_t session_pixels,
    std::uint64_t debt_percent,
    std::uint64_t minimum_session_percent) noexcept {
    if (panel_pixels == 0 || debt_percent == 0) return 0;
    const auto scaled = [](std::uint64_t pixels, std::uint64_t percent) noexcept {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        if (pixels != 0 && percent > maximum / pixels) return maximum;
        return pixels * percent / 100U;
    };
    const auto panel_threshold = scaled(panel_pixels, debt_percent);
    if (minimum_session_percent > 100U ||
        scaled(panel_pixels, minimum_session_percent) > session_pixels)
        return panel_threshold;
    return std::min(panel_threshold, scaled(session_pixels, debt_percent));
}

UpdateMode settled_requalify_mode(UpdateMode requested,
                                  bool content_has_color,
                                  bool monochrome_destination) noexcept {
    if (requested == UpdateMode::color_full) return requested;
    // TileDiffer deliberately retains the original RGB scene so switching
    // back to colour can restore it. That colour classification must not be
    // allowed to override an explicitly monochrome destination during a
    // delayed animation/motion tail. This was the page-turn leak: the fast
    // frame was grey, then the timer re-presented the same region in colour.
    if (monochrome_destination) {
        return requested == UpdateMode::mono_fast
            ? UpdateMode::mono_fast : UpdateMode::mono_quality;
    }
    if (content_has_color) return UpdateMode::color;
    return requested == UpdateMode::color ? UpdateMode::mono_quality : requested;
}
} // namespace rm::android
