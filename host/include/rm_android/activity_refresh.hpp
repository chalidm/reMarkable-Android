// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/display_policy.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

namespace rm::android {

// The first line remains the legacy display-mode wire value. androidd stamps
// each anonymous generation from the host steady clock before it writes the
// policy file, so the value both distinguishes edges and preserves their true
// ordering when displayd is temporarily occupied receiving a large frame. No
// package or component identity crosses the host boundary.
struct ForegroundPolicySignal {
    PolicyOverride mode{PolicyOverride::automatic};
    std::uint64_t activity_generation{};
    // Distinguishes a modern, explicit "no activity edge" (generation zero)
    // from the legacy one-line mode file.  Picker-only policy changes must not
    // impersonate a newly foreground application.
    bool has_activity_generation{};
    bool cold_start{};
    std::uint64_t component_generation{};
    bool has_component_generation{};
    // TaskMovedToFront arrives before the authoritative top-task snapshot on
    // some applications. This anonymous edge invalidates an older app's
    // endpoint without guessing which package will ultimately own the frame.
    std::uint64_t transition_generation{};
    bool has_transition_generation{};
    // Per-profile reader cleanup cadence. Zero disables page counting. Kept
    // beside the anonymous lifecycle signal so a mode and its reader policy
    // become one atomic host observation without exposing app identity.
    std::uint32_t reader_pages{};
    bool has_reader_pages{};
};

// A modern androidd generation is already a timestamp in displayd's steady
// clock domain. Use it as the ownership edge instead of the later time at
// which displayd happened to drain SIGUSR2. This matters when a complete scene
// is being copied from HWC: the copy can occupy the event loop long enough for
// the scene to be admitted before the already-published foreground signal is
// parsed. Clamp future or synthetic generations to the observation time so a
// malformed/legacy writer cannot strand all subsequent content.
[[nodiscard]] inline constexpr std::uint64_t foreground_signal_edge_ns(
    std::uint64_t generation_ns, std::uint64_t observed_ns) noexcept {
    return generation_ns != 0 && generation_ns < observed_ns
        ? generation_ns : observed_ns;
}

// TaskMovedToFront normally precedes the authoritative foreground snapshot.
// Color #6 uses this small, bounded window to show those intervening scenes
// without paying its full pigment cycle for each one. It is deliberately
// independent of ActivityRefreshLedger: the old activity may already have
// been canceled, and the incoming activity is not known yet. A zero duration
// is the runtime rollback switch and leaves the established waveform policy
// untouched.
class TransitionDepositWindow {
public:
    [[nodiscard]] bool begin(std::uint64_t generation,
                             std::uint64_t edge_ns,
                             std::uint64_t duration_ns) noexcept {
        if (generation == 0 || duration_ns == 0) {
            clear();
            return false;
        }
        generation_ = generation;
        edge_ns_ = edge_ns;
        const auto room = std::numeric_limits<std::uint64_t>::max() - edge_ns;
        deadline_ns_ = edge_ns + std::min(duration_ns, room);
        return deadline_ns_ > edge_ns_;
    }

    void clear() noexcept {
        generation_ = 0;
        edge_ns_ = 0;
        deadline_ns_ = 0;
    }

    [[nodiscard]] bool active(std::uint64_t now_ns) const noexcept {
        return generation_ != 0 && now_ns >= edge_ns_ && now_ns < deadline_ns_;
    }

