// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace rm::android::session {

// Decision core of the Android/Xochitl session switch (docs/SESSION_SWITCH.md),
// kept free of IO so every transition, failure and recovery path is
// unit-testable offline. The daemon executes one Action at a time and reports
// the result; the machine owns ordering, rollback and convergence. The verb
// set deliberately contains no reboot, poweroff or slot operation: the switch
// can never escalate to a boot-state change, only converge to a session.

enum class Session { android_session, stock_session };

enum class State {
    android_active,
    to_stock,
    stock_active,
    to_android,
    degraded_android,
    degraded_stock,
};

enum class Action {
    // Take the transition kernel wake lock and inhibit host suspend.
    acquire_wake_lock,
    // Drop both once the target session owns its own wake policy.
    release_wake_lock,
    // reset-failed + stop container/inkd/displayd and verify the display
    // daemon's process is gone: process exit is the only panel-release proof.
    stop_android_stack,
    // reset-failed + queue the container stack without waiting for its systemd
    // job, so radio ownership can move while ExecStartPre prepares the runtime.
    start_android_stack,
    // Verify the queued container became active, wait for sys.boot_completed,
    // then restart the control broker whose socket the restart orphaned.
    wait_android_stack,
    // Paint one retained acknowledgement while neither panel owner is alive.
    // Arms the handoff acknowledgement. The display daemon paints it from its
    // own Quill session - on the way out when it is being stopped, on the way
    // in as its first frame - so the panel never has a second owner and the
    // frame costs a decode rather than a 3.3 s vendor initialization.
    arm_transition_frame,
    // Ask the host USB broker to remove Android's MTP function before the
    // guest is stopped or frozen. The broker also watches session state as a
    // crash-recovery backstop, so this ordered request remains best effort.
    disarm_android_usb,
    // Re-arm MTP on the return leg only when the broker recorded that it was
    // armed before the stock handoff. This preserves the user's mode across
    // both cold and warm switches without exposing MTP during stock.
    restore_android_usb,
    // Hand the Bluetooth controller to the side that is about to run.
    stop_bt_bridge_start_bluez,
    stop_bluez_start_bt_bridge,
    // Host Wi-Fi for the stock session; the phy returns with netns teardown.
    start_host_wifi,
    stop_host_wifi,
    // Clear the stale panel lock, grant the start condition, start xochitl
    // and verify it stays up.
    grant_xochitl,
    // Stop xochitl, verify process exit, revoke the start condition.
    revoke_xochitl,
    // Own the power key for the stock session (replay shorts, long = return).
    grab_power_key,
    release_power_key,

    // --- warm tier (docs/SESSION_SWITCH.md) -------------------------------
    // The container keeps running, frozen, across a stock session, so Android
    // application state survives and the return costs no framework boot.
    // Ask the guest to become quiet before it is frozen: radios off so no
    // driver state is stranded mid-operation, screen off so SurfaceFlinger is
    // idle at the freeze point. Best effort - a guest that cannot answer is
    // frozen anyway.
    quiesce_guest,
    // runc pause plus explicit FROZEN verification, with a bounded wait and a
    // thaw on failure. Nothing may proceed on an unverified freeze.
    freeze_guest,
    // runc resume plus explicit running verification.
    thaw_guest,
    // A frozen container's network namespace never tears down, so the radio
    // has to be carried across explicitly (both directions).
    move_phy_to_host,
    move_phy_to_guest,
    // Stop or start only the panel and ink bridges, leaving the container
    // alone. The display daemon's exit is still the panel-release proof.
    stop_display_bridges,
    start_display_bridges,
    // Undo quiesce_guest: radios back on, wake event, one full repaint.
    resume_guest,
};

// Which tier a switch uses. Cold stops and re-boots the container; warm
// freezes it. The broker always requests warm and falls back to cold whenever
// the objective warm preconditions are missing.
enum class SwitchTier { cold, warm };

[[nodiscard]] const char* tier_name(SwitchTier tier) noexcept;

// Everything that must hold before a warm switch is attempted. Any false
// value silently selects the cold plan instead: a warm transition that cannot
// complete is worse than a slower one that always can.
struct WarmPreconditions {
    // The kernel exposes the container's freezer: the v1 freezer controller is
    // mounted and the container is in it, or the container has its own cgroup
    // on the unified v2 hierarchy.
    bool freezer_available{false};
    // The container is actually running (a degraded world has nothing to
    // freeze, and a cold sweep is the correct repair).
    bool container_running{false};
    // Set when returning: the guest has been frozen longer than the configured
    // ceiling. Android's watchdogs and alarms run on CLOCK_MONOTONIC, which
    // does not stop under the freezer, so a very long freeze is deliberately
    // converted into a clean cold boot rather than an uncertain thaw.
    bool freeze_within_limit{true};
};

// The kernel's own view of whether a cgroup v2 subtree is frozen, read from
// the contents of its cgroup.events file ("populated 1\nfrozen 0\n"). Empty
// when the file carries no well-formed "frozen" line, which callers must treat
// as "not confirmed" rather than as either state.
[[nodiscard]] std::optional<bool> cgroup_events_frozen(std::string_view events) noexcept;

