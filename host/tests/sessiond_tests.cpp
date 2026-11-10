// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/session_logic.hpp"
#include "rm_android/xovi_session.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

#define REQUIRE(condition) \
    do { \
        if (!(condition)) { \
            std::fprintf(stderr, "FAILED: %s (%s:%d)\n", #condition, __FILE__, __LINE__); \
            std::abort(); \
        } \
    } while (0)

namespace ss = rm::android::session;

namespace {

constexpr std::uint64_t second = 1'000'000'000ULL;

bool contains(const std::vector<int>& failures, int index) {
    for (const int failure : failures)
        if (failure == index) return true;
    return false;
}

// Run the machine until it goes idle, recording every emitted action. The
// n-th executed action fails when n is listed in failures (counting across
// the forward plan and any recovery plan it triggers).
std::vector<ss::Action> drive(ss::Machine& machine, std::uint64_t& now,
                              const std::vector<int>& failures = {}) {
    std::vector<ss::Action> actions;
    int counter = 0;
    while (const auto action = machine.next()) {
        REQUIRE(actions.size() < 64); // no plan may loop forever
        actions.push_back(*action);
        now += second;
        machine.complete(!contains(failures, counter), now);
        ++counter;
    }
    return actions;
}

void switch_to_stock_emits_the_documented_sequence() {
    ss::Machine machine{ss::State::android_active, {}};
    std::uint64_t now = 100 * second;
    REQUIRE(machine.request(ss::Session::stock_session, now) ==
            ss::RequestResult::accepted);
    REQUIRE(machine.state() == ss::State::to_stock);
    const auto actions = drive(machine, now);
    const std::vector<ss::Action> expected{
        ss::Action::acquire_wake_lock,   ss::Action::arm_transition_frame,
        ss::Action::disarm_android_usb,
        ss::Action::stop_android_stack,
        ss::Action::stop_bt_bridge_start_bluez, ss::Action::start_host_wifi,
        ss::Action::grab_power_key,      ss::Action::grant_xochitl,
        ss::Action::release_wake_lock,
    };
    REQUIRE(actions == expected);
    REQUIRE(machine.state() == ss::State::stock_active);
    REQUIRE(machine.idle());
}

void switch_to_android_emits_the_documented_sequence() {
    ss::Machine machine{ss::State::stock_active, {}};
    std::uint64_t now = 100 * second;
    REQUIRE(machine.request(ss::Session::android_session, now) ==
            ss::RequestResult::accepted);
    REQUIRE(machine.state() == ss::State::to_android);
    const auto actions = drive(machine, now);
    const std::vector<ss::Action> expected{
        ss::Action::acquire_wake_lock, ss::Action::revoke_xochitl,
        ss::Action::arm_transition_frame, ss::Action::release_power_key,
        ss::Action::start_android_stack, ss::Action::stop_host_wifi,
        ss::Action::stop_bluez_start_bt_bridge, ss::Action::wait_android_stack,
        ss::Action::restore_android_usb,
        ss::Action::release_wake_lock,
    };
    REQUIRE(actions == expected);
    REQUIRE(machine.state() == ss::State::android_active);
}

void every_plan_brackets_with_the_wake_lock() {
    for (const auto target : {ss::Session::stock_session, ss::Session::android_session}) {
        for (const auto initial :
             {ss::State::android_active, ss::State::stock_active,
              ss::State::degraded_android, ss::State::degraded_stock}) {
            ss::Machine machine{initial, {}};
            std::uint64_t now = 100 * second;
            if (machine.request(target, now) != ss::RequestResult::accepted) continue;
            const auto actions = drive(machine, now);
            REQUIRE(!actions.empty());
            REQUIRE(actions.front() == ss::Action::acquire_wake_lock);
            REQUIRE(actions.back() == ss::Action::release_wake_lock);
        }
    }
}

void forward_failure_converges_to_the_origin() {
    // to_stock: critical steps are stop_android_stack (3), grab_power_key (6)
    // and grant_xochitl (7); USB disarm and the other best-effort failures
    // must not derail the transition.
    for (int failure = 0; failure < 10; ++failure) {
        ss::Machine machine{ss::State::android_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::stock_session, now) ==
                ss::RequestResult::accepted);
        drive(machine, now, {failure});
        const bool critical = failure == 3 || failure == 6 || failure == 7;
        REQUIRE(machine.state() == (critical ? ss::State::android_active
                                             : ss::State::stock_active));
        REQUIRE(machine.idle());
    }
    // to_android: owner teardown (1), queued start (4), and readiness (7) are
    // critical. Arming the handoff frame and radio handback remain best effort.
    for (int failure = 0; failure < 9; ++failure) {
        ss::Machine machine{ss::State::stock_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::android_session, now) ==
                ss::RequestResult::accepted);
        drive(machine, now, {failure});
        const bool critical = failure == 1 || failure == 4 || failure == 7;
        REQUIRE(machine.state() == (critical ? ss::State::stock_active
                                             : ss::State::android_active));
    }
}