    [[nodiscard]] std::uint64_t generation() const noexcept {
        return generation_;
    }
    [[nodiscard]] std::uint64_t deadline_ns() const noexcept {
        return deadline_ns_;
    }

private:
    std::uint64_t generation_{};
    std::uint64_t edge_ns_{};
    std::uint64_t deadline_ns_{};
};


[[nodiscard]] inline std::string serialize_foreground_policy_signal(
    PolicyOverride mode, std::uint64_t activity_generation,
    bool cold_start = false, std::uint64_t component_generation = 0,
    std::uint64_t transition_generation = 0,
    std::uint32_t reader_pages = 0) {
    return std::string(policy_override_name(mode)) + "\nactivity_generation=" +
           std::to_string(activity_generation) + "\ncold_start=" +
           (cold_start ? "1\n" : "0\n") + "component_generation=" +
           std::to_string(component_generation) + "\ntransition_generation=" +
           std::to_string(transition_generation) + "\nreader_pages=" +
           std::to_string(reader_pages) + "\n";
}

[[nodiscard]] inline bool parse_foreground_policy_signal(
    std::string_view text, ForegroundPolicySignal& signal) noexcept {
    const auto first_end = text.find('\n');
    auto mode_text = text.substr(0, first_end);
    if (!mode_text.empty() && mode_text.back() == '\r') mode_text.remove_suffix(1);
    if (!parse_policy_override(mode_text, signal.mode)) return false;
    signal.activity_generation = 0;
    signal.has_activity_generation = false;
    signal.cold_start = false;
    signal.component_generation = 0;
    signal.has_component_generation = false;
    signal.transition_generation = 0;
    signal.has_transition_generation = false;
    signal.reader_pages = 0;
    signal.has_reader_pages = false;
    if (first_end == std::string_view::npos) return true;

    constexpr std::string_view generation_prefix{"activity_generation="};
    constexpr std::string_view cold_prefix{"cold_start="};
    constexpr std::string_view component_prefix{"component_generation="};
    constexpr std::string_view transition_prefix{"transition_generation="};
    constexpr std::string_view reader_pages_prefix{"reader_pages="};
    auto remaining = text.substr(first_end + 1);
    while (!remaining.empty()) {
        const auto line_end = remaining.find('\n');
        auto line = remaining.substr(0, line_end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.starts_with(generation_prefix)) {
            const auto number = line.substr(generation_prefix.size());
            std::uint64_t parsed = 0;
            const auto result = std::from_chars(number.data(),
                                                number.data() + number.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == number.data() + number.size()) {
                signal.activity_generation = parsed;
                signal.has_activity_generation = true;
            }
        } else if (line.starts_with(cold_prefix)) {
            const auto value = line.substr(cold_prefix.size());
            signal.cold_start = value == "1";
        } else if (line.starts_with(component_prefix)) {
            const auto number = line.substr(component_prefix.size());
            std::uint64_t parsed = 0;
            const auto result = std::from_chars(number.data(),
                                                number.data() + number.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == number.data() + number.size()) {
                signal.component_generation = parsed;
                signal.has_component_generation = true;
            }
        } else if (line.starts_with(transition_prefix)) {
            const auto number = line.substr(transition_prefix.size());
            std::uint64_t parsed = 0;
            const auto result = std::from_chars(number.data(),
                                                number.data() + number.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == number.data() + number.size()) {
                signal.transition_generation = parsed;
                signal.has_transition_generation = true;
            }
        } else if (line.starts_with(reader_pages_prefix)) {
            const auto number = line.substr(reader_pages_prefix.size());
            std::uint32_t parsed = 0;
            const auto result = std::from_chars(number.data(),
                                                number.data() + number.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == number.data() + number.size() &&
                parsed <= 20U) {
                signal.reader_pages = parsed;
                signal.has_reader_pages = true;
            }
        }
        if (line_end == std::string_view::npos) break;
        remaining.remove_prefix(line_end + 1);
    }
    return true;
}

struct ActivityRefreshConfig {
    // A launch skeleton or isolated icon is real activity, but cleaning it
    // before the application's main surface arrives creates an avoidable
    // intermediate full-panel flash. Require a substantive first transaction;
    // the trailing-quiet and exact-composition gates still decide its endpoint,
    // and elapsed time alone can never create a refresh.
    std::uint64_t initial_changed_pixels{
        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * 75U / 100U};
    // Once the launch clean has completed, ordinary reading/page activity can
    // earn later cleans at the normal one-panel physical-debt threshold.
    std::uint64_t repeat_changed_pixels{
        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight};
    // This is only a trailing stability proof after qualifying damage. It is
    // not a launch duration or periodic refresh cadence.
    std::uint64_t quiet_ns{600'000'000ULL};
    // A retained process has already built its library surface, so one
    // substantive redraw is a trustworthy warm endpoint. A new process is
    // different: applications can paint a ready-looking shell, replace it
    // with loaded content, then attach a terminal renderer. Requiring three
    // separately observed substantive transactions coalesces those cold stages
    // into one clean. This is generic screen evidence, not an application
    // rule.
    std::uint32_t cold_initial_substantive_presents{3};
};


class ActivityRefreshLedger {
public:
    explicit ActivityRefreshLedger(ActivityRefreshConfig config = {}) noexcept
        : config_(config), initial_changed_pixels_(config.initial_changed_pixels),
          repeat_changed_pixels_(config.repeat_changed_pixels) {}