// Whether a cgroup v2 subtree has been asked to freeze, read from the contents
// of its cgroup.freeze control file ("0" or "1"). This is the request, not the
// outcome: a subtree can be asked to freeze and not have settled yet, which is
// exactly the state runc can leave behind when its own wait for the freeze
// times out.
[[nodiscard]] bool cgroup_freeze_requested(std::string_view control) noexcept;

[[nodiscard]] SwitchTier effective_tier(SwitchTier requested,
                                        const WarmPreconditions& preconditions) noexcept;

[[nodiscard]] const char* action_name(Action action) noexcept;
[[nodiscard]] const char* state_name(State state) noexcept;

// "stock" or "android" (surrounding whitespace ignored), anything else nullopt.
[[nodiscard]] std::optional<Session> parse_request(std::string_view text) noexcept;

// Release-driven press classification, shared with the power broker's rule.
[[nodiscard]] constexpr bool is_long_press(std::uint64_t held_ms,
                                           std::uint64_t threshold_ms) noexcept {
    return held_ms >= threshold_ms;
}

// Two short releases inside the window form the switch gesture. Duration-free
// on purpose: it cannot be broken by event batching the way a held-time
// measurement can, which is why it is the primary return gesture.
[[nodiscard]] constexpr bool is_double_press(std::uint64_t previous_release_us,
                                             std::uint64_t release_us,
                                             std::uint64_t window_ms) noexcept {
    return previous_release_us != 0 && release_us > previous_release_us &&
           release_us - previous_release_us <= window_ms * 1000ULL;
}

// A long press followed quickly by a short press is not a double-tap. Keep the
// duration qualification alongside the release-window rule so both power-key
// brokers use exactly the same classifier.
[[nodiscard]] constexpr bool is_double_short_press(bool previous_was_short,
                                                   std::uint64_t previous_release_us,
                                                   bool current_is_short,
                                                   std::uint64_t release_us,
                                                   std::uint64_t window_ms) noexcept {
    return previous_was_short && current_is_short &&
           is_double_press(previous_release_us, release_us, window_ms);
}

struct Step {
    Action action;
    // A best-effort step may fail without aborting the transition; critical
    // steps trigger recovery toward the origin session.
    bool best_effort;
};

struct Observed {
    bool container_active{false};
    bool displayd_active{false};
    bool xochitl_active{false};
};

struct ReconcileResult {
    State state;
    // True when the observed world needs an immediate convergence run
    // (conflicting panel owners, or nothing running at all).
    bool recover_to_android;
};

// Map an observed world onto a starting state for a freshly started daemon.
[[nodiscard]] ReconcileResult reconcile(const Observed& observed) noexcept;

enum class RequestResult {
    accepted,
    busy,           // a transition is already running
    already_active, // the target session is the current one
    cooling_down,   // too soon after the previous transition
};

class Machine {
public:
    struct Config {
        std::uint64_t cooldown_ns{20'000'000'000ULL};
        std::uint64_t backoff_initial_ns{60'000'000'000ULL};
        std::uint64_t backoff_max_ns{600'000'000'000ULL};
    };

    Machine(State initial, Config config) noexcept
        : state_(initial), config_(config), backoff_ns_(config.backoff_initial_ns) {}

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool idle() const noexcept { return plan_ == nullptr; }
    // Absolute deadline of the pending degraded-state retry, 0 when none.
    [[nodiscard]] std::uint64_t retry_at_ns() const noexcept { return retry_at_ns_; }

    // Ask for a switch. On acceptance the machine enters to_stock/to_android
    // and next() starts yielding actions.
    [[nodiscard]] RequestResult request(Session target, std::uint64_t now_ns) noexcept {
        return request(target, SwitchTier::cold, now_ns);
    }
    // The tier picks the plan; the caller has already resolved preconditions
    // through effective_tier().
    [[nodiscard]] RequestResult request(Session target, SwitchTier tier,
                                        std::uint64_t now_ns) noexcept;

    // Converge to a running Android session from a degraded or conflicting
    // world; used by reconciliation and by degraded-state retries.
    [[nodiscard]] bool begin_recovery_to_android(std::uint64_t now_ns) noexcept;

    // The action the daemon must execute now, or nullopt when idle.
    [[nodiscard]] std::optional<Action> next() const noexcept;

    // Report the result of the action returned by next().
    void complete(bool success, std::uint64_t now_ns) noexcept;

    // Kick the pending retry if its deadline has passed.
    void on_retry_due(std::uint64_t now_ns) noexcept;

private:
    enum class Phase { forward, recover };

    void begin(const Step* plan, std::size_t count, Phase phase, Session target,
               Session origin) noexcept;
    void finish(std::uint64_t now_ns) noexcept;
    void degrade(std::uint64_t now_ns) noexcept;

    State state_;
    Config config_;
    const Step* plan_{nullptr};
    std::size_t plan_count_{0};
    std::size_t index_{0};
    Phase phase_{Phase::forward};
    Session target_{Session::android_session};
    Session origin_{Session::android_session};
    std::uint64_t last_finish_ns_{0};
    std::uint64_t backoff_ns_;
    std::uint64_t retry_at_ns_{0};
};

} // namespace rm::android::session