void recovery_failure_degrades_and_retries_toward_android() {
    ss::Machine machine{ss::State::android_active, {}};
    std::uint64_t now = 100 * second;
    REQUIRE(machine.request(ss::Session::stock_session, now) ==
            ss::RequestResult::accepted);
    // grant_xochitl (7) fails, then the recovery's start_android_stack
    // (recovery index 4 = absolute 12) fails too.
    drive(machine, now, {7, 12});
    REQUIRE(machine.state() == ss::State::degraded_android);
    REQUIRE(machine.retry_at_ns() != 0);
    const std::uint64_t first_retry = machine.retry_at_ns();
    REQUIRE(first_retry - now == 60 * second);

    // Before the deadline nothing happens.
    machine.on_retry_due(first_retry - 1);
    REQUIRE(machine.idle());

    // The retry runs the from-anywhere sweep; fail it again and the backoff
    // doubles.
    machine.on_retry_due(first_retry);
    REQUIRE(!machine.idle());
    REQUIRE(machine.state() == ss::State::to_android);
    now = first_retry;
    drive(machine, now, {4}); // start_android_stack within the sweep
    REQUIRE(machine.state() == ss::State::degraded_android);
    REQUIRE(machine.retry_at_ns() - now == 120 * second);

    // A successful retry converges and resets the backoff.
    const std::uint64_t second_retry = machine.retry_at_ns();
    machine.on_retry_due(second_retry);
    now = second_retry;
    drive(machine, now);
    REQUIRE(machine.state() == ss::State::android_active);
    REQUIRE(machine.retry_at_ns() == 0);
}

void recovery_owner_teardown_failure_never_starts_the_target() {
    {
        ss::Machine machine{ss::State::degraded_android, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.begin_recovery_to_android(now));
        const auto actions = drive(machine, now, {1}); // revoke_xochitl
        REQUIRE(actions == std::vector<ss::Action>({ss::Action::acquire_wake_lock,
                                                    ss::Action::revoke_xochitl}));
        REQUIRE(machine.state() == ss::State::degraded_android);
        REQUIRE(machine.retry_at_ns() != 0);
    }
    {
        ss::Machine machine{ss::State::degraded_android, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::stock_session, now) ==
                ss::RequestResult::accepted);
        // USB is disarmed after the handoff frame and before owner teardown.
        const auto actions = drive(machine, now, {3}); // stop_android_stack
        REQUIRE(actions == std::vector<ss::Action>({ss::Action::acquire_wake_lock,
                                                    ss::Action::arm_transition_frame,
                                                    ss::Action::disarm_android_usb,
                                                    ss::Action::stop_android_stack}));
        REQUIRE(machine.state() == ss::State::degraded_stock);
        REQUIRE(machine.retry_at_ns() != 0);
    }
}