    // after_enqueue_ns is the ownership boundary on displayd's steady clock:
    // normally the foreground edge, or its earlier TaskMovedToFront edge when
    // a delayed authoritative signal imports completed transition evidence.
    // Frames admitted before that boundary must not pay or manufacture debt
    // for the newly foreground app. Unlike guest sequence numbers, this
    // remains monotonic across HWC reconnects.
    void begin(std::uint64_t generation,
               std::uint64_t after_enqueue_ns = 0,
               bool cold_start = false,
               std::uint64_t initial_changed_pixels = 0,
               std::uint64_t repeat_changed_pixels = 0) noexcept {
        active_ = true;
        generation_ = generation;
        after_enqueue_ns_ = after_enqueue_ns;
        cold_start_ = cold_start;
        initial_changed_pixels_ = initial_changed_pixels != 0
            ? initial_changed_pixels : config_.initial_changed_pixels;
        repeat_changed_pixels_ = repeat_changed_pixels != 0
            ? repeat_changed_pixels : config_.repeat_changed_pixels;
        changed_pixels_ = 0;
        substantive_presents_ = 0;
        presents_ = 0;
        last_content_ns_ = 0;
        cleans_ = 0;
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        clear_post_clean_debt();
        waiting_for_interaction_ = false;
        awaiting_transition_ = false;
    }

    void cancel() noexcept {
        active_ = false;
        generation_ = 0;
        after_enqueue_ns_ = 0;
        cold_start_ = false;
        initial_changed_pixels_ = config_.initial_changed_pixels;
        repeat_changed_pixels_ = config_.repeat_changed_pixels;
        changed_pixels_ = 0;
        substantive_presents_ = 0;
        presents_ = 0;
        last_content_ns_ = 0;
        cleans_ = 0;
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        clear_post_clean_debt();
        waiting_for_interaction_ = false;
        awaiting_transition_ = false;
    }

    void observe_content(std::uint64_t changed_pixels,
                        std::uint64_t observed_ns,
                        std::uint64_t admitted_ns =
                            std::numeric_limits<std::uint64_t>::max()) noexcept {
        if (!active_ || admitted_ns <= after_enqueue_ns_ || changed_pixels == 0)
            return;
        // Work admitted after a completed clean remains real pigment debt, but
        // it is dormant until a later semantic component interaction. A raw
        // near-full frame must never manufacture a second launch flash.
        if (waiting_for_interaction_) {
            add_debt(changed_pixels, observed_ns, changed_pixels_,
                     substantive_presents_, presents_, last_content_ns_);
            return;
        }
        if (pending_ && admitted_ns > pending_clean_boundary_ns_) {
            add_debt(changed_pixels, observed_ns, post_clean_changed_pixels_,
                     post_clean_substantive_presents_, post_clean_presents_,
                     post_clean_last_content_ns_);
            return;
        }
        add_debt(changed_pixels, observed_ns, changed_pixels_,
                 substantive_presents_, presents_, last_content_ns_);
    }

    // Any completed whole-panel refresh pays every activity pixel submitted
    // before it. Content completed afterwards starts a fresh debt balance.
    void record_clean(std::uint64_t,
                      std::uint64_t enqueued_ns =
                          std::numeric_limits<std::uint64_t>::max()) noexcept {
        if (!active_ || enqueued_ns <= after_enqueue_ns_) return;
        clear_current_debt();
        if (cleans_ != std::numeric_limits<std::uint32_t>::max()) ++cleans_;
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        waiting_for_interaction_ = true;
        awaiting_transition_ = false;
        // A newer frame queued behind the full refresh will reach glass after
        // it, so retain that debt. The waiting gate prevents it from flashing
        // until a real later component interaction rearms the ledger.
        merge_post_clean_debt();
    }

    // Background loading after the launch clean is not a new user-visible
    // activity boundary and cannot earn repeated flashes. A caller may rearm
    // only after it has classified a semantic interaction; displayd does not
    // call this for raw taps because transient in-Activity overlays are not
    // launch boundaries. Timestamps keep older in-flight frames from paying it.
    [[nodiscard]] bool rearm_after_interaction(
        std::uint64_t after_enqueue_ns,
        std::uint64_t generation = 0) noexcept {
        if (!active_ || !waiting_for_interaction_) return false;
        if (generation != 0) generation_ = generation;
        after_enqueue_ns_ = std::max(after_enqueue_ns_, after_enqueue_ns);
        // Preserve post-clean physical debt accumulated while dormant. The
        // new edge still requires one freshly admitted content frame before it
        // may settle, so an old quiet timestamp cannot trigger work.
        last_content_ns_ = 0;
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        clear_post_clean_debt();
        waiting_for_interaction_ = false;
        awaiting_transition_ = false;
        return true;
    }

