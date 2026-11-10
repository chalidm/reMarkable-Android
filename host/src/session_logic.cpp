// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/session_logic.hpp"

namespace rm::android::session {
namespace {

// Forward transitions. The wake lock brackets every plan: taken first,
// released only once the target session provides its own wake policy
// (displayd's unit lock, or xochitl managing stock autosleep).
constexpr Step to_stock_plan[] = {
    {Action::acquire_wake_lock, true},
    // Armed first: the outgoing display daemon paints it as it stops.
    {Action::arm_transition_frame, true},
    {Action::disarm_android_usb, true},
    {Action::stop_android_stack, false},
    {Action::stop_bt_bridge_start_bluez, true},
    {Action::start_host_wifi, true},
    // Install the stock-session OTA guards and take exclusive input ownership
    // before xochitl can observe a physical power-key edge. Xochitl's normal
    // suspend targets remain available.
    {Action::grab_power_key, false},
    {Action::grant_xochitl, false},
    {Action::release_wake_lock, true},
};

constexpr Step to_android_plan[] = {
    {Action::acquire_wake_lock, true},
    // xochitl also owns the stock document WebUI on usb0/usb1. Its verified
    // process exit closes that server while leaving the host RNDIS/ECM and
    // SSH lifeline untouched; MTP is restored only after Android is ready.
    {Action::revoke_xochitl, false},
    // Armed before the stack starts: the incoming display daemon paints it as
    // its first frame, ~3.5 s in, instead of the panel holding stale pixels.
    {Action::arm_transition_frame, true},
    // Keep the key grabbed and the stock-session OTA guards in place until
    // xochitl's process has verifiably released the panel.
    {Action::release_power_key, true},
    // Queue first, then release the radios while runtime-prepare hashes/mounts.
    // Readiness remains a separate critical target-establishment step.
    {Action::start_android_stack, false},
    {Action::stop_host_wifi, true},
    {Action::stop_bluez_start_bt_bridge, true},
    {Action::wait_android_stack, false},
    {Action::restore_android_usb, true},
    {Action::release_wake_lock, true},
};

// Convergence plans reachable from any partial world. Panel-owner teardown and
// target establishment are critical: recovery must stop in a degraded state
// rather than start a second owner. Radio handoffs remain best effort. Stopping
// units that are not running succeeds, which keeps the plans idempotent.
constexpr Step recover_android_plan[] = {
    {Action::acquire_wake_lock, true},
    {Action::revoke_xochitl, false},
    // Armed before the stack starts: the incoming display daemon paints it as
    // its first frame, ~3.5 s in, instead of the panel holding stale pixels.
    {Action::arm_transition_frame, true},
    {Action::release_power_key, true},
    {Action::start_android_stack, false},
    {Action::stop_host_wifi, true},
    {Action::stop_bluez_start_bt_bridge, true},
    {Action::wait_android_stack, false},
    {Action::restore_android_usb, true},
    {Action::release_wake_lock, true},
};

constexpr Step recover_stock_plan[] = {
    {Action::acquire_wake_lock, true},
    // Armed first: the outgoing display daemon paints it as it stops.
    {Action::arm_transition_frame, true},
    {Action::disarm_android_usb, true},
    {Action::stop_android_stack, false},
    {Action::stop_bt_bridge_start_bluez, true},
    {Action::start_host_wifi, true},
    {Action::grab_power_key, false},
    {Action::grant_xochitl, false},
    {Action::release_wake_lock, true},
};


// Warm transitions. The container is never stopped: it is quiesced, frozen and
// carried across the stock session, so the return costs a thaw instead of a
// framework boot (measured cold return: 35 s, of which 31 s is Android
// starting). Everything that owns the panel or the radio still changes hands
// exactly as in the cold plans, and every step that establishes or releases an
// owner stays critical.
constexpr Step warm_to_stock_plan[] = {
    {Action::acquire_wake_lock, true},
    {Action::arm_transition_frame, true},
    {Action::disarm_android_usb, true},
    // Quiesce before freezing: a radio stopped by its own stack leaves no
    // half-open driver state behind for the thaw to trip over.
    {Action::quiesce_guest, true},
    {Action::freeze_guest, false},
    // Only now can the phy move: a frozen namespace never tears itself down.
    {Action::move_phy_to_host, true},
    // The display daemon paints the handoff frame as it stops.
    {Action::stop_display_bridges, false},
    {Action::stop_bt_bridge_start_bluez, true},
    {Action::start_host_wifi, true},
    {Action::grab_power_key, false},
    {Action::grant_xochitl, false},
    {Action::release_wake_lock, true},
};

constexpr Step warm_to_android_plan[] = {
    {Action::acquire_wake_lock, true},
    // This tears down both the stock panel owner and its embedded USB WebUI
    // before the frozen guest can resume and request Android's MTP function.
    {Action::revoke_xochitl, false},
    {Action::arm_transition_frame, true},
    {Action::release_power_key, true},
    // Panel first: the incoming display daemon paints the handoff frame while
    // the guest is still frozen, and is already listening when it thaws.
    {Action::start_display_bridges, false},
    {Action::thaw_guest, false},
    {Action::move_phy_to_guest, true},
    {Action::stop_bluez_start_bt_bridge, true},
    {Action::resume_guest, true},
    {Action::restore_android_usb, true},
    {Action::release_wake_lock, true},
};

template <std::size_t N>
constexpr std::size_t count_of(const Step (&)[N]) noexcept {
    return N;
}

} // namespace

const char* action_name(Action action) noexcept {
    switch (action) {
        case Action::acquire_wake_lock: return "acquire-wake-lock";
        case Action::release_wake_lock: return "release-wake-lock";
        case Action::stop_android_stack: return "stop-android-stack";
        case Action::start_android_stack: return "start-android-stack";
        case Action::wait_android_stack: return "wait-android-stack";
        case Action::arm_transition_frame: return "arm-transition-frame";
        case Action::disarm_android_usb: return "disarm-android-usb";
        case Action::restore_android_usb: return "restore-android-usb";
        case Action::stop_bt_bridge_start_bluez: return "bluetooth-to-host";
        case Action::stop_bluez_start_bt_bridge: return "bluetooth-to-android";
        case Action::start_host_wifi: return "wifi-to-host";
        case Action::stop_host_wifi: return "wifi-release-host";
        case Action::grant_xochitl: return "grant-xochitl";
        case Action::revoke_xochitl: return "revoke-xochitl";
        case Action::grab_power_key: return "grab-power-key";
        case Action::release_power_key: return "release-power-key";
        case Action::quiesce_guest: return "quiesce-guest";
        case Action::freeze_guest: return "freeze-guest";
        case Action::thaw_guest: return "thaw-guest";
        case Action::move_phy_to_host: return "wifi-phy-to-host";
        case Action::move_phy_to_guest: return "wifi-phy-to-guest";
        case Action::stop_display_bridges: return "stop-display-bridges";
        case Action::start_display_bridges: return "start-display-bridges";
        case Action::resume_guest: return "resume-guest";
    }
    return "unknown";
}

const char* state_name(State state) noexcept {
    switch (state) {
        case State::android_active: return "android";
        case State::to_stock: return "to-stock";
        case State::stock_active: return "stock";
        case State::to_android: return "to-android";
        case State::degraded_android: return "degraded-android";
        case State::degraded_stock: return "degraded-stock";
    }
    return "unknown";
}

std::optional<Session> parse_request(std::string_view text) noexcept {
    const auto is_space = [](char character) {
        return character == ' ' || character == '\t' || character == '\r' ||
               character == '\n';
    };
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    if (text == "stock") return Session::stock_session;
    if (text == "android") return Session::android_session;
    return std::nullopt;
}

ReconcileResult reconcile(const Observed& observed) noexcept {
    const bool android_side = observed.container_active || observed.displayd_active;
    if (observed.xochitl_active && android_side)
        // Two panel owners must never coexist; sweep back to Android, which
        // stops xochitl before the display bridge comes near the panel.
        return {State::to_android, true};
    if (observed.xochitl_active) return {State::stock_active, false};
    if (observed.container_active && observed.displayd_active)
        return {State::android_active, false};
    if (android_side)
        // One half of the panel stack is not a healthy Android session. The IO
        // layer gives transient unit transactions a grace period before using
        // this recovery result.
        return {State::degraded_android, true};
    // Nothing is running: this host has no session at all. Android is the
    // slot's primary; converge to it.
    return {State::degraded_android, true};
}


const char* tier_name(SwitchTier tier) noexcept {
    return tier == SwitchTier::warm ? "warm" : "cold";
}

std::optional<bool> cgroup_events_frozen(std::string_view events) noexcept {
    std::optional<bool> frozen;
    while (!events.empty()) {
        const auto end = events.find('\n');
        const std::string_view line = events.substr(0, end);
        events = end == std::string_view::npos ? std::string_view{} : events.substr(end + 1);
        constexpr std::string_view key = "frozen ";
        if (line.substr(0, key.size()) != key) continue;
        const std::string_view value = line.substr(key.size());
        // A repeated or malformed key means the file is not what the kernel
        // documents; refuse to interpret it.
        if (frozen.has_value() || (value != "0" && value != "1")) return std::nullopt;
        frozen = value == "1";
    }
    return frozen;
}

bool cgroup_freeze_requested(std::string_view control) noexcept {
    while (!control.empty() && (control.back() == '\n' || control.back() == '\r'))
        control.remove_suffix(1);
    return control == "1";
}

SwitchTier effective_tier(SwitchTier requested,
                          const WarmPreconditions& preconditions) noexcept {
    if (requested != SwitchTier::warm) return SwitchTier::cold;
    if (!preconditions.freezer_available) return SwitchTier::cold;
    if (!preconditions.container_running) return SwitchTier::cold;
    if (!preconditions.freeze_within_limit) return SwitchTier::cold;
    return SwitchTier::warm;
}

RequestResult Machine::request(Session target, SwitchTier tier,
                               std::uint64_t now_ns) noexcept {
    if (plan_ != nullptr) return RequestResult::busy;
    if ((target == Session::android_session && state_ == State::android_active) ||
        (target == Session::stock_session && state_ == State::stock_active))
        return RequestResult::already_active;
    if (last_finish_ns_ != 0 && now_ns - last_finish_ns_ < config_.cooldown_ns)
        return RequestResult::cooling_down;
    const bool degraded =
        state_ == State::degraded_android || state_ == State::degraded_stock;
    if (target == Session::stock_session) {
        // From a degraded world the from-anywhere sweep is the safe path; a
        // healthy Android session takes the ordinary forward transition.
        if (degraded)
            // A degraded world has no healthy container to freeze; the cold
            // sweep is the repair.
            begin(recover_stock_plan, count_of(recover_stock_plan), Phase::recover,
                  Session::stock_session, Session::android_session);
        else if (tier == SwitchTier::warm)
            begin(warm_to_stock_plan, count_of(warm_to_stock_plan), Phase::forward,
                  Session::stock_session, Session::android_session);
        else
            begin(to_stock_plan, count_of(to_stock_plan), Phase::forward,
                  Session::stock_session, Session::android_session);
        state_ = State::to_stock;
    } else {
        if (degraded)
            begin(recover_android_plan, count_of(recover_android_plan), Phase::recover,
                  Session::android_session, Session::stock_session);
        else if (tier == SwitchTier::warm)
            begin(warm_to_android_plan, count_of(warm_to_android_plan), Phase::forward,
                  Session::android_session, Session::stock_session);
        else
            begin(to_android_plan, count_of(to_android_plan), Phase::forward,
                  Session::android_session, Session::stock_session);
        state_ = State::to_android;
    }
    return RequestResult::accepted;
}

bool Machine::begin_recovery_to_android(std::uint64_t now_ns) noexcept {
    (void)now_ns;
    if (plan_ != nullptr) return false;
    begin(recover_android_plan, count_of(recover_android_plan), Phase::recover,
          Session::android_session, Session::stock_session);
    state_ = State::to_android;
    retry_at_ns_ = 0;
    return true;
}

std::optional<Action> Machine::next() const noexcept {
    if (plan_ == nullptr || index_ >= plan_count_) return std::nullopt;
    return plan_[index_].action;
}

void Machine::complete(bool success, std::uint64_t now_ns) noexcept {
    if (plan_ == nullptr || index_ >= plan_count_) return;
    const Step step = plan_[index_];
    if (success || step.best_effort) {
        ++index_;
        if (index_ >= plan_count_) finish(now_ns);
        return;
    }
    if (phase_ == Phase::forward) {
        // Unwind by converging back to where we came from. Every completed
        // step is covered by the recovery plan's best-effort sweep.
        if (origin_ == Session::android_session) {
            begin(recover_android_plan, count_of(recover_android_plan),
                  Phase::recover, Session::android_session, origin_);
            state_ = State::to_android;
        } else {
            begin(recover_stock_plan, count_of(recover_stock_plan),
                  Phase::recover, Session::stock_session, origin_);
            state_ = State::to_stock;
        }
        return;
    }
    degrade(now_ns);
}

void Machine::on_retry_due(std::uint64_t now_ns) noexcept {
    if (plan_ != nullptr || retry_at_ns_ == 0 || now_ns < retry_at_ns_) return;
    if (state_ != State::degraded_android && state_ != State::degraded_stock) return;
    (void)begin_recovery_to_android(now_ns);
}

void Machine::begin(const Step* plan, std::size_t count, Phase phase,
                    Session target, Session origin) noexcept {
    plan_ = plan;
    plan_count_ = count;
    index_ = 0;
    phase_ = phase;
    target_ = target;
    origin_ = origin;
}

void Machine::finish(std::uint64_t now_ns) noexcept {
    state_ = target_ == Session::stock_session ? State::stock_active
                                               : State::android_active;
    plan_ = nullptr;
    plan_count_ = 0;
    index_ = 0;
    last_finish_ns_ = now_ns;
    backoff_ns_ = config_.backoff_initial_ns;
    retry_at_ns_ = 0;
}

void Machine::degrade(std::uint64_t now_ns) noexcept {
    // A recovery run failed its critical step: record which session was
    // intended, schedule a retry toward Android (the slot's primary) and go
    // quiet. The daemon stays reachable over SSH; the untouched stock slot
    // remains available through the installer or `rm-slotctl select`, and a
    // plain reboot returns to the selected Android slot.
    state_ = target_ == Session::android_session ? State::degraded_android
                                                 : State::degraded_stock;
    plan_ = nullptr;
    plan_count_ = 0;
    index_ = 0;
    last_finish_ns_ = now_ns;
    retry_at_ns_ = now_ns + backoff_ns_;
    backoff_ns_ = backoff_ns_ * 2 < config_.backoff_max_ns ? backoff_ns_ * 2
                                                           : config_.backoff_max_ns;
}

} // namespace rm::android::session