void requests_are_rate_limited_and_exclusive() {
    ss::Machine machine{ss::State::android_active, {}};
    std::uint64_t now = 100 * second;
    REQUIRE(machine.request(ss::Session::android_session, now) ==
            ss::RequestResult::already_active);
    REQUIRE(machine.request(ss::Session::stock_session, now) ==
            ss::RequestResult::accepted);
    REQUIRE(machine.request(ss::Session::android_session, now) ==
            ss::RequestResult::busy);
    drive(machine, now);
    REQUIRE(machine.state() == ss::State::stock_active);
    const std::uint64_t finished = now;
    REQUIRE(machine.request(ss::Session::android_session, finished + 19 * second) ==
            ss::RequestResult::cooling_down);
    REQUIRE(machine.request(ss::Session::android_session, finished + 20 * second) ==
            ss::RequestResult::accepted);
}

void degraded_requests_use_the_sweep_plans() {
    {
        ss::Machine machine{ss::State::degraded_android, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::stock_session, now) ==
                ss::RequestResult::accepted);
        const auto actions = drive(machine, now);
        const std::vector<ss::Action> expected{
            ss::Action::acquire_wake_lock, ss::Action::arm_transition_frame,
            ss::Action::disarm_android_usb,
            ss::Action::stop_android_stack,
            ss::Action::stop_bt_bridge_start_bluez, ss::Action::start_host_wifi,
            ss::Action::grab_power_key, ss::Action::grant_xochitl,
            ss::Action::release_wake_lock,
        };
        REQUIRE(actions == expected);
        REQUIRE(machine.state() == ss::State::stock_active);
    }
    {
        ss::Machine machine{ss::State::degraded_stock, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::android_session, now) ==
                ss::RequestResult::accepted);
        const auto actions = drive(machine, now);
        const std::vector<ss::Action> expected{
            ss::Action::acquire_wake_lock, ss::Action::revoke_xochitl,
            ss::Action::arm_transition_frame, ss::Action::release_power_key,
            ss::Action::start_android_stack, ss::Action::stop_host_wifi,
            ss::Action::stop_bluez_start_bt_bridge, ss::Action::wait_android_stack,
            ss::Action::restore_android_usb,
            ss::Action::release_wake_lock,
        };
        REQUIRE(actions == expected);
        REQUIRE(machine.state() == ss::State::android_active);
    }
}

void reconcile_maps_every_observed_world() {
    {
        const auto result = ss::reconcile({true, true, false});
        REQUIRE(result.state == ss::State::android_active);
        REQUIRE(!result.recover_to_android);
    }
    {
        const auto result = ss::reconcile({false, false, true});
        REQUIRE(result.state == ss::State::stock_active);
        REQUIRE(!result.recover_to_android);
    }
    {
        // Two panel owners: sweep to Android, which stops xochitl first.
        const auto result = ss::reconcile({false, true, true});
        REQUIRE(result.state == ss::State::to_android);
        REQUIRE(result.recover_to_android);
    }
    {
        const auto result = ss::reconcile({true, false, false});
        REQUIRE(result.state == ss::State::degraded_android);
        REQUIRE(result.recover_to_android);
    }
    {
        const auto result = ss::reconcile({false, true, false});
        REQUIRE(result.state == ss::State::degraded_android);
        REQUIRE(result.recover_to_android);
    }
    {
        const auto result = ss::reconcile({false, false, false});
        REQUIRE(result.state == ss::State::degraded_android);
        REQUIRE(result.recover_to_android);
    }
}

void request_parsing_is_strict() {
    REQUIRE(ss::parse_request("stock") == ss::Session::stock_session);
    REQUIRE(ss::parse_request(" stock\n") == ss::Session::stock_session);
    REQUIRE(ss::parse_request("android\n") == ss::Session::android_session);
    REQUIRE(!ss::parse_request("").has_value());
    REQUIRE(!ss::parse_request("stockpile").has_value());
    REQUIRE(!ss::parse_request("reboot").has_value());
}