    // TaskMovedToFront is earlier than the guest's authoritative top-task
    // query. Freeze the old endpoint immediately, while retaining its physical
    // pigment debt in case the later signal proves to be a same-process
    // component continuation. Screen changes alone cannot release this gate.
    [[nodiscard]] bool suspend_for_transition(
        std::uint64_t after_enqueue_ns) noexcept {
        if (!active_) return false;
        after_enqueue_ns_ = std::max(after_enqueue_ns_, after_enqueue_ns);
        if (pending_) {
            merge_post_clean_debt();
            pending_ = false;
            pending_clean_boundary_ns_ = 0;
        }
        last_content_ns_ = 0;
        awaiting_transition_ = true;
        return true;
    }

    // A same-package Activity transition before the current launch clean is a
    // continuation, not a new warm launch. Preserve its accumulated physical
    // debt and cold-process evidence, but require at least one content frame
    // admitted after this edge before the endpoint can settle. A terminal job
    // queued for the preceding component becomes stale and is made payable
    // again from the new endpoint.
    [[nodiscard]] bool continue_after_transition(
        std::uint64_t generation,
        std::uint64_t after_enqueue_ns) noexcept {
        if (!active_ || waiting_for_interaction_) return false;
        if (generation != 0) generation_ = generation;
        after_enqueue_ns_ = std::max(after_enqueue_ns_, after_enqueue_ns);
        if (pending_) {
            merge_post_clean_debt();
            pending_ = false;
            pending_clean_boundary_ns_ = 0;
        }
        awaiting_transition_ = false;
        // Old debt still describes pigment on glass, but an older quiet
        // timestamp cannot call the newly selected component settled.
        last_content_ns_ = 0;
        return true;
    }

    // A drag is handled by MotionMode's bounded mono-fast session and exact
    // terminal repair. It must not also leave a page-turn full refresh armed.
    [[nodiscard]] bool discard_interaction() noexcept {
        if (!active_ || cleans_ == 0) return false;
        changed_pixels_ = 0;
        substantive_presents_ = 0;
        presents_ = 0;
        last_content_ns_ = 0;
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        clear_post_clean_debt();
        waiting_for_interaction_ = true;
        awaiting_transition_ = false;
        return true;
    }

    [[nodiscard]] bool earned() const noexcept {
        const auto required = required_pixels();
        const bool cold_stage_complete = cleans_ != 0 || !cold_start_ ||
            substantive_presents() >= config_.cold_initial_substantive_presents;
        return active_ && !waiting_for_interaction_ && !awaiting_transition_ &&
               required != 0 &&
               changed_pixels_ >= required && cold_stage_complete;
    }

    [[nodiscard]] std::uint64_t required_pixels() const noexcept {
        return cleans_ == 0 ? initial_changed_pixels_
                            : repeat_changed_pixels_;
    }

    [[nodiscard]] bool ready(std::uint64_t now_ns, bool input_active,
                             bool panel_busy, bool canonical_ready,
                             bool frame_in_flight = false) const noexcept {
        return canonical_ready && settled(now_ns, input_active, panel_busy,
                                          frame_in_flight);
    }

    // A launch cleanup may need one fresh SurfaceFlinger composition before
    // the host canonical is safe to replay across retained system strips.
    // Keep that request behind the same activity and endpoint gates as the
    // eventual refresh, but do not require canonical readiness to ask for it.
    [[nodiscard]] bool settled(std::uint64_t now_ns, bool input_active,
                               bool panel_busy,
                               bool frame_in_flight = false) const noexcept {
        if (!earned() || pending_ || input_active || panel_busy ||
            frame_in_flight || last_content_ns_ == 0 ||
            now_ns < last_content_ns_)
            return false;
        if (now_ns - last_content_ns_ < config_.quiet_ns) return false;
        return true;
    }

    void mark_pending(std::uint64_t clean_boundary_ns =
                          std::numeric_limits<std::uint64_t>::max()) noexcept {
        pending_ = true;
        pending_clean_boundary_ns_ = clean_boundary_ns;
        clear_post_clean_debt();
    }