void press_classifier_matches_the_power_broker() {
    REQUIRE(!ss::is_long_press(599, 600));
    REQUIRE(ss::is_long_press(600, 600));
    REQUIRE(ss::is_long_press(5000, 600));
}

void double_press_needs_two_releases_inside_the_window() {
    // No previous release yet: never a gesture.
    REQUIRE(!ss::is_double_press(0, 1'000'000, 600));
    // 500 ms apart with a 600 ms window: gesture.
    REQUIRE(ss::is_double_press(1'000'000, 1'500'000, 600));
    REQUIRE(ss::is_double_press(1'000'000, 1'600'000, 600));
    // 601 ms apart: two separate presses.
    REQUIRE(!ss::is_double_press(1'000'000, 1'601'000, 600));
    // A non-monotonic stamp (clock weirdness) must not trigger a switch.
    REQUIRE(!ss::is_double_press(2'000'000, 1'500'000, 600));
    // Both releases must belong to short presses. This prevents a power-menu
    // long press followed by one short tap from switching sessions.
    REQUIRE(ss::is_double_short_press(true, 1'000'000, true, 1'500'000, 600));
    REQUIRE(!ss::is_double_short_press(false, 1'000'000, true, 1'500'000, 600));
    REQUIRE(!ss::is_double_short_press(true, 1'000'000, false, 1'500'000, 600));
}

void names_are_stable_for_the_state_file() {
    REQUIRE(std::string_view{ss::state_name(ss::State::android_active)} == "android");
    REQUIRE(std::string_view{ss::state_name(ss::State::stock_active)} == "stock");
    REQUIRE(std::string_view{ss::state_name(ss::State::to_stock)} == "to-stock");
    REQUIRE(std::string_view{ss::state_name(ss::State::to_android)} == "to-android");
    REQUIRE(std::string_view{ss::state_name(ss::State::degraded_android)} ==
            "degraded-android");
    REQUIRE(std::string_view{ss::state_name(ss::State::degraded_stock)} ==
            "degraded-stock");
}


void unified_freezer_state_is_read_strictly() {
    // cgroup v2 reports the freeze in cgroup.events; only an exact, single
    // "frozen" line counts as confirmation in either direction.
    REQUIRE(ss::cgroup_events_frozen("populated 1\nfrozen 1\n") == std::optional<bool>{true});
    REQUIRE(ss::cgroup_events_frozen("populated 1\nfrozen 0\n") == std::optional<bool>{false});
    REQUIRE(ss::cgroup_events_frozen("frozen 1") == std::optional<bool>{true});
    REQUIRE(!ss::cgroup_events_frozen("").has_value());
    REQUIRE(!ss::cgroup_events_frozen("populated 1\n").has_value());
    REQUIRE(!ss::cgroup_events_frozen("frozen 2\n").has_value());
    REQUIRE(!ss::cgroup_events_frozen("frozen\n").has_value());
    REQUIRE(!ss::cgroup_events_frozen("frozen 1 \n").has_value());
    REQUIRE(!ss::cgroup_events_frozen("unfrozen 1\n").has_value());
    REQUIRE(!ss::cgroup_events_frozen("frozen 1\nfrozen 0\n").has_value());
}

void unified_freeze_request_is_read_strictly() {
    // cgroup.freeze holds the request. Only an exact "1" is a pending freeze;
    // an unreadable or unexpected file must not trigger a thaw write.
    REQUIRE(ss::cgroup_freeze_requested("1\n"));
    REQUIRE(ss::cgroup_freeze_requested("1"));
    REQUIRE(!ss::cgroup_freeze_requested("0\n"));
    REQUIRE(!ss::cgroup_freeze_requested(""));
    REQUIRE(!ss::cgroup_freeze_requested("\n"));
    REQUIRE(!ss::cgroup_freeze_requested("1 \n"));
    REQUIRE(!ss::cgroup_freeze_requested("11\n"));
    REQUIRE(!ss::cgroup_freeze_requested("frozen 1\n"));
}

void warm_plans_freeze_instead_of_stopping_the_container() {
    {
        ss::Machine machine{ss::State::android_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::stock_session, ss::SwitchTier::warm, now) ==
                ss::RequestResult::accepted);
        const auto actions = drive(machine, now);
        const std::vector<ss::Action> expected{
            ss::Action::acquire_wake_lock,   ss::Action::arm_transition_frame,
            ss::Action::disarm_android_usb,
            ss::Action::quiesce_guest,       ss::Action::freeze_guest,
            ss::Action::move_phy_to_host,    ss::Action::stop_display_bridges,
            ss::Action::stop_bt_bridge_start_bluez, ss::Action::start_host_wifi,
            ss::Action::grab_power_key,      ss::Action::grant_xochitl,
            ss::Action::release_wake_lock,
        };
        REQUIRE(actions == expected);
        REQUIRE(machine.state() == ss::State::stock_active);
        // The container is never stopped or started on a warm leg.
        for (const auto action : actions) {
            REQUIRE(action != ss::Action::stop_android_stack);
            REQUIRE(action != ss::Action::start_android_stack);
        }
    }
    {
        ss::Machine machine{ss::State::stock_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::android_session, ss::SwitchTier::warm, now) ==
                ss::RequestResult::accepted);
        const auto actions = drive(machine, now);
        const std::vector<ss::Action> expected{
            ss::Action::acquire_wake_lock,  ss::Action::revoke_xochitl,
            ss::Action::arm_transition_frame, ss::Action::release_power_key,
            ss::Action::start_display_bridges, ss::Action::thaw_guest,
            ss::Action::move_phy_to_guest,  ss::Action::stop_bluez_start_bt_bridge,
            ss::Action::resume_guest,       ss::Action::restore_android_usb,
            ss::Action::release_wake_lock,
        };
        REQUIRE(actions == expected);
        REQUIRE(machine.state() == ss::State::android_active);
    }
}

void warm_panel_and_freeze_steps_are_critical() {
    // to_stock: freeze (4), display teardown (6), key ownership (9) and
    // xochitl (10) must all converge back to Android on failure.
    for (int failure = 0; failure < 12; ++failure) {
        ss::Machine machine{ss::State::android_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::stock_session, ss::SwitchTier::warm, now) ==
                ss::RequestResult::accepted);
        drive(machine, now, {failure});
        const bool critical = failure == 4 || failure == 6 || failure == 9 || failure == 10;
        REQUIRE(machine.state() == (critical ? ss::State::android_active
                                             : ss::State::stock_active));
        REQUIRE(machine.idle());
    }
    // to_android: xochitl teardown (1), panel start (4) and thaw (5).
    for (int failure = 0; failure < 11; ++failure) {
        ss::Machine machine{ss::State::stock_active, {}};
        std::uint64_t now = 100 * second;
        REQUIRE(machine.request(ss::Session::android_session, ss::SwitchTier::warm, now) ==
                ss::RequestResult::accepted);
        drive(machine, now, {failure});
        const bool critical = failure == 1 || failure == 4 || failure == 5;
        REQUIRE(machine.state() == (critical ? ss::State::stock_active
                                             : ss::State::android_active));
    }
}

void tier_falls_back_to_cold_whenever_warm_cannot_apply() {
    const ss::WarmPreconditions ready{true, true, true};
    REQUIRE(ss::effective_tier(ss::SwitchTier::warm, ready) == ss::SwitchTier::warm);
    // A cold preference is never upgraded.
    REQUIRE(ss::effective_tier(ss::SwitchTier::cold, ready) == ss::SwitchTier::cold);
    // Any missing precondition downgrades.
    REQUIRE(ss::effective_tier(ss::SwitchTier::warm, {false, true, true}) ==
            ss::SwitchTier::cold);
    REQUIRE(ss::effective_tier(ss::SwitchTier::warm, {true, false, true}) ==
            ss::SwitchTier::cold);
    REQUIRE(ss::effective_tier(ss::SwitchTier::warm, {true, true, false}) ==
            ss::SwitchTier::cold);

    REQUIRE(std::string_view{ss::tier_name(ss::SwitchTier::warm)} == "warm");
    REQUIRE(std::string_view{ss::tier_name(ss::SwitchTier::cold)} == "cold");
}