    // A selectable cleanup actuator changed after an exact job entered the
    // replaceable queue. Put its post-boundary work back into the live debt and
    // let the same endpoint be requested again with the new method. This is
    // deliberately narrower than a component transition: no lifecycle edge is
    // invented and the existing quiet evidence remains valid.
    [[nodiscard]] bool revoke_pending_cleanup() noexcept {
        if (!active_ || !pending_) return false;
        merge_post_clean_debt();
        pending_ = false;
        pending_clean_boundary_ns_ = 0;
        return true;
    }

    [[nodiscard]] bool active() const noexcept { return active_; }
    // Whole-panel cleans this foreground transition has already completed.
    // Zero means the application is still assembling its first screen, which
    // is the one window where intermediate stages are worth showing without
    // paying a pigment cycle for each of them.
    [[nodiscard]] std::uint32_t cleans() const noexcept { return cleans_; }
    [[nodiscard]] bool pending() const noexcept { return pending_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t changed_pixels() const noexcept {
        return changed_pixels_;
    }
    [[nodiscard]] std::uint32_t presents() const noexcept { return presents_; }
    [[nodiscard]] std::uint32_t substantive_presents() const noexcept {
        return substantive_presents_;
    }
    [[nodiscard]] bool cold_start() const noexcept { return cold_start_; }
    [[nodiscard]] bool waiting_for_interaction() const noexcept {
        return waiting_for_interaction_;
    }
    [[nodiscard]] bool awaiting_transition() const noexcept {
        return awaiting_transition_;
    }
    [[nodiscard]] std::uint64_t last_content_ns() const noexcept {
        return last_content_ns_;
    }

private:
    void clear_current_debt() noexcept {
        changed_pixels_ = 0;
        substantive_presents_ = 0;
        presents_ = 0;
        last_content_ns_ = 0;
    }

    void clear_post_clean_debt() noexcept {
        post_clean_changed_pixels_ = 0;
        post_clean_substantive_presents_ = 0;
        post_clean_presents_ = 0;
        post_clean_last_content_ns_ = 0;
    }

    void merge_post_clean_debt() noexcept {
        const auto pixel_room = std::numeric_limits<std::uint64_t>::max() -
                                changed_pixels_;
        changed_pixels_ += std::min(post_clean_changed_pixels_, pixel_room);
        const auto substantive_room = std::numeric_limits<std::uint32_t>::max() -
                                      substantive_presents_;
        substantive_presents_ += std::min(post_clean_substantive_presents_,
                                          substantive_room);
        const auto present_room = std::numeric_limits<std::uint32_t>::max() - presents_;
        presents_ += std::min(post_clean_presents_, present_room);
        last_content_ns_ = std::max(last_content_ns_, post_clean_last_content_ns_);
        clear_post_clean_debt();
    }

    void add_debt(std::uint64_t changed_pixels, std::uint64_t observed_ns,
                  std::uint64_t& total, std::uint32_t& substantive,
                  std::uint32_t& presents, std::uint64_t& last_ns) noexcept {
        const auto room = std::numeric_limits<std::uint64_t>::max() - total;
        total += std::min(changed_pixels, room);
        if (presents != std::numeric_limits<std::uint32_t>::max()) ++presents;
        if (changed_pixels >= config_.initial_changed_pixels &&
            substantive != std::numeric_limits<std::uint32_t>::max())
            ++substantive;
        last_ns = std::max(last_ns, observed_ns);
    }

    ActivityRefreshConfig config_;
    std::uint64_t initial_changed_pixels_{};
    std::uint64_t repeat_changed_pixels_{};
    std::uint64_t generation_{};
    std::uint64_t after_enqueue_ns_{};
    std::uint64_t changed_pixels_{};
    std::uint32_t substantive_presents_{};
    std::uint64_t last_content_ns_{};
    std::uint32_t presents_{};
    std::uint32_t cleans_{};
    std::uint64_t pending_clean_boundary_ns_{};
    std::uint64_t post_clean_changed_pixels_{};
    std::uint64_t post_clean_last_content_ns_{};
    std::uint32_t post_clean_substantive_presents_{};
    std::uint32_t post_clean_presents_{};
    bool active_{};
    bool cold_start_{};
    bool pending_{};
    bool waiting_for_interaction_{};
    bool awaiting_transition_{};
};

} // namespace rm::android