void degraded_worlds_never_take_a_warm_plan() {
    // Even with warm requested, a degraded world uses the cold sweep: there is
    // no healthy container to freeze.
    ss::Machine machine{ss::State::degraded_android, {}};
    std::uint64_t now = 100 * second;
    REQUIRE(machine.request(ss::Session::stock_session, ss::SwitchTier::warm, now) ==
            ss::RequestResult::accepted);
    const auto actions = drive(machine, now);
    bool saw_stop = false;
    for (const auto action : actions) {
        REQUIRE(action != ss::Action::freeze_guest);
        if (action == ss::Action::stop_android_stack) saw_stop = true;
    }
    REQUIRE(saw_stop);
}

void xovi_session_configuration_is_strict_and_auditable() {
    namespace xovi = rm::android::xovi;
    constexpr std::string_view library = "/home/root/xovi/xovi.so";
    constexpr std::string_view root = "/home/root/xovi/services/xochitl.service";

    REQUIRE(xovi::preference_enabled("enabled\n"));
    REQUIRE(xovi::preference_enabled("  enabled \r\n"));
    REQUIRE(!xovi::preference_enabled("disabled\n"));
    REQUIRE(!xovi::preference_enabled("true\n"));
    REQUIRE(xovi::safe_systemd_path(library));
    REQUIRE(!xovi::safe_systemd_path("home/root/xovi/xovi.so"));
    REQUIRE(!xovi::safe_systemd_path("/home/root/xovi/../evil.so"));
    REQUIRE(!xovi::safe_systemd_path("/home/root/xovi/evil\".so"));

    const auto dropin = xovi::make_dropin(library, root);
    REQUIRE(dropin.has_value());
    const std::string expected_dropin =
        "# Managed by rm-android-sessiond; do not run xovi/start on this root.\n"
        "[Service]\n"
        "Environment=\"LD_PRELOAD=/home/root/xovi/xovi.so\"\n"
        "Environment=\"XOVI_ROOT=/home/root/xovi/services/xochitl.service/\"\n"
        "Environment=\"QML_DISABLE_DISK_CACHE=1\"\n"
        "Environment=\"QML_XHR_ALLOW_FILE_WRITE=1\"\n"
        "Environment=\"QML_XHR_ALLOW_FILE_READ=1\"\n";
    REQUIRE(*dropin == expected_dropin);
    REQUIRE(dropin->find("ExecStart") == std::string::npos);
    REQUIRE(!xovi::make_dropin("/home/root/xovi/bad path.so", root).has_value());

    const std::string guard =
        "[Unit]\nConditionPathExists=/run/rm-session/xochitl-allowed\n"
        "OnFailure=\n"
        "Conflicts=rm-android-displayd.service\n"
        "After=rm-android-displayd.service\n";
    REQUIRE(xovi::guard_content_valid(guard,
            "/run/rm-session/xochitl-allowed", "rm-android-displayd.service"));
    REQUIRE(!xovi::guard_content_valid(
        "[Unit]\nConditionPathExists=/run/rm-session/xochitl-allowed\n",
        "/run/rm-session/xochitl-allowed", "rm-android-displayd.service"));
    REQUIRE(!xovi::guard_content_valid(
        "[Service]\nConditionPathExists=/run/rm-session/xochitl-allowed\n"
        "OnFailure=\nConflicts=rm-android-displayd.service\n"
        "After=rm-android-displayd.service\n",
        "/run/rm-session/xochitl-allowed", "rm-android-displayd.service"));
}

void xovi_session_runtime_evidence_is_exact() {
    namespace xovi = rm::android::xovi;
    constexpr std::string_view directory =
        "/etc/systemd/system/xochitl.service.d";
    const std::string ordinary =
        "25 1 8:1 / / rw,relatime - ext4 /dev/root rw\n";
    REQUIRE(xovi::classify_dropin_mount(ordinary, directory) ==
            xovi::DropinMount::none);
    const std::string upstream = ordinary +
        "36 25 0:32 / /etc/systemd/system/xochitl.service.d rw - tmpfs tmpfs rw\n";
    REQUIRE(xovi::classify_dropin_mount(upstream, directory) ==
            xovi::DropinMount::upstream_tmpfs);
    const std::string foreign = ordinary +
        "36 25 8:2 / /etc/systemd/system/xochitl.service.d rw - ext4 /dev/mmcblk0p3 rw\n";
    REQUIRE(xovi::classify_dropin_mount(foreign, directory) ==
            xovi::DropinMount::foreign);
    const std::string escaped = ordinary +
        "36 25 0:32 / /tmp/dropin\\040dir rw - tmpfs tmpfs rw\n";
    REQUIRE(xovi::classify_dropin_mount(escaped, "/tmp/dropin dir") ==
            xovi::DropinMount::upstream_tmpfs);

    constexpr char environment[] =
        "HOME=/home/root\0LD_PRELOAD=/home/root/xovi/xovi.so\0"
        "XOVI_ROOT=/home/root/xovi/services/xochitl.service/\0";
    const std::string_view environment_view{environment, sizeof(environment) - 1};
    REQUIRE(xovi::process_environment_matches(
        environment_view, "/home/root/xovi/xovi.so",
        "/home/root/xovi/services/xochitl.service"));
    constexpr char wrong_environment[] =
        "LD_PRELOAD=/home/root/xovi/xovi.so.extra\0"
        "XOVI_ROOT=/home/root/xovi/services/xochitl.service/\0";
    REQUIRE(!xovi::process_environment_matches(
        std::string_view{wrong_environment, sizeof(wrong_environment) - 1},
        "/home/root/xovi/xovi.so", "/home/root/xovi/services/xochitl.service"));

    const std::string maps =
        "7f000000-7f010000 r-xp 00000000 00:01 12 /home/root/xovi/xovi.so\n";
    REQUIRE(xovi::process_maps_library(maps, "/home/root/xovi/xovi.so"));
    REQUIRE(!xovi::process_maps_library(
        "7f000000-7f010000 r-xp 00000000 00:01 12 /home/root/xovi/xovi.so.old\n",
        "/home/root/xovi/xovi.so"));
}
} // namespace

int main() {
    switch_to_stock_emits_the_documented_sequence();
    switch_to_android_emits_the_documented_sequence();
    every_plan_brackets_with_the_wake_lock();
    forward_failure_converges_to_the_origin();
    recovery_failure_degrades_and_retries_toward_android();
    recovery_owner_teardown_failure_never_starts_the_target();
    requests_are_rate_limited_and_exclusive();
    degraded_requests_use_the_sweep_plans();
    reconcile_maps_every_observed_world();
    request_parsing_is_strict();
    unified_freezer_state_is_read_strictly();
    unified_freeze_request_is_read_strictly();
    warm_plans_freeze_instead_of_stopping_the_container();
    warm_panel_and_freeze_steps_are_critical();
    tier_falls_back_to_cold_whenever_warm_cannot_apply();
    degraded_worlds_never_take_a_warm_plan();
    xovi_session_configuration_is_strict_and_auditable();
    xovi_session_runtime_evidence_is_exact();
    press_classifier_matches_the_power_broker();
    double_press_needs_two_releases_inside_the_window();
    names_are_stable_for_the_state_file();
    std::puts("sessiond tests passed");
    return 0;
}
