// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/cpu_boost.hpp"
#include "rm_android/color_adjustment.hpp"
#include "rm_android/control_auth.hpp"
#include "rm_android/deferred_activity.hpp"
#include "rm_android/display_policy.hpp"
#include "rm_android/display_snapshot.hpp"
#include "rm_android/display_tuning.hpp"
#include "rm_android/finger_feedback.hpp"
#include "rm_android/hall_policy.hpp"
#include "rm_android/ink_state.hpp"
#include "rm_android/input_transform.hpp"
#include "rm_android/json_rpc.hpp"
#include "rm_android/activity_refresh.hpp"
#include "rm_android/motion_mode.hpp"
#include "rm_android/performance_metrics.hpp"
#include "rm_android/reader_refresh.hpp"
#include "rm_android/sleep_protocol.hpp"
#include "rm_android/standby_image.hpp"
#include "rm_android/settled_refresh.hpp"
#include "rm_android/tile_diff.hpp"
#include "rm_android/touch_gesture.hpp"
#include "rm_android/usb_protocol.hpp"

#include <cstddef>
#include <array>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}
}

int main() {
    using namespace rm::android;
    {
        const std::vector<gid_t> eink{kHostControlGroup, kHostEinkGroup};
        const std::vector<gid_t> power{kHostControlGroup, kHostPowerGroup};
        const std::vector<gid_t> metrics{kHostControlGroup, kHostMetricsGroup};
        const std::vector<gid_t> hal{kHostControlGroup, kHostHalGroup};
        const auto peer = [](uid_t uid, const std::vector<gid_t>& groups,
                             bool host_namespace = false) {
            LocalPeerIdentity identity;
            identity.uid = uid;
            identity.primary_gid = uid;
            identity.same_pid_namespace = host_namespace;
            identity.supplementary_groups = groups;
            return identity;
        };
        check(authorize_local_uid(peer(1000, {}), 1000) &&
                  !authorize_local_uid(peer(1001, {}), 1000) &&
                  !authorize_local_uid(peer(0, {}, false), 1000) &&
                  authorize_local_uid(peer(0, {}, true), 1000),
              "production frame authorization rejects other UIDs and guest root");
        check(authorize_host_control_method(peer(10123, eink),
                                            "eink.setPolicy") &&
                  !authorize_host_control_method(peer(10123, eink),
                                                 "power.off") &&
                  authorize_host_control_method(peer(10124, power),
                                                "power.off") &&
                  !authorize_host_control_method(peer(10124, power),
                                                 "standby.setImage") &&
                  authorize_host_control_method(peer(10125, metrics),
                                                "display.getMetrics") &&
                  !authorize_host_control_method(peer(10125, metrics),
                                                 "display.getTuning") &&
                  authorize_host_control_method(peer(1000, hal),
                                                "power.setMode") &&
                  !authorize_host_control_method(peer(1000, eink),
                                                 "eink.setPolicy") &&
                  authorize_host_control_method(peer(0, {}, true), "power.off") &&
                  !authorize_host_control_method(peer(0, {}, false), "power.off"),
              "host broker enforces per-caller roles and fails legacy system UID closed");
        check(authorize_host_control_method(peer(10124, power), "power.reboot") &&
                  authorize_host_control_method(peer(10124, power), "power.rebootStock") &&
                  !authorize_host_control_method(peer(10123, eink), "power.reboot") &&
                  !authorize_host_control_method(peer(10123, eink), "power.rebootStock"),
              "power.reboot and its legacy alias require the power role");
    }
    {
        LocalPeerIdentity identity;
        identity.uid = 10123;
        identity.primary_gid = 10123;
        identity.supplementary_groups = {kHostControlGroup, kHostInkGroup};
        constexpr std::array ink_groups{kHostControlGroup, kHostInkGroup};
        constexpr std::array power_groups{kHostControlGroup, kHostPowerGroup};
        check(authorize_local_peer(identity, ink_groups) &&
                  !authorize_local_peer(identity, power_groups),
              "local peer authorization requires every requested role group");

        int sockets[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0,
              "local peer credential test socketpair is created");
        if (sockets[0] >= 0 && sockets[1] >= 0) {
            LocalPeerIdentity actual;
            check(read_local_peer_identity(sockets[0], actual) &&
                      actual.uid == ::getuid() && actual.primary_gid == ::getgid() &&
                      actual.same_pid_namespace,
                  "local peer identity comes from kernel connection credentials");
            ::close(sockets[0]);
            ::close(sockets[1]);
        }
    }
    {
        char directory_template[] = "/tmp/rm-standby-image-test-XXXXXX";
        const char* made = ::mkdtemp(directory_template);
        check(made != nullptr, "standby-image test directory is created");
        if (made != nullptr) {
            const std::filesystem::path root(made);
            const auto source = root / "upload.raw";
            const auto destination = root / "persistent" / "standby.raw";
            constexpr std::size_t expected = 4096;
            std::vector<char> first(expected, static_cast<char>(0x35));
            {
                std::ofstream output(source, std::ios::binary);
                output.write(first.data(), static_cast<std::streamsize>(first.size()));
            }
            std::string standby_error;
            check(copy_standby_frame_atomic(source.string(), destination.string(),
                                            expected, 0600, standby_error) &&
                      standby_frame_has_exact_size(destination.string(), expected) &&
                      !std::filesystem::exists(destination.string() + ".next"),
                  "standby image is atomically promoted at the exact size");
            struct stat destination_state {};
            check(::stat(destination.c_str(), &destination_state) == 0 &&
                      (destination_state.st_mode & 0777) == 0600,
                  "persistent standby image is owner-only");

            std::vector<char> second(expected, static_cast<char>(0x7a));
            {
                std::ofstream output(source, std::ios::binary | std::ios::trunc);
                output.write(second.data(), static_cast<std::streamsize>(second.size()));
            }
            standby_error.clear();
            check(copy_standby_frame_atomic(source.string(), destination.string(),
                                            expected, 0644, standby_error),
                  "standby image can be replaced atomically");
            std::vector<char> installed(expected);
            {
                std::ifstream input(destination, std::ios::binary);
                input.read(installed.data(), static_cast<std::streamsize>(installed.size()));
            }
            check(installed == second &&
                      ::stat(destination.c_str(), &destination_state) == 0 &&
                      (destination_state.st_mode & 0777) == 0644,
                  "replacement content and preview permissions are exact");

            {
                std::ofstream output(source, std::ios::binary | std::ios::trunc);
                output.write(first.data(), static_cast<std::streamsize>(first.size() - 1));
            }
            standby_error.clear();
            check(!copy_standby_frame_atomic(source.string(), destination.string(),
                                             expected, 0600, standby_error),
                  "short standby uploads are rejected");
            installed.assign(expected, 0);
            {
                std::ifstream input(destination, std::ios::binary);
                input.read(installed.data(), static_cast<std::streamsize>(installed.size()));
            }
            check(installed == second,
                  "a rejected upload cannot damage the selected standby image");
            standby_error.clear();
            check(remove_standby_frame(destination.string(), standby_error) &&
                      remove_standby_frame(destination.string(), standby_error) &&
                      !std::filesystem::exists(destination),
                  "clearing a standby image is durable and idempotent");
            std::filesystem::remove_all(root);
        }
    }
    {
        std::vector<std::byte> canonical(
            static_cast<std::size_t>(kDisplayStride) * kDisplayHeight);
        const auto write_pixel = [&](std::uint32_t x, std::uint32_t y,
                                     std::uint32_t word) {
            std::memcpy(canonical.data() + static_cast<std::size_t>(y) *
                            kDisplayStride + x * kBytesPerPixel,
                        &word, sizeof(word));
        };
        write_pixel(10, 20, 0xffff0000U); // red in XRGB canonical
        write_pixel(11, 20, 0xff00ff00U); // green
        write_pixel(10, 21, 0xff0000ffU); // blue
        write_pixel(11, 21, 0xffffffffU); // white
        DisplaySnapshotRequestWire request{
            kDisplaySnapshotMagic, kDisplaySnapshotVersion,
            static_cast<std::uint16_t>(sizeof(DisplaySnapshotRequestWire)),
            10, 20, 2, 2, 2, 2};
        std::vector<std::byte> snapshot;
        std::string snapshot_error;
        check(make_display_snapshot_rgb565(canonical, PixelFormat::xrgb8888,
                                           request, snapshot, snapshot_error) &&
                  snapshot.size() == 8 &&
                  std::to_integer<std::uint8_t>(snapshot[0]) == 0x00 &&
                  std::to_integer<std::uint8_t>(snapshot[1]) == 0xf8 &&
                  std::to_integer<std::uint8_t>(snapshot[2]) == 0xe0 &&
                  std::to_integer<std::uint8_t>(snapshot[3]) == 0x07 &&
                  std::to_integer<std::uint8_t>(snapshot[4]) == 0x1f &&
                  std::to_integer<std::uint8_t>(snapshot[5]) == 0x00 &&
                  std::to_integer<std::uint8_t>(snapshot[6]) == 0xff &&
                  std::to_integer<std::uint8_t>(snapshot[7]) == 0xff,
              "canonical snapshot returns exact little-endian RGB565 pixels");
        request.x = -1;
        check(!make_display_snapshot_rgb565(canonical, PixelFormat::xrgb8888,
                                            request, snapshot, snapshot_error),
              "canonical snapshot rejects an off-panel crop");
    }
    const SettledRefreshRequest full_refresh_request{
        41, SettledRefreshKind::full_panel,
        {0, 0, static_cast<std::int32_t>(kDisplayWidth),
         static_cast<std::int32_t>(kDisplayHeight)}};
    const auto parsed_full_refresh = parse_settled_refresh_request(
        serialize_settled_refresh_request(full_refresh_request));
    check(parsed_full_refresh && *parsed_full_refresh == full_refresh_request,
          "settled full refresh request round-trips");
    const auto region_refresh_y = static_cast<std::int32_t>(kDisplayHeight / 2U);
    const SettledRefreshRequest region_refresh_request{
        42, SettledRefreshKind::mono_quality_region,
        {0, region_refresh_y, static_cast<std::int32_t>(kDisplayWidth),
         static_cast<std::int32_t>(kDisplayHeight) - region_refresh_y}};
    const auto parsed_region_refresh = parse_settled_refresh_request(
        serialize_settled_refresh_request(region_refresh_request));
    check(parsed_region_refresh && *parsed_region_refresh == region_refresh_request,
          "settled overlay refresh preserves its bounded clean region");
    const auto endpoint_refresh_y =
        static_cast<std::int32_t>((kDisplayHeight * 3U) / 4U);
    const SettledRefreshRequest full_region_refresh_request{
        43, SettledRefreshKind::full_panel_region_endpoint,
        {0, endpoint_refresh_y, static_cast<std::int32_t>(kDisplayWidth),
         static_cast<std::int32_t>(kDisplayHeight) - endpoint_refresh_y}};
    const auto parsed_full_region_refresh = parse_settled_refresh_request(
        serialize_settled_refresh_request(full_region_refresh_request));
    check(parsed_full_region_refresh &&
              *parsed_full_region_refresh == full_region_refresh_request,
          "full-panel overlay clean preserves its activity-scoping region");
    check(!parse_settled_refresh_request(
              "v1 44 mono-quality-region 0 0 99999 99999\n") &&
              !parse_settled_refresh_request(
                  "v1 45 full-region-endpoint -1 0 100 100\n") &&
              !parse_settled_refresh_request("v1 0 full\n") &&
              !parse_settled_refresh_request("v1 46 full trailing\n"),
          "malformed or off-panel settled refresh requests are rejected");
    const std::vector<Rect> outside_region{
        {0, 0, static_cast<std::int32_t>(kDisplayWidth), 100},
        {0, static_cast<std::int32_t>(kDisplayHeight),
         static_cast<std::int32_t>(kDisplayWidth), 40}};
    const std::vector<Rect> crossing_region{
        {0, region_refresh_y - 1, static_cast<std::int32_t>(kDisplayWidth), 2}};
    check(!damage_intersects_region(outside_region, region_refresh_request.region) &&
              damage_intersects_region(crossing_region, region_refresh_request.region),
          "settled region activity ignores outside and edge-adjacent frame damage");
    check(completed_full_refresh_subsumes_settled_request(
              SettledRefreshKind::full_panel, 100, 120, 130) &&
              completed_full_refresh_subsumes_settled_request(
                  SettledRefreshKind::full_panel_region_endpoint, 100, 120, 130) &&
              !completed_full_refresh_subsumes_settled_request(
                  SettledRefreshKind::full_panel_region_endpoint, 100, 0, 130) &&
              !completed_full_refresh_subsumes_settled_request(
                  SettledRefreshKind::full_panel, 100, 140, 130) &&
              !completed_full_refresh_subsumes_settled_request(
                  SettledRefreshKind::mono_quality_region, 100, 120, 130),
          "only a newer whole-panel completion after required activity subsumes a settled full request");
    check(startup_clean_subsumes_home_refresh(
              SettledRefreshKind::full_panel, 105, 77, 100, 77, 10) &&
              !startup_clean_subsumes_home_refresh(
                  SettledRefreshKind::full_panel, 111, 77, 100, 77, 10) &&
              !startup_clean_subsumes_home_refresh(
                  SettledRefreshKind::full_panel, 105, 78, 100, 77, 10) &&
              !startup_clean_subsumes_home_refresh(
                  SettledRefreshKind::full_panel_region_endpoint,
                  105, 77, 100, 77, 10) &&
              !startup_clean_subsumes_home_refresh(
                  SettledRefreshKind::full_panel, 99, 77, 100, 77, 10),
          "startup Home clean suppresses one immediate unchanged endpoint regardless of request ordering");
    check(!settled_refresh_waits_for_terminal_owner(
              false, false, false, false, false, false) &&
              settled_refresh_waits_for_terminal_owner(
                  true, false, false, false, false, false) &&
              settled_refresh_waits_for_terminal_owner(
                  false, true, false, false, false, false) &&
              settled_refresh_waits_for_terminal_owner(
                  false, false, true, false, false, false) &&
              settled_refresh_waits_for_terminal_owner(
                  false, false, false, true, false, false) &&
              settled_refresh_waits_for_terminal_owner(
                  false, false, false, false, true, false) &&
              settled_refresh_waits_for_terminal_owner(
                  false, false, false, false, false, true),
          "settled requests yield to every existing terminal-clean owner");

    ForegroundPolicySignal foreground_signal;
    check(parse_foreground_policy_signal(
              serialize_foreground_policy_signal(
                  PolicyOverride::color, 42, true, 84, 126, 7),
              foreground_signal) &&
              foreground_signal.mode == PolicyOverride::color &&
              foreground_signal.activity_generation == 42 &&
              foreground_signal.has_activity_generation &&
              foreground_signal.cold_start &&
              foreground_signal.component_generation == 84 &&
              foreground_signal.has_component_generation &&
              foreground_signal.transition_generation == 126 &&
              foreground_signal.has_transition_generation &&
              foreground_signal.reader_pages == 7 &&
              foreground_signal.has_reader_pages,
          "foreground policy signal separates launch, component, and transition edges");
    check(parse_foreground_policy_signal("color\n", foreground_signal) &&
              foreground_signal.mode == PolicyOverride::color &&
              foreground_signal.activity_generation == 0 &&
              !foreground_signal.has_activity_generation &&
              !foreground_signal.cold_start &&
              foreground_signal.component_generation == 0 &&
              !foreground_signal.has_component_generation &&
              foreground_signal.transition_generation == 0 &&
              !foreground_signal.has_transition_generation &&
              !foreground_signal.has_reader_pages,
          "legacy one-line display policy remains compatible");
    check(parse_foreground_policy_signal(
              serialize_foreground_policy_signal(PolicyOverride::color, 0),
              foreground_signal) &&
              foreground_signal.activity_generation == 0 &&
              foreground_signal.has_activity_generation &&
              foreground_signal.component_generation == 0 &&
              foreground_signal.has_component_generation &&
              foreground_signal.transition_generation == 0 &&
              foreground_signal.has_transition_generation &&
              foreground_signal.reader_pages == 0 &&
              foreground_signal.has_reader_pages,
          "a picker-only mode update is distinct from a legacy activity edge");
    check(parse_foreground_policy_signal(
              serialize_foreground_policy_signal(
                  PolicyOverride::color_full_gpu_ghost, 80),
              foreground_signal) &&
              foreground_signal.mode == PolicyOverride::color_full_gpu_ghost &&
              foreground_signal.activity_generation == 80,
          "unfiltered GPU/GhostControl mode survives the foreground policy signal");
    check(!parse_foreground_policy_signal("not-a-mode\n", foreground_signal),
          "invalid foreground policy signal is rejected");
    check(!override_transition_requires_repaint(PolicyOverride::color,
                                                PolicyOverride::color) &&
              !override_transition_requires_repaint(PolicyOverride::color,
                                                     PolicyOverride::color) &&
              !override_transition_requires_repaint(PolicyOverride::color,
                                                     PolicyOverride::color) &&
              !override_transition_requires_repaint(PolicyOverride::color,
                                                     PolicyOverride::color) &&
              !override_transition_requires_repaint(PolicyOverride::color,
                                                     PolicyOverride::color) &&
              !override_transition_requires_repaint(PolicyOverride::color,
                                                     PolicyOverride::color) &&
              override_transition_requires_repaint(
                  PolicyOverride::color,
                  PolicyOverride::color_full_gpu_ghost) &&
              override_transition_requires_repaint(
                  PolicyOverride::color_full_gpu_ghost,
                  PolicyOverride::color) &&
              override_transition_requires_repaint(PolicyOverride::mono_quality,
                                                   PolicyOverride::color) &&
              override_transition_requires_repaint(PolicyOverride::automatic,
                                                   PolicyOverride::color),
          "only color-family policy edges reuse the canonical differ baseline");
    check(!override_transition_requires_reset(PolicyOverride::color_full_gpu_ghost,
                                              PolicyOverride::color) &&
              !override_transition_requires_reset(PolicyOverride::color_full_gpu_ghost,
                                                 PolicyOverride::mono_quality) &&
              override_transition_requires_reset(PolicyOverride::color,
                                                 PolicyOverride::color_full_gpu_ghost) &&
              override_transition_requires_reset(PolicyOverride::mono_quality,
                                                 PolicyOverride::color_full_gpu_ghost) &&
              !override_transition_requires_reset(PolicyOverride::mono_quality,
                                                 PolicyOverride::color) &&
              !override_transition_requires_reset(PolicyOverride::color,
                                                 PolicyOverride::mono_fast) &&
              !override_transition_requires_reset(PolicyOverride::color,
                                                  PolicyOverride::color) &&
              !override_transition_requires_reset(PolicyOverride::color_full_gpu_ghost,
                                                  PolicyOverride::color_full_gpu_ghost),
          "only entering Color #6 drops the canonical RGB baseline");
    check(!mode_transition_completion_serves(
              PolicyOverride::mono_quality, UpdateMode::mono_quality, true,
              true) &&
              !mode_transition_completion_serves(
                  PolicyOverride::mono_quality, UpdateMode::color_full, false,
                  true) &&
              !mode_transition_completion_serves(
                  PolicyOverride::mono_quality, UpdateMode::color_full, true,
                  false) &&
              mode_transition_completion_serves(
                  PolicyOverride::mono_quality, UpdateMode::color_full, true,
                  true) &&
              mode_transition_completion_serves(
                  PolicyOverride::color, UpdateMode::color, false, true),
          "mono-clean mode transitions require one whole-panel grayscale "
          "pigment cleanup");

    ReaderRefreshLedger reader_refresh({100, 10, 50});
    reader_refresh.begin(2, 9, 100);
    check(!reader_refresh.observe_candidate(100, 110, 100, 1) &&
              !reader_refresh.baseline_ready(),
          "a pre-profile reader completion cannot establish a baseline");
    check(!reader_refresh.observe_candidate(100, 111, 101, 1) &&
              reader_refresh.baseline_ready() &&
              reader_refresh.pages_since_clean() == 0,
          "the first accepted reader page establishes only the baseline");
    check(!reader_refresh.observe_candidate(100, 120, 102, 1) &&
              reader_refresh.pages_since_clean() == 0,
          "multiple large frames from one interaction count as one page");
    check(!reader_refresh.observe_candidate(100, 130, 103, 2) &&
              reader_refresh.pages_since_clean() == 1 &&
              reader_refresh.observe_candidate(100, 140, 104, 3) &&
              reader_refresh.pages_since_clean() == 2,
          "distinct accepted page interactions reach the configured cadence");
    check(!reader_refresh.settled(149, false, false) &&
              reader_refresh.settled(150, false, false) &&
              !reader_refresh.settled(150, true, false) &&
              !reader_refresh.settled(150, false, true),
          "reader cleanup waits for quiet input and panel state");
    reader_refresh.mark_pending();
    check(reader_refresh.pending() && reader_refresh.revoke_pending_cleanup() &&
              reader_refresh.due(),
          "a canceled reader cleanup becomes payable again");
    reader_refresh.mark_pending();
    reader_refresh.record_clean(151, 100);
    check(reader_refresh.pending(),
          "an old cleanup cannot pay a newer reader profile");
    reader_refresh.record_clean(151, 105);
    check(!reader_refresh.pending() && reader_refresh.pages_since_clean() == 0,
          "a current whole-panel cleanup pays reader page debt");

    ActivityRefreshLedger activity_refresh({100, 100, 3, 2});
    activity_refresh.begin(7, 100);
    activity_refresh.observe_content(100, 101, 100);
    check(activity_refresh.changed_pixels() == 0,
          "a pre-foreground panel completion cannot create activity debt");
    activity_refresh.observe_content(60, 102, 101);
    check(!activity_refresh.ready(1'000, false, false, true),
          "elapsed time alone cannot earn an activity refresh");
    activity_refresh.observe_content(40, 110, 103);
    check(activity_refresh.settled(113, false, false) &&
              !activity_refresh.ready(112, false, false, true) &&
              activity_refresh.ready(113, false, false, true),
          "earned screen damage reaches an endpoint before canonical readiness");
    check(!activity_refresh.ready(113, true, false, true) &&
              !activity_refresh.ready(113, false, true, true) &&
              !activity_refresh.ready(113, false, false, false) &&
              !activity_refresh.ready(113, false, false, true, true),
          "input, panel work, missing canonical pixels, and an in-flight frame block refresh");
    activity_refresh.mark_pending();
    check(!activity_refresh.ready(1'000, false, false, true),
          "a pending activity refresh suppresses duplicates");
    activity_refresh.record_clean(114, 100);
    check(activity_refresh.pending(),
          "an old full refresh cannot serve a newer foreground generation");
    activity_refresh.record_clean(114, 104);
    check(!activity_refresh.pending() && activity_refresh.changed_pixels() == 0 &&
              activity_refresh.waiting_for_interaction(),
          "a completed current-generation full refresh pays and closes launch debt");
    activity_refresh.observe_content(100, 116, 105);
    check(!activity_refresh.earned(),
          "continued background painting cannot earn repeated launch flashes");
    check(activity_refresh.rearm_after_interaction(115),
          "a new tap explicitly rearms in-app activity debt");
    activity_refresh.observe_content(100, 116, 116);
    check(!activity_refresh.ready(118, false, false, true) &&
              activity_refresh.ready(119, false, false, true),
          "tap-earned cleans use screen quiet rather than the old repeat timer");
    activity_refresh.begin(8, 200);
    check(activity_refresh.generation() == 8 &&
              activity_refresh.changed_pixels() == 0 &&
              !activity_refresh.pending(),
          "a new foreground edge starts an independent screen-activity ledger");

    ActivityRefreshLedger complete_scan_regions({100, 100, 3, 3});
    complete_scan_regions.begin(76, 500, true);
    for (std::uint64_t i = 1; i <= 5; ++i)
        complete_scan_regions.observe_content(60, 500 + i, 500 + i);
    check(complete_scan_regions.changed_pixels() == 300 &&
              complete_scan_regions.substantive_presents() == 0 &&
              !complete_scan_regions.earned(),
          "Color #6 keeps the individually-substantive cold-stage rule");

    activity_refresh.cancel();
    check(!activity_refresh.active() &&
              !activity_refresh.ready(1'000, false, false, true),
          "leaving colour-full mode cancels its activity ledger");

    check(foreground_signal_edge_ns(900, 1'000) == 900 &&
              foreground_signal_edge_ns(1'100, 1'000) == 1'000 &&
              foreground_signal_edge_ns(0, 1'000) == 1'000,
          "foreground generations preserve published ordering but cannot point into the future");

    ActivityRefreshLedger delayed_signal({100, 100, 3, 3});
    delayed_signal.begin(80, foreground_signal_edge_ns(900, 1'000), true);
    delayed_signal.observe_content(100, 1'050, 950);
    check(delayed_signal.changed_pixels() == 100 &&
              delayed_signal.substantive_presents() == 1,
          "a frame admitted after publication but before signal parsing belongs to the cold launch");

    ActivityRefreshLedger foreground_activity;
    foreground_activity.begin(10, 400);
    const auto default_initial_activity_pixels =
        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * 75U / 100U;
    check(!foreground_activity.earned() &&
              foreground_activity.required_pixels() == default_initial_activity_pixels,
          "a foreground edge requires a substantive launch redraw");
    foreground_activity.observe_content(default_initial_activity_pixels - 1U, 401, 401);
    check(!foreground_activity.earned(),
          "a splash-sized foreground update cannot earn an early clean");
    foreground_activity.observe_content(1, 402, 402);
    check(foreground_activity.earned(),
          "cumulative substantive foreground activity earns the launch clean");

    ActivityRefreshLedger launch_then_read({200, 100, 3, 2});
    launch_then_read.begin(9, 300);
    launch_then_read.observe_content(100, 302, 301);
    check(!launch_then_read.earned() &&
              launch_then_read.required_pixels() == 200,
          "a configured launch threshold still rejects insufficient activity");
    launch_then_read.observe_content(100, 304, 303);
    check(launch_then_read.ready(307, false, false, true),
          "configured cumulative launch activity earns the first foreground clean");
    launch_then_read.mark_pending();
    launch_then_read.record_clean(308, 304);
    check(launch_then_read.rearm_after_interaction(308),
          "a page turn rearms the post-launch threshold");
    launch_then_read.observe_content(100, 309, 309);
    check(launch_then_read.required_pixels() == 100 &&
              launch_then_read.ready(312, false, false, true),
          "later reading activity returns to the one-panel debt threshold");

    ActivityRefreshLedger flicker_reduced_activity({100, 100, 3, 2});
    flicker_reduced_activity.begin(91, 320, false, 150, 200);
    flicker_reduced_activity.observe_content(149, 321, 321);
    check(!flicker_reduced_activity.earned() &&
              flicker_reduced_activity.required_pixels() == 150,
          "flicker-reduced foreground activity keeps its wider launch budget");
    flicker_reduced_activity.observe_content(1, 322, 322);
    check(flicker_reduced_activity.earned(),
          "flicker-reduced loading debt still earns a terminal clean");
    flicker_reduced_activity.mark_pending(323);
    flicker_reduced_activity.record_clean(324, 323);
    check(flicker_reduced_activity.rearm_after_interaction(324),
          "flicker-reduced activity can rearm after a semantic interaction");
    flicker_reduced_activity.observe_content(199, 325, 325);
    check(!flicker_reduced_activity.earned() &&
              flicker_reduced_activity.required_pixels() == 200,
          "flicker-reduced repeat activity keeps its two-panel budget");
    flicker_reduced_activity.observe_content(1, 326, 326);
    check(flicker_reduced_activity.earned(),
          "the wider repeat budget remains damage-driven rather than timer-driven");

    ActivityRefreshLedger cold_launch({100, 100, 3, 3});
    cold_launch.begin(11, 500, true);
    cold_launch.observe_content(100, 501, 501);
    check(!cold_launch.earned() && cold_launch.substantive_presents() == 1,
          "the first ready-looking cold surface remains provisional");
    cold_launch.observe_content(25, 502, 502);
    check(!cold_launch.earned(),
          "small cold-load churn cannot impersonate the second surface stage");
    cold_launch.observe_content(100, 503, 503);
    check(!cold_launch.earned() && cold_launch.substantive_presents() == 2,
          "a second ready-looking cold surface is still provisional");
    cold_launch.observe_content(100, 504, 504);
    check(cold_launch.earned() && cold_launch.substantive_presents() == 3,
          "a third substantive cold transaction earns the launch clean");
    check(cold_launch.discard_interaction() == false,
          "a drag before the first clean does not discard cold launch evidence");

    ActivityRefreshLedger component_chain({100, 100, 3, 3});
    component_chain.begin(20, 800, true);
    component_chain.observe_content(100, 801, 801);
    component_chain.observe_content(100, 802, 802);
    check(component_chain.continue_after_transition(21, 803) &&
              component_chain.generation() == 21 &&
              component_chain.cold_start() &&
              component_chain.substantive_presents() == 2 &&
              component_chain.last_content_ns() == 0,
          "an internal Activity transition preserves cold launch evidence");
    component_chain.observe_content(100, 804, 804);
    check(component_chain.ready(807, false, false, true),
          "the continued cold launch settles only after new component content");
    component_chain.mark_pending(805);
    component_chain.observe_content(100, 807, 806);
    check(component_chain.continue_after_transition(22, 808) &&
              !component_chain.pending() &&
              component_chain.changed_pixels() == 400 &&
              component_chain.substantive_presents() == 4 &&
              component_chain.last_content_ns() == 0,
          "a newer component revokes a pending endpoint without forgiving debt");
    component_chain.record_clean(809, 805);
    check(!component_chain.waiting_for_interaction(),
          "a pre-component full completion cannot close the continued launch");
    component_chain.observe_content(1, 810, 809);
    check(component_chain.ready(813, false, false, true),
          "continued debt still requires a post-transition content frame");
    component_chain.mark_pending(811);
    component_chain.record_clean(812, 811);
    check(component_chain.waiting_for_interaction() &&
              component_chain.rearm_after_interaction(813, 23) &&
              component_chain.generation() == 23,
          "a semantic post-launch component can rearm with its own generation");

    ActivityRefreshLedger early_transition({100, 100, 3, 2});
    early_transition.begin(30, 900, false);
    early_transition.observe_content(100, 901, 901);
    check(early_transition.ready(904, false, false, true),
          "an old foreground endpoint can initially be ready");
    early_transition.mark_pending(902);
    early_transition.observe_content(50, 903, 903);
    check(early_transition.suspend_for_transition(904) &&
              early_transition.awaiting_transition() &&
              !early_transition.pending() &&
              early_transition.changed_pixels() == 150 &&
              !early_transition.ready(1'000, false, false, true),
          "an early task transition revokes the stale endpoint without forgiving debt");
    early_transition.observe_content(100, 905, 905);
    check(!early_transition.ready(1'000, false, false, true),
          "screen churn alone cannot release the task-transition gate");
    check(early_transition.continue_after_transition(31, 906) &&
              !early_transition.awaiting_transition() &&
              early_transition.last_content_ns() == 0,
          "the authoritative component edge releases the transition gate");
    early_transition.observe_content(1, 907, 907);
    check(early_transition.ready(910, false, false, true),
          "a continued task still requires content after its authoritative edge");

    TransitionDepositWindow transition_deposit;
    check(!transition_deposit.begin(40, 1'000, 0) &&
              !transition_deposit.active(1'000),
          "zero transition-deposit duration is a complete runtime rollback");
    check(transition_deposit.begin(41, 1'000, 250) &&
              transition_deposit.generation() == 41 &&
              transition_deposit.active(1'000) &&
              transition_deposit.active(1'249) &&
              !transition_deposit.active(1'250),
          "the early foreground deposit is bounded by its event deadline");
    transition_deposit.clear();
    check(!transition_deposit.active(1'100) &&
              transition_deposit.generation() == 0,
          "an authoritative foreground edge closes the provisional deposit");

    ActivityRefreshLedger queued_post_clean({100, 100, 3, 2});
    queued_post_clean.begin(12, 600, true);
    queued_post_clean.observe_content(100, 601, 601);
    queued_post_clean.observe_content(100, 602, 602);
    check(queued_post_clean.earned(),
          "the configured cold endpoint earns before its exact capture");
    queued_post_clean.mark_pending(603);
    queued_post_clean.observe_content(100, 605, 604);
    queued_post_clean.record_clean(606, 603);
    check(queued_post_clean.waiting_for_interaction() &&
              queued_post_clean.changed_pixels() == 100 &&
              queued_post_clean.required_pixels() == 100 &&
              !queued_post_clean.earned(),
          "a frame queued behind a clean remains dormant physical debt");
    queued_post_clean.observe_content(100, 607, 607);
    check(queued_post_clean.changed_pixels() == 200 &&
              !queued_post_clean.ready(1'000, false, false, true),
          "post-clean frame activity cannot manufacture a second launch flash");
    check(queued_post_clean.rearm_after_interaction(608, 14) &&
              queued_post_clean.generation() == 14 &&
              queued_post_clean.changed_pixels() == 200 &&
              queued_post_clean.last_content_ns() == 0,
          "a later semantic interaction releases retained pigment debt");
    queued_post_clean.observe_content(1, 609, 609);
    check(queued_post_clean.ready(612, false, false, true),
          "released post-clean debt still requires new component content");

    ActivityRefreshLedger completed_post_clean({100, 100, 3, 2});
    completed_post_clean.begin(13, 700, true);
    completed_post_clean.observe_content(100, 701, 701);
    completed_post_clean.observe_content(100, 702, 702);
    completed_post_clean.record_clean(703, 703);
    completed_post_clean.observe_content(99, 704, 704);
    completed_post_clean.observe_content(100, 705, 705);
    check(completed_post_clean.waiting_for_interaction() &&
              completed_post_clean.changed_pixels() == 199 &&
              !completed_post_clean.earned(),
          "even a late near-full renderer remains dormant without an app edge");

    ColorAdjustment color;
    color.brightness = 500;
    color.contrast = 1;
    color.gamma = 999;
    color.hue = -999;
    const auto sanitized_color = sanitize_color_adjustment(color);
    check(sanitized_color.brightness == 50 && sanitized_color.contrast == 50 &&
              sanitized_color.gamma == 200 && sanitized_color.hue == -180,
          "colour adjustment clamps every wire value");
    ColorAdjustment round_trip_color;
    round_trip_color.brightness = -12;
    round_trip_color.saturation = 137;
    round_trip_color.temperature = 24;
    round_trip_color.blue = 88;
    check(parse_color_adjustment(serialize_color_adjustment(round_trip_color)) ==
              round_trip_color,
          "colour adjustment round-trips through the host file");
    struct ColorFieldCase {
        const char* name;
        std::int32_t ColorAdjustment::*member;
        std::int32_t minimum;
        std::int32_t maximum;
    };
    for (const auto& field : std::array<ColorFieldCase, 10>{{
             {"brightness", &ColorAdjustment::brightness, -50, 50},
             {"contrast", &ColorAdjustment::contrast, 50, 150},
             {"gamma", &ColorAdjustment::gamma, 50, 200},
             {"saturation", &ColorAdjustment::saturation, 0, 200},
             {"hue", &ColorAdjustment::hue, -180, 180},
             {"temperature", &ColorAdjustment::temperature, -100, 100},
             {"tint", &ColorAdjustment::tint, -100, 100},
             {"red", &ColorAdjustment::red, 50, 150},
             {"green", &ColorAdjustment::green, 50, 150},
             {"blue", &ColorAdjustment::blue, 50, 150},
         }}) {
        for (const auto wire : std::array<std::int64_t, 12>{
                 std::numeric_limits<std::int64_t>::min(),
                 std::numeric_limits<std::int64_t>::max(),
                 std::numeric_limits<std::int32_t>::min(),
                 std::numeric_limits<std::int32_t>::max(),
                 -4'294'967'301LL, 4'294'967'301LL,
                 field.minimum - 1, field.minimum, field.minimum + 1,
                 field.maximum - 1, field.maximum, field.maximum + 1}) {
            const auto json = std::string("{\"") + field.name + "\":" +
                              std::to_string(wire) + "}";
            auto expected = round_trip_color;
            expected.*(field.member) = static_cast<std::int32_t>(
                std::clamp<std::int64_t>(wire, field.minimum, field.maximum));
            check(apply_color_adjustment_json(round_trip_color, json) == expected,
                  "colour RPC clamps int64 values before narrowing and preserves other fields");
        }
    }
    check(apply_color_adjustment_json(round_trip_color,
              R"({"brightness":null,"gamma":"bad","hue":9223372036854775808})") ==
              round_trip_color,
          "non-integer and int64-overflow colour fields preserve saved values");
    const ColorTransform neutral_color;
    check(neutral_color.color_is_neutral() && neutral_color.mono_is_neutral() &&
              neutral_color.mono(255, 255, 255) == 255,
          "neutral colour adjustment retains the fast paths");
    ColorAdjustment bright_color;
    bright_color.brightness = 25;
    check(ColorTransform(bright_color).color(80, 80, 80)[0] > 80,
          "image brightness raises the transformed output");
    ColorAdjustment desaturated;
    desaturated.saturation = 0;
    const auto grey = ColorTransform(desaturated).color(220, 40, 20);
    check(std::abs(static_cast<int>(grey[0]) - static_cast<int>(grey[1])) <= 2 &&
              std::abs(static_cast<int>(grey[1]) - static_cast<int>(grey[2])) <= 2,
          "zero saturation produces neutral RGB output");
    check(!has_visible_chroma({132, 130, 132}) &&
              has_visible_chroma({140, 128, 128}),
          "visible chroma ignores RGB565 gray rounding but retains real colour");
    ColorAdjustment mono_color_only;
    mono_color_only.saturation = 0;
    mono_color_only.hue = 90;
    mono_color_only.red = 150;
    check(ColorTransform(mono_color_only).mono(20, 100, 240) ==
              neutral_color.mono(20, 100, 240),
          "monochrome rendering ignores saved colour-only controls");
    const auto blockers = sleep::parse_message("rm-sleep-v1 blockers 3\n");
    check(blockers && blockers->kind == sleep::MessageKind::blockers &&
              blockers->blockers == 3,
          "sleep protocol parses blocker heartbeats");
    const auto screen = sleep::parse_message(sleep::screen_message(true));
    check(screen && screen->kind == sleep::MessageKind::screen && screen->screen_off,
          "sleep protocol parses screen edges");
    const auto wake = sleep::parse_message(sleep::wake_message());
    const auto prepare = sleep::parse_message("rm-sleep-v1 prepare off");
    check(prepare && prepare->kind == sleep::MessageKind::prepare && prepare->screen_off,
          "early standby latch is distinct from the completed screen lease");
    check(wake && wake->kind == sleep::MessageKind::wake,
          "sleep protocol parses host power-button wake edges");
    check(!sleep::parse_message("rm-sleep-v1 blockers -1") &&
              !sleep::parse_message("rm-sleep-v1 screen maybe") &&
              !sleep::parse_message("other blockers 0"),
          "sleep protocol rejects malformed or foreign messages");
    sleep::Inputs sleep_inputs;
    sleep_inputs.session_android = true;
    sleep_inputs.screen_known = true;
    sleep_inputs.screen_heartbeat_fresh = true;
    sleep_inputs.screen_off = true;
    sleep_inputs.guest_known = true;
    sleep_inputs.heartbeat_fresh = true;
    sleep_inputs.guest_blockers = 0;
    sleep_inputs.deep_sleep_enabled = true;
    sleep_inputs.suspend_events_ready = true;
    sleep_inputs.bridges_quiesced = true;
    sleep_inputs.panel_ready = true;
    check(sleep::assess(sleep_inputs).may_suspend,
          "sleep policy releases only after every gate is ready");
    sleep_inputs.screen_heartbeat_fresh = false;
    check(!sleep::assess(sleep_inputs).may_quiesce &&
              sleep::assess(sleep_inputs).reason ==
                  sleep::BlockReason::screen_heartbeat_stale,
          "stale screen state fails closed");
    sleep_inputs.screen_heartbeat_fresh = true;
    sleep_inputs.guest_blockers = 1;
    check(!sleep::assess(sleep_inputs).may_quiesce &&
              sleep::assess(sleep_inputs).reason == sleep::BlockReason::guest_blocker,
          "guest blocker keeps the host awake");
    sleep_inputs.guest_blockers = 0;
    sleep_inputs.deep_sleep_enabled = false;
    check(sleep::assess(sleep_inputs).may_quiesce &&
              !sleep::assess(sleep_inputs).may_suspend &&
              sleep::assess(sleep_inputs).reason ==
                  sleep::BlockReason::deep_sleep_disabled,
          "experimental gate permits panel standby without kernel suspend");

    hall::SwitchTracker hall_switches;
    check(hall_switches.observe_lid(false) == hall::Transition::none &&
              hall_switches.observe_pen(true) == hall::Transition::none &&
              hall_switches.complete(),
          "initial hall switch sample establishes a quiet baseline");
    check(hall_switches.observe_lid(true) == hall::Transition::lid_closed &&
              hall_switches.observe_lid(false) == hall::Transition::lid_opened,
          "folio switch reports close and open transitions");
    check(hall_switches.observe_pen(false) == hall::Transition::pen_removed &&
              hall_switches.observe_pen(true) == hall::Transition::pen_inserted,
          "pen-holder switch reports removal and insertion transitions");
    check(hall_switches.observe_lid(false) == hall::Transition::none &&
              hall_switches.observe_pen(true) == hall::Transition::none,
          "duplicate hall switch samples are idempotent");

    check(usb::android_usb_state(false, "configured") ==
                  usb::AndroidUsbState::disconnected,
          "VBUS-off overrides a lagging configured UDC state");
    check(usb::android_usb_state(true, "not attached") ==
                  usb::AndroidUsbState::connected &&
              usb::android_usb_state(true, "powered") ==
                  usb::AndroidUsbState::connected &&
              usb::android_usb_state(true, "default") ==
                  usb::AndroidUsbState::connected,
          "VBUS with a pre-configured UDC reports cable-connected");
    check(usb::android_usb_state(true, "suspended") ==
                  usb::AndroidUsbState::connected,
          "a sleeping PC remains connected but not configured");
    check(usb::android_usb_state(true, "configured") ==
                  usb::AndroidUsbState::configured &&
              usb::android_usb_state_name(usb::AndroidUsbState::configured) ==
                  "CONFIGURED",
          "a configured UDC publishes the legacy configured state");

    usb::GadgetView gadget;
    gadget.gadget_present = true;
    gadget.session_android = true;
    gadget.rndis_linked = true;
    gadget.stock_config_present = true;
    gadget.ecm_linked = true;
    gadget.ffs_ready = true;
    gadget.udc_bound = true;
    check(usb::assess_set_mtp(gadget, true).action == usb::Action::link &&
              usb::assess_set_mtp(gadget, true).reason == usb::BlockReason::none,
          "a ready gadget may arm MTP");
    gadget.mtp_c1_linked = true;
    gadget.mtp_c1_present = true;
    gadget.stock_config_present = false;
    gadget.ecm_linked = false;
    check(usb::assess_set_mtp(gadget, true).action == usb::Action::none &&
              usb::assess_set_mtp(gadget, true).reason == usb::BlockReason::none,
          "arming an armed gadget is an idempotent success");
    check(usb::assess_set_mtp(gadget, false).action == usb::Action::unlink,
          "an armed gadget may disarm");
    gadget.rndis_linked = false;
    check(usb::assess_set_mtp(gadget, false).reason ==
              usb::BlockReason::lifeline_missing,
          "a gadget missing the SSH lifeline is never touched");
    gadget.rndis_linked = true;
    gadget.session_android = false;
    check(usb::assess_set_mtp(gadget, false).reason == usb::BlockReason::wrong_session,
          "stock sessions freeze the USB configuration");
    check(usb::assess_set_mtp(gadget, false, true).action == usb::Action::unlink,
          "the root host coordinator may disarm MTP while entering stock");
    gadget.session_android = true;
    gadget.mtp_c1_linked = false;
    gadget.mtp_c2_linked = false;
    gadget.mtp_c1_present = false;
    gadget.mtp_c2_present = false;
    gadget.stock_config_present = true;
    gadget.ecm_linked = true;
    gadget.ffs_ready = false;
    check(usb::assess_set_mtp(gadget, true).reason == usb::BlockReason::ffs_not_ready,
          "arming waits for the guest MTP descriptors");
    check(usb::assess_set_mtp(gadget, false).reason == usb::BlockReason::none &&
              usb::assess_set_mtp(gadget, false).action == usb::Action::none,
          "disarming an unarmed gadget needs no descriptors");
    gadget.ffs_ready = true;
    gadget.mtp_c1_linked = true;
    gadget.mtp_c1_present = true;
    gadget.stock_config_present = true;
    gadget.ecm_linked = true;
    check(usb::assess_set_mtp(gadget, true).action == usb::Action::link,
          "a one-config MTP link is repaired when arming");
    check(usb::assess_set_mtp(gadget, false).action == usb::Action::unlink,
          "a one-config MTP link is completely removed when disarming");
    gadget.mtp_c1_linked = false;
    check(usb::assess_set_mtp(gadget, false).reason ==
              usb::BlockReason::configuration_mismatch,
          "a foreign entry at the MTP link name is never removed");
    check(Rect{-10, -20, 30, 50}.clipped(100, 100) == Rect{0, 0, 20, 30},
          "rectangle clipping");
    check(Rect{INT32_MAX, INT32_MIN, INT32_MAX, INT32_MAX}.clipped(100, 100).empty(),
          "overflow-safe rectangle clipping");
    const std::vector<Rect> raw{{0, 0, 10, 10}, {10, 0, 5, 10}, {-50, -50, 5, 5}};
    const auto normalized = normalize_damage(raw, 100, 100);
    check(normalized.size() == 1 && normalized.front() == Rect{0, 0, 15, 10},
          "damage clipping and merging");
    std::vector<Rect> fragmented;
    for (std::int32_t x = 0; x < 65 * 3; x += 3) fragmented.push_back({x, 0, 1, 1});
    const auto compacted = normalize_damage(fragmented, 200, 10);
    check(compacted.size() == kMaxDamageRects,
          "fragmented damage is compacted to the protocol limit");
    check(compacted.size() != 1 && compacted.back().width < 200,
          "damage compaction keeps precise rectangles instead of unioning the screen");
    const std::vector<Rect> overlapping{{0, 0, 10, 10}, {5, 5, 10, 10}};
    check(damage_area(overlapping, 100, 100) == 175,
          "motion damage area counts overlapping pixels only once");
    const std::vector<Rect> clipped_area{{-5, -5, 10, 10}, {95, 95, 10, 10}};
    check(damage_area(clipped_area, 100, 100) == 50,
          "motion damage area is clipped to the visible panel");
    check(!is_monochrome_mode(UpdateMode::ui_preserve_color),
          "small UI actuators preserve source colour pixels");
    check(!is_monochrome_mode(UpdateMode::system_ui_preserve_color),
          "reliable system-strip actuators preserve source colour pixels");
    const std::vector<Rect> nearby{{0, 0, 32, 32}, {36, 0, 32, 32}};
    const auto submission = coalesce_damage_for_submission(nearby, 200, 200);
    check(submission.size() == 1 && submission.front() == Rect{0, 0, 68, 32},
          "submission coalescing trades a small gap for one backend call");
    const std::vector<Rect> distant{{0, 0, 32, 32}, {160, 160, 32, 32}};
    check(coalesce_damage_for_submission(distant, 200, 200).size() == 2,
          "submission coalescing preserves sparse distant damage");
    // Driving a pixel the content did not change still cycles it visibly on
    // the panel, so large regions must never be glued across a band of
    // untouched content no matter how large they are themselves.
    const std::vector<Rect> large_split{
        {0, 0, static_cast<std::int32_t>(kDisplayWidth), 300},
        {0, 400, static_cast<std::int32_t>(kDisplayWidth), 300}};
    check(coalesce_damage_for_submission(
              large_split, static_cast<std::int32_t>(kDisplayWidth),
              static_cast<std::int32_t>(kDisplayHeight)).size() == 2,
          "large regions never buy fill proportional to their own area");
    std::vector<Rect> scattered_tiles;
    const auto scatter_x_step = static_cast<std::int32_t>(kDisplayWidth / 5U);
    const auto scatter_y_step = static_cast<std::int32_t>(kDisplayHeight / 5U);
    for (std::int32_t i = 0; i < 24; ++i)
        scattered_tiles.push_back(
            {(i % 5) * scatter_x_step, (i / 5) * scatter_y_step, 32, 32});
    const auto capped = coalesce_damage_for_submission(
        scattered_tiles, static_cast<std::int32_t>(kDisplayWidth),
        static_cast<std::int32_t>(kDisplayHeight));
    check(capped.size() == 12,
          "scattered damage is only merged down to the submission rect cap");
    const std::vector<Rect> precise_l{{10, 10, 8, 1}, {10, 11, 1, 7}};
    check(coalesce_precise_damage_for_submission(
              precise_l, 100, 100, 24) == precise_l,
          "precise damage retains a touching L instead of filling its bounding box");
    std::vector<Rect> precise_scattered;
    for (std::int32_t i = 0; i < 30; ++i)
        precise_scattered.push_back({i * 3, (i % 3) * 3, 1, 1});
    const auto precise_capped = coalesce_precise_damage_for_submission(
        precise_scattered, 100, 100, 24);
    check(precise_capped.size() == 24 &&
              damage_area(precise_capped, 100, 100) < 100,
          "precise damage is call-bounded without collapsing sparse pixels");
    const auto band_top = static_cast<std::int32_t>(kStatusBarHeight);
    const auto band_bottom = static_cast<std::int32_t>(
        kDisplayHeight - kNavigationBarHeight);
    const std::vector<Rect> mixed_bands{
        {0, band_top - 12, 40, 40}, {10, band_bottom - 24, 30, 80}};
    const auto split_bands =
        split_damage_at_system_bands(mixed_bands, band_top, band_bottom);
    check(damage_area(split_bands.content) == 40U * 28U + 30U * 24U &&
              damage_area(split_bands.strips) == 40U * 12U + 30U * 56U &&
              damage_area_in_content_band(mixed_bands, band_top, band_bottom) ==
                  damage_area(split_bands.content),
          "mixed damage splits exactly at both real system-strip edges");
    const std::vector<Rect> fragmented_clock{
        {17, 9, 1, 1}, {18, 10, 7, 1}, {19, 11, 1, 14},
        {25, band_bottom + 9, 1, 1}};
    const auto reliable_strips = reliable_system_strip_damage(
        fragmented_clock, band_top, band_bottom);
    check(reliable_strips.size() == 2 &&
              reliable_strips.front() == Rect{8, 0, 32, 40} &&
              reliable_strips.back().x == 16 &&
              reliable_strips.back().y == band_bottom &&
              reliable_strips.back().width == 24 &&
              reliable_strips.back().height > 1 &&
              reliable_strips.back().y + reliable_strips.back().height <=
                  static_cast<std::int32_t>(kDisplayHeight),
          "fragmented system glyphs become bounded padded drive regions");
    check(damage_area_in_content_band(
              reliable_strips, band_top, band_bottom) == 0,
          "reliable strip padding never crosses into application content");
    const std::vector<Rect> top_clock_change{{0, 0, 96, 64}};
    const std::vector<Rect> top_clock_hint{{0, 0, 96, band_top}};
    const std::vector<Rect> meaningful_content_change{
        {0, band_top + 64, static_cast<std::int32_t>(kDisplayWidth), 64}};
    check(!damage_rearms_settled_full_refresh(
              {}, {}, band_top, band_bottom, 34'000) &&
              !damage_rearms_settled_full_refresh(
                  top_clock_change, top_clock_hint, band_top, band_bottom,
                  34'000) &&
              !damage_rearms_settled_full_refresh(
                  top_clock_change, {}, band_top, band_bottom, 34'000) &&
              damage_rearms_settled_full_refresh(
                  meaningful_content_change, {}, band_top, band_bottom, 34'000),
          "only substantive application pixels move a settled full endpoint");
    check(exact_repair_mode(PolicyOverride::automatic, PolicyOverride::automatic,
                            false) == UpdateMode::mono_quality &&
              exact_repair_mode(PolicyOverride::automatic, PolicyOverride::automatic,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::automatic, PolicyOverride::color,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::automatic,
                                PolicyOverride::color,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::automatic,
                                PolicyOverride::color,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::automatic,
                                PolicyOverride::color,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::automatic,
                                PolicyOverride::color,
                                true) == UpdateMode::color &&
              exact_repair_mode(PolicyOverride::mono_fast,
                                PolicyOverride::color_full_gpu_ghost,
                                true) == UpdateMode::color_full,
          "exact repair stays bounded except in the mode that cleans everything");
    check(motion_settle_mode(PolicyOverride::automatic, PolicyOverride::automatic,
                             false) == UpdateMode::mono_quality &&
              motion_settle_mode(PolicyOverride::automatic, PolicyOverride::automatic,
                                 true) == UpdateMode::color &&
              motion_settle_mode(PolicyOverride::automatic, PolicyOverride::mono_fast,
                                 true) == UpdateMode::mono_quality &&
              motion_settle_mode(PolicyOverride::automatic,
                                 PolicyOverride::color,
                                 true) == UpdateMode::color &&
              motion_settle_mode(PolicyOverride::automatic,
                                 PolicyOverride::color,
                                 true) == UpdateMode::color &&
              motion_settle_mode(PolicyOverride::automatic,
                                 PolicyOverride::color,
                                 true) == UpdateMode::color &&
              motion_settle_mode(PolicyOverride::automatic,
                                 PolicyOverride::color,
                                 true) == UpdateMode::color &&
              motion_settle_mode(PolicyOverride::mono_fast,
                                 PolicyOverride::color_full_gpu_ghost,
                                 true) == UpdateMode::color_full &&
              motion_settle_mode(PolicyOverride::automatic, PolicyOverride::mono_fast,
                                 true, true) == UpdateMode::color_full,
          "motion settles stay bounded unless ghost debt explicitly earns a full refresh");
    {
        MotionGhostDebtLedger ledger;
        ledger.reset(1'000);
        check(ledger.debt(1'000) == 0, "a fresh session owes nothing");
        check(ledger.debt(4'000) == 3'000,
              "debt is pigment laid since the last clean");
        ledger.paid(4'000);
        check(ledger.debt(4'000) == 0,
              "a refresh that reaches the panel pays the debt");
        check(ledger.debt(4'500) == 500,
              "only pigment laid after the refresh is owed again");
        check(ledger.debt(10) == 10,
              "a restarted panel counter is not a huge debt");
        ledger.reset(0);
        check(ledger.baseline() == 0 && ledger.debt(7) == 7,
              "a discarded session starts counting again from zero");
    }
    check(!motion_ghost_debt_requires_full_refresh(999, 1000, true) &&
              motion_ghost_debt_requires_full_refresh(1000, 1000, true) &&
              !motion_ghost_debt_requires_full_refresh(1000, 1000, false) &&
              !motion_ghost_debt_requires_full_refresh(UINT64_MAX, 0, true),
          "motion ghost debt requires moved content and an enabled reached threshold");
    check(motion_ghost_debt_threshold_for_session(3'499'200, 2'984'040,
                                                   800, 75) == 23'872'320 &&
              motion_ghost_debt_threshold_for_session(3'499'200, 500'000,
                                                       800, 75) == 27'993'600 &&
              motion_ghost_debt_threshold_for_session(3'499'200, 2'984'040,
                                                       0, 75) == 0,
          "large scroll debt is normalized to moved area while local motion keeps the panel gate");
    check(settled_requalify_mode(UpdateMode::color_full, true) ==
              UpdateMode::color_full &&
              settled_requalify_mode(UpdateMode::color_full, false) ==
                  UpdateMode::color_full &&
              settled_requalify_mode(UpdateMode::color, false) ==
                  UpdateMode::mono_quality &&
              settled_requalify_mode(UpdateMode::mono_quality, true) ==
                  UpdateMode::color &&
              settled_requalify_mode(UpdateMode::mono_quality, true, true) ==
                  UpdateMode::mono_quality &&
              settled_requalify_mode(UpdateMode::color, true, true) ==
                  UpdateMode::mono_quality &&
              settled_requalify_mode(UpdateMode::color_full, true, true) ==
                  UpdateMode::color_full,
          "settle content adaptation preserves an earned full refresh");
    const auto loading_guard = constrain_color_destination(
        {UpdateMode::mono_fast, false, 0, false}, true, false);
    const auto scroll_exception = constrain_color_destination(
        {UpdateMode::mono_fast, false, 0, false}, true, true);
    const auto classified_animation = constrain_color_destination(
        {UpdateMode::color, true, 250'000'000ULL, false}, true, false);
    check(loading_guard.mode == UpdateMode::color &&
              !loading_guard.defer_for_settle &&
              scroll_exception.mode == UpdateMode::mono_fast &&
              classified_animation.mode == UpdateMode::color &&
              classified_animation.defer_for_settle,
          "colour loading forbids speculative mono-fast while classified motion keeps it");

    auto activity_hold = deferred_activity_hold(
        1'000, true, 900, 400, false, 100, 1'500);
    check(activity_hold.held && !activity_hold.release_ns,
          "an active finger waits for an input edge rather than a poll timer");
    activity_hold = deferred_activity_hold(
        1'000, false, 900, 400, false, 100, 1'500);
    check(activity_hold.held && activity_hold.release_ns == 1'600,
          "independent quiet clocks select the later absolute deadline");
    activity_hold = deferred_activity_hold(
        1'000, false, 900, 400, false, 0, 1'500);
    check(activity_hold.held && activity_hold.release_ns == 1'300,
          "finger-up uses its absolute touch deadline, not the pen interval");
    activity_hold = deferred_activity_hold(
        1'301, false, 900, 400, false, 0, 1'500);
    check(!activity_hold.held,
          "the absolute touch deadline releases without additive retries");

    std::uint64_t panel_idle_since = 777;
    auto panel_settle_hold = deferred_panel_settle_hold(
        1'000, false, false, false, 900, 600, 50, panel_idle_since);
    check(!panel_settle_hold.held && panel_idle_since == 0,
          "a normal deferred refresh does not inherit the animation panel gate");
    panel_settle_hold = deferred_panel_settle_hold(
        1'000, true, false, true, 900, 600, 50, panel_idle_since);
    check(panel_settle_hold.held && panel_settle_hold.release_ns == 1'050 &&
              panel_idle_since == 0,
          "an animation settle stays out of the pending slot while the panel is busy");
    panel_settle_hold = deferred_panel_settle_hold(
        1'050, true, false, false, 900, 600, 50, panel_idle_since);
    check(panel_settle_hold.held && panel_settle_hold.release_ns == 1'650 &&
              panel_idle_since == 1'050,
          "panel completion starts a fresh producer catch-up interval");
    panel_settle_hold = deferred_panel_settle_hold(
        1'400, true, false, false, 1'300, 600, 50, panel_idle_since);
    check(panel_settle_hold.held && panel_settle_hold.release_ns == 1'900,
          "a frame arriving after panel idle re-arms the settle endpoint");
    panel_settle_hold = deferred_panel_settle_hold(
        1'901, true, false, false, 1'300, 600, 50, panel_idle_since);
    check(!panel_settle_hold.held,
          "the one-shot animation settle releases after panel and producer quiet");

    MotionMode motion({true, 120, 3});
    auto motion_decision = motion.observe({
        .host_now_ns = 10'000,
        .producer_now_ns = 10'000,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::normal && !motion.active(),
          "frame cadence alone never enters interaction motion");

    motion_decision = motion.observe({
        .host_now_ns = 20'000,
        .producer_now_ns = 19'000,
        .drag_started_ns = 19'500,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.action == MotionAction::drop && motion_decision.entered &&
              motion_decision.request_repaint && motion_decision.stale_drop &&
              motion.state() == MotionState::dragging,
          "a real drag enters immediately and metadata-drops a pre-drag frame");

    motion_decision = motion.observe({
        .host_now_ns = 20'100,
        .producer_now_ns = 20'050,
        .drag_started_ns = 19'500,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion_decision.request_repaint,
          "the first fresh drag frame is presented immediately");

    motion_decision = motion.observe({
        .host_now_ns = 20'200,
        .producer_now_ns = 20'180,
        .drag_started_ns = 19'500,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion.state() == MotionState::fling_tail,
          "frames after finger-up remain in the fling tail");

    motion_decision = motion.observe({
        .host_now_ns = 20'800,
        .producer_now_ns = 20'790,
        .drag_started_ns = 19'500,
        .frame_sequence = 10,
        .panel_completed_sequence = 9,
        .repaint_ack_supported = true,
        .exact_repair = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion_decision.exited && motion_decision.quality_settle &&
              !motion_decision.force_exact_repair &&
              !motion.active() && motion.state() == MotionState::terminal_repair &&
              motion.owns_terminal(10),
          "the quiet exact tail stays cancellable until its panel sequence completes");

    motion_decision = motion.observe({
        .host_now_ns = 20'900,
        .producer_now_ns = 20'890,
        .drag_started_ns = 19'500,
        .frame_sequence = 11,
        .panel_completed_sequence = 9,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion_decision.resumed_fling &&
              motion_decision.absorbed_repair &&
              motion.state() == MotionState::fling_tail &&
              !motion.owns_terminal(10),
          "a resumed no-finger fling absorbs a terminal repair before completion");

    motion_decision = motion.observe({
        .host_now_ns = 21'000,
        .producer_now_ns = 20'990,
        .drag_started_ns = 19'500,
        .frame_sequence = 12,
        .panel_completed_sequence = 9,
        .repaint_ack_supported = true,
        .exact_repair = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion.state() == MotionState::terminal_repair &&
              motion.owns_terminal(12),
          "the resumed fling arms a replacement exact tail");

    motion_decision = motion.observe({
        .host_now_ns = 21'100,
        .producer_now_ns = 21'090,
        .drag_started_ns = 19'500,
        .frame_sequence = 13,
        .panel_completed_sequence = 12,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::normal &&
              motion.state() == MotionState::idle && !motion.owns_terminal(12),
          "a completed terminal sequence retires before unrelated frames");

    motion_decision = motion.observe({
        .host_now_ns = 21'200,
        .producer_now_ns = 21'190,
        .drag_started_ns = 21'100,
        .frame_sequence = 14,
        .panel_completed_sequence = 12,
        .repaint_ack_supported = true,
        .exact_repair = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion_decision.absorbed_repair && motion_decision.entered &&
              motion.active(),
          "a new drag absorbs a stale repair rather than flashing mid-chain");
    check(motion.cancel(), "external cancellation reports an active motion session");

    MotionMode bounded_tail({true, 120, 3, 500});
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'000,
        .producer_now_ns = 50'000,
        .drag_started_ns = 49'000,
        .last_touch_ns = 49'900,
        .frame_sequence = 20,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.entered && !motion_decision.force_exact_repair,
          "a live drag never triggers the bounded exact tail");
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'200,
        .producer_now_ns = 50'190,
        .drag_started_ns = 49'000,
        .last_touch_ns = 50'100,
        .frame_sequence = 21,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast && bounded_tail.active(),
          "ordinary no-touch frames remain a fling before the hard tail");
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'599,
        .producer_now_ns = 50'590,
        .drag_started_ns = 49'000,
        .last_touch_ns = 50'100,
        .frame_sequence = 22,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              !motion_decision.force_exact_repair,
          "continued animation cannot force the tail before its absolute deadline");
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'600,
        .producer_now_ns = 50'595,
        .drag_started_ns = 49'000,
        .last_touch_ns = 50'100,
        .frame_sequence = 23,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion_decision.quality_settle && motion_decision.force_exact_repair &&
              bounded_tail.owns_terminal(23),
          "a frame stream cannot starve the exact terminal repair indefinitely");
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'650,
        .producer_now_ns = 50'645,
        .drag_started_ns = 49'000,
        .last_touch_ns = 50'100,
        .frame_sequence = 24,
        .panel_completed_sequence = 22,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::drop &&
              !motion_decision.request_repaint && !motion_decision.resumed_fling &&
              bounded_tail.owns_terminal(23),
          "unrelated frames cannot cancel or rearm a forced terminal repair");
    motion_decision = bounded_tail.observe({
        .host_now_ns = 50'700,
        .producer_now_ns = 50'690,
        .drag_started_ns = 49'000,
        .last_touch_ns = 50'100,
        .frame_sequence = 25,
        .panel_completed_sequence = 23,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::normal && !bounded_tail.active(),
          "ordinary presentation resumes after the forced terminal reaches glass");

    // A session cannot outlive the touch that started it by more than one
    // tail-and-terminal cycle: a forced terminal whose suppression released
    // was otherwise "resumed" by a continuously animating producer, re-arming
    // tails and re-earning ghost-debt flashes with nobody touching the glass.
    MotionMode touch_bounded({true, 120, 3, 500, 200});
    static_cast<void>(touch_bounded.observe({
        .host_now_ns = 70'000,
        .producer_now_ns = 70'000,
        .drag_started_ns = 69'000,
        .last_touch_ns = 69'900,
        .frame_sequence = 40,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    }));
    static_cast<void>(touch_bounded.observe({
        .host_now_ns = 70'100,
        .producer_now_ns = 70'090,
        .drag_started_ns = 69'000,
        .last_touch_ns = 70'050,
        .frame_sequence = 41,
        .repaint_ack_supported = true,
    }));
    motion_decision = touch_bounded.observe({
        .host_now_ns = 70'600,
        .producer_now_ns = 70'590,
        .drag_started_ns = 69'000,
        .last_touch_ns = 70'050,
        .frame_sequence = 42,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion_decision.force_exact_repair,
          "the bounded tail forces a terminal repair once its deadline passes");
    motion_decision = touch_bounded.observe({
        .host_now_ns = 70'700,
        .producer_now_ns = 70'690,
        .drag_started_ns = 69'000,
        .last_touch_ns = 70'050,
        .frame_sequence = 43,
        .panel_completed_sequence = 41,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::drop &&
              touch_bounded.owns_terminal(42),
          "the forced suppression covers the whole-panel waveform it carries");
    motion_decision = touch_bounded.observe({
        .host_now_ns = 71'310,
        .producer_now_ns = 71'300,
        .drag_started_ns = 69'000,
        .last_touch_ns = 70'050,
        .frame_sequence = 44,
        .panel_completed_sequence = 41,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion_decision.resumed_fling && motion_decision.absorbed_repair,
          "the released suppression may resume once while the terminal state clears");
    motion_decision = touch_bounded.observe({
        .host_now_ns = 71'350,
        .producer_now_ns = 71'340,
        .drag_started_ns = 69'000,
        .last_touch_ns = 70'050,
        .frame_sequence = 45,
        .panel_completed_sequence = 41,
        .repaint_ack_supported = true,
    });
    check(motion_decision.exited && !touch_bounded.active() &&
              motion_decision.action == MotionAction::normal,
          "a session cannot outlive its touch budget");

    // Without touch information the budget cannot be measured, and the
    // stranded-terminal retry remains: a forced terminal that never reaches
    // the panel releases its suppression after the allowance and is retried
    // rather than lost.
    MotionMode stranded_terminal({true, 120, 3, 500, 200});
    static_cast<void>(stranded_terminal.observe({
        .host_now_ns = 80'000,
        .producer_now_ns = 80'000,
        .drag_started_ns = 79'000,
        .frame_sequence = 50,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    }));
    static_cast<void>(stranded_terminal.observe({
        .host_now_ns = 80'100,
        .producer_now_ns = 80'090,
        .drag_started_ns = 79'000,
        .frame_sequence = 51,
        .repaint_ack_supported = true,
    }));
    motion_decision = stranded_terminal.observe({
        .host_now_ns = 80'650,
        .producer_now_ns = 80'640,
        .drag_started_ns = 79'000,
        .frame_sequence = 52,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion_decision.force_exact_repair &&
              stranded_terminal.owns_terminal(52),
          "the tail still promotes without touch data");
    motion_decision = stranded_terminal.observe({
        .host_now_ns = 80'750,
        .producer_now_ns = 80'740,
        .drag_started_ns = 79'000,
        .frame_sequence = 53,
        .panel_completed_sequence = 51,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::drop &&
              stranded_terminal.owns_terminal(52),
          "a forced terminal still suppresses later frames inside its deadline");
    motion_decision = stranded_terminal.observe({
        .host_now_ns = 81'400,
        .producer_now_ns = 81'390,
        .drag_started_ns = 79'000,
        .frame_sequence = 54,
        .panel_completed_sequence = 51,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::fast &&
              motion_decision.resumed_fling && motion_decision.absorbed_repair,
          "a forced terminal that never reaches glass releases its suppression");
    motion_decision = stranded_terminal.observe({
        .host_now_ns = 81'950,
        .producer_now_ns = 81'940,
        .drag_started_ns = 79'000,
        .frame_sequence = 55,
        .panel_completed_sequence = 51,
        .repaint_ack_supported = true,
    });
    check(motion_decision.action == MotionAction::terminal_repair &&
              motion_decision.force_exact_repair &&
              stranded_terminal.owns_terminal(55),
          "a stranded terminal repair is retried rather than lost");

    MotionMode touch_cancels_forced_tail({true, 120, 3, 500});
    static_cast<void>(touch_cancels_forced_tail.observe({
        .host_now_ns = 60'000,
        .producer_now_ns = 60'000,
        .drag_started_ns = 59'000,
        .last_touch_ns = 59'900,
        .frame_sequence = 30,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    }));
    static_cast<void>(touch_cancels_forced_tail.observe({
        .host_now_ns = 60'500,
        .producer_now_ns = 60'490,
        .drag_started_ns = 59'000,
        .last_touch_ns = 60'000,
        .frame_sequence = 31,
        .repaint_ack_supported = true,
    }));
    motion_decision = touch_cancels_forced_tail.observe({
        .host_now_ns = 60'510,
        .producer_now_ns = 60'505,
        .drag_started_ns = 60'505,
        .last_touch_ns = 60'505,
        .frame_sequence = 32,
        .panel_completed_sequence = 30,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.resumed_fling && motion_decision.absorbed_repair &&
              motion_decision.action == MotionAction::fast,
          "a new physical drag can still cancel a forced terminal repair");

    motion_decision = touch_cancels_forced_tail.observe({
        .host_now_ns = 61'004,
        .producer_now_ns = 60'999,
        .drag_started_ns = 60'505,
        .last_touch_ns = 60'505,
        .frame_sequence = 33,
        .panel_completed_sequence = 30,
        .repaint_ack_supported = true,
    });
    check(!motion_decision.force_exact_repair,
          "a canceled forced tail receives a fresh bounded interaction window");
    motion_decision = touch_cancels_forced_tail.observe({
        .host_now_ns = 61'005,
        .producer_now_ns = 61'000,
        .drag_started_ns = 60'505,
        .last_touch_ns = 60'505,
        .frame_sequence = 34,
        .panel_completed_sequence = 30,
        .repaint_ack_supported = true,
    });
    check(motion_decision.force_exact_repair,
          "a canceled forced tail is bounded again after its fresh window");

    MotionMode bounded_drops({true, 10, 2});
    for (int index = 0; index < 2; ++index) {
        motion_decision = bounded_drops.observe({
            .host_now_ns = static_cast<std::uint64_t>(30'000 + index),
            .producer_now_ns = 20'000,
            .drag_started_ns = 20'500,
            .repaint_ack_supported = true,
            .finger_down = true,
            .drag_active = true,
        });
        check(motion_decision.action == MotionAction::drop,
              "stale motion backlog is discarded before pixel access");
    }
    motion_decision = bounded_drops.observe({
        .host_now_ns = 30'002,
        .producer_now_ns = 20'000,
        .drag_started_ns = 20'500,
        .repaint_ack_supported = true,
        .finger_down = true,
        .drag_active = true,
    });
    check(motion_decision.action == MotionAction::fast,
          "a broken producer timestamp eventually fails open");

    MotionMode unsupported({true, 120, 3});
    check(unsupported.observe({
              .host_now_ns = 40'000,
              .producer_now_ns = 40'000,
              .drag_started_ns = 39'000,
              .finger_down = true,
              .drag_active = true,
          }).action == MotionAction::normal && !unsupported.active(),
          "motion stays off without negotiated exact repaint support");

    InputTransform marker({0, 11180}, {0, 15340}, kDisplayWidth, kDisplayHeight);
    check(marker.map(0, 0) == Point{0, 0}, "marker origin");
    check(marker.map(11180, 15340) ==
              Point{static_cast<std::int32_t>(kDisplayWidth - 1U),
                    static_cast<std::int32_t>(kDisplayHeight - 1U)},
          "marker maximum");
    check(marker.map(-100, 20000) ==
              Point{0, static_cast<std::int32_t>(kDisplayHeight - 1U)},
          "marker clamping");
    const Point panel_centre{static_cast<std::int32_t>(kDisplayWidth / 2U),
                             static_cast<std::int32_t>(kDisplayHeight / 2U)};
    check(finger_feedback_damage(panel_centre) ==
              Rect{panel_centre.x - 45, panel_centre.y - 45, 91, 91},
          "finger feedback stays localized around a centre tap");
    check(finger_feedback_damage({0, 0}) == Rect{0, 0, 46, 46} &&
              finger_feedback_damage(
                  {static_cast<std::int32_t>(kDisplayWidth - 1U),
                   static_cast<std::int32_t>(kDisplayHeight - 1U)}) ==
                  Rect{static_cast<std::int32_t>(kDisplayWidth - 46U),
                       static_cast<std::int32_t>(kDisplayHeight - 46U), 46, 46},
          "finger feedback clips safely at panel edges");

    DisplayPolicy policy({1000, 10, 100});
    // Generic policy damage lives below the status bar; status-strip behavior
    // has its own explicit cases further down.
    const std::vector<Rect> small{{0, 100, 10, 10}};
    auto decision = policy.decide(hint_none, small, 1);
    check(decision.mode == UpdateMode::color_full, "first update forces full refresh");
    policy.record_applied(decision, small, 1);
    decision = policy.decide(hint_interactive, small, 200);
    check(decision.mode == UpdateMode::mono_quality && decision.defer_for_settle &&
              decision.settle_delay_ns == 100,
          "interactive update requests fast application followed by a settled refresh");
    policy.record_applied({UpdateMode::mono_fast, false, 0}, small, 200);
    decision = policy.decide(hint_color, small, 250);
    check(decision.mode == UpdateMode::color && !decision.defer_for_settle &&
              decision.settle_delay_ns == 0,
          "color updates never take an intermediate mono-fast path");
    policy.record_applied(decision, small, 250);

    // Small repaints arriving in quick succession without any interaction -
    // a blinking cursor, a once-a-second list refresh - defer to the fast
    // waveform instead of flashing a quality update per repaint. A large
    // repaint keeps the direct quality path.
    decision = policy.decide(hint_none, small, 600'000'000ULL);
    policy.record_applied(decision, small, 600'000'000ULL);
    decision = policy.decide(hint_none, small, 1'100'000'000ULL);
    check(decision.defer_for_settle && decision.settle_delay_ns == 100,
          "rapid small repaint defers to the fast waveform");
    policy.record_applied({UpdateMode::mono_fast, false, 0}, small, 1'100'000'000ULL);
    const std::vector<Rect> vast{
        {0, 0, static_cast<std::int32_t>(kDisplayWidth),
         static_cast<std::int32_t>(kDisplayHeight - 100U)}};
    decision = policy.decide(hint_none, vast, 1'200'000'000ULL);
    check(!decision.defer_for_settle,
          "rapid large repaint keeps the direct quality path");

    DisplayPolicy guarded_full_refresh({100, 1, 100, 500, 1000});
    decision = guarded_full_refresh.decide(hint_none, small, 100);
    guarded_full_refresh.record_applied(decision, small, 100);
    decision = guarded_full_refresh.decide(hint_interactive, small, 200);
    check(decision.defer_for_settle && decision.mode != UpdateMode::color_full,
          "interactive damage never triggers a threshold full refresh");
    guarded_full_refresh.record_applied({UpdateMode::mono_fast, false, 0}, small, 200);
    decision = guarded_full_refresh.decide(hint_none, small, 600);
    check(decision.mode != UpdateMode::color_full,
          "threshold full refresh waits for an idle period");
    decision = guarded_full_refresh.decide(hint_none, small, 800);
    check(decision.mode != UpdateMode::color_full,
          "threshold full refresh observes its minimum interval");
    decision = guarded_full_refresh.decide(hint_none, small, 1200);
    check(decision.mode == UpdateMode::color_full,
          "threshold full refresh runs after both guards expire");

    // Ghost debt must have an absolute wake-up point even when the guest goes
    // completely quiet after its final frame. The deadline includes panel
    // quiet, interaction quiet, and the anti-strobe minimum interval; pending
    // or pinned-monochrome work cannot manufacture another full refresh.
    PolicyConfig scheduled_config;
    scheduled_config.full_refresh_changed_pixels = 100;
    scheduled_config.full_refresh_present_count = 1000;
    scheduled_config.full_refresh_idle_ns = 500;
    scheduled_config.minimum_full_refresh_interval_ns = 1000;
    DisplayPolicy scheduled_refresh(scheduled_config);
    auto scheduled_first = scheduled_refresh.decide(hint_none, small, 100);
    scheduled_refresh.record_applied(scheduled_first, small, 100);
    scheduled_refresh.record_completed(UpdateMode::color, 100, 200);
    const auto scheduled_deadline =
        scheduled_refresh.automatic_full_refresh_deadline();
    check(scheduled_deadline && *scheduled_deadline == 1100,
          "earned ghost debt exposes one absolute idle cleanup deadline");
    scheduled_refresh.mark_full_refresh_pending();
    check(!scheduled_refresh.automatic_full_refresh_deadline(),
          "a pending cleanup suppresses duplicate timer work");

    DisplayPolicy monochrome_schedule(scheduled_config);
    auto monochrome_first = monochrome_schedule.decide(hint_none, small, 100);
    monochrome_schedule.record_applied(monochrome_first, small, 100);
    monochrome_schedule.record_completed(UpdateMode::color, 100, 200);
    monochrome_schedule.set_override(PolicyOverride::mono_quality);
    check(!monochrome_schedule.automatic_full_refresh_deadline(),
          "pinned monochrome mode does not receive an automatic colour flash");

    // Pinned colour still accumulates physical ghost debt, and selecting a
    // full refresh does not clear that debt until the panel owner reports a
    // successful submission. Repeated frames while it is pending must not
    // manufacture a train of full-panel flashes.
    DisplayPolicy pinned_color({100, 10, 100, 0, 1000});
    auto pinned_decision = pinned_color.decide(hint_none, small, 1);
    pinned_color.record_applied(pinned_decision, small, 1);
    pinned_color.set_override(PolicyOverride::color);
    pinned_color.record_completed(UpdateMode::color, 100, 100);
    pinned_decision = pinned_color.decide(hint_color, small, 1200);
    check(pinned_decision.mode == UpdateMode::color_full &&
              pinned_decision.automatic_full_refresh,
          "pinned colour retains threshold de-ghosting");
    pinned_color.mark_full_refresh_pending();
    check(pinned_color.decide(hint_color, small, 1300).mode == UpdateMode::color,
          "a queued full refresh suppresses duplicate full decisions");
    pinned_color.record_completed(UpdateMode::color_full, 100, 1400);
    check(pinned_color.decide(hint_color, small, 1500).mode == UpdateMode::color,
          "only completed full refresh resets pinned-colour debt");

    // A color_full override never turns ordinary content or a status icon into
    // a whole-panel flash merely because time passed. displayd's foreground
    // activity ledger owns damage-earned cleans; explicit requests remain
    // unconditional here.
    PolicyConfig status_bar_config;
    status_bar_config.override_full_refresh_interval_ns = 600;
    status_bar_config.status_bar_height_pixels = kStatusBarHeight;
    DisplayPolicy pinned_full(status_bar_config);
    // Classification now comes from the producer's own damage, carried in a
    // host-internal hint, so a status glyph is recognized by where the producer
    // said it drew rather than by which 32-pixel tiles it landed in.
    const auto status_x = static_cast<std::int32_t>(kDisplayWidth - 116U);
    const std::vector<Rect> status_icon{{status_x, 0, 32, band_top - 8}};
    const std::vector<Rect> below_status_bar{{status_x, band_top + 12, 32, 32}};
    // The application's own top rows sit inside the first tile row but below
    // the bar. Tile-rounded classification used to call this status bar and
    // quietly suppress both the colour waveform and the cleanup it owed.
    const std::vector<Rect> app_top_rows{
        {0, band_top, static_cast<std::int32_t>(kDisplayWidth), 12}};
    check(damage_is_status_bar_only(status_icon, band_top),
          "a glyph inside the bar is classified from producer damage");
    check(!damage_is_status_bar_only(app_top_rows, band_top),
          "the application's top rows are not status-bar content");
    check(!damage_is_status_bar_only({}, band_top),
          "empty damage carries no classification either way");

    // The differ's 32-pixel tiles straddle both bar edges, so a content
    // repaint in a boundary tile emits rectangles that reach into the bars.
    // Presentations whose producer declared no bar damage are clipped to the
    // content band; genuinely bar-touching producers are left intact.
    {
        const auto top_boundary_tile = (band_top / 32) * 32;
        const auto bottom_boundary_tile = (band_bottom / 32) * 32;
        const std::vector<Rect> content_only{
            {0, ((band_top + 31) / 32) * 32,
             static_cast<std::int32_t>(kDisplayWidth), 512}};
        const std::vector<Rect> boundary_tiles{
            {0, top_boundary_tile, 128, 32},
            {0, bottom_boundary_tile,
             static_cast<std::int32_t>(kDisplayWidth), 32}};
        const std::vector<Rect> bar_tick{{status_x, 0, 96, band_top - 8}};
        check(!damage_touches_system_strips(content_only, band_top, band_bottom),
              "content-band damage does not touch the strips");
        check(damage_touches_system_strips(boundary_tiles, band_top, band_bottom) &&
                  damage_touches_system_strips(bar_tick, band_top, band_bottom),
              "boundary and bar rectangles are recognized as strip-touching");
        // A fullscreen window's damage overlaps the strips on every repaint
        // without being about the bars; only a rectangle wholly inside a
        // strip counts as declared bar work.
        const std::vector<Rect> full_window{
            {0, 0, static_cast<std::int32_t>(kDisplayWidth),
             static_cast<std::int32_t>(kDisplayHeight)}};
        const std::vector<Rect> taskbar_redraw{
            {0, band_bottom, static_cast<std::int32_t>(kDisplayWidth),
             static_cast<std::int32_t>(kNavigationBarHeight)}};
        check(!damage_declares_system_strips(full_window, band_top, band_bottom) &&
                  !damage_declares_system_strips(boundary_tiles, band_top,
                                                 band_bottom) &&
                  damage_declares_system_strips(bar_tick, band_top, band_bottom) &&
                  damage_declares_system_strips(taskbar_redraw, band_top,
                                                band_bottom),
              "only wholly-in-strip rectangles declare bar work");
        std::vector<Rect> clipped = boundary_tiles;
        clip_damage_to_content_band(clipped, band_top, band_bottom);
        check(clipped.size() == 2 &&
                  clipped[0] ==
                      Rect{0, band_top, 128,
                           top_boundary_tile + 32 - band_top} &&
                  clipped[1] ==
                      Rect{0, bottom_boundary_tile,
                           static_cast<std::int32_t>(kDisplayWidth),
                           band_bottom - bottom_boundary_tile},
              "boundary rectangles are trimmed to the content band");
        std::vector<Rect> strip_only = {
            {0, 0, static_cast<std::int32_t>(kDisplayWidth), band_top},
            {0, band_bottom, static_cast<std::int32_t>(kDisplayWidth),
             static_cast<std::int32_t>(kNavigationBarHeight)}};
        clip_damage_to_content_band(strip_only, band_top, band_bottom);
        check(strip_only.empty(),
              "rectangles fully inside the strips are dropped by the clip");
    }
    constexpr std::uint32_t status_hint = hint_status_bar_only;
    auto status_decision = pinned_full.decide(status_hint, status_icon, 1);
    pinned_full.record_applied(status_decision, status_icon, 1);
    pinned_full.set_override(PolicyOverride::color);
    // Far beyond the old pinned-full interval, elapsed time still earns no
    // refresh in the frame policy.
    status_decision = pinned_full.decide(status_hint, status_icon, 700);
    check(status_decision.mode == UpdateMode::mono_quality &&
              !status_decision.defer_for_settle,
          "colour-full mode keeps monochrome status damage partial");
    check(pinned_full.decide(hint_color | status_hint, status_icon, 700).mode ==
              UpdateMode::color,
          "a genuinely coloured status tile retains the partial colour waveform");
    const auto pinned_full_content =
        pinned_full.decide(hint_none, below_status_bar, 701);
    check(pinned_full_content.mode == UpdateMode::color &&
              !pinned_full_content.defer_for_settle,
          "elapsed time does not make content below the status bar flash");
    check(pinned_full.decide(hint_none, app_top_rows, 701).mode ==
              UpdateMode::color,
          "elapsed time does not make the application's top rows flash");
    check(pinned_full.decide(hint_force_full | status_hint, status_icon, 702).mode ==
              UpdateMode::color_full,
          "an explicit refresh still covers the whole panel");

    DisplayPolicy mono_fast_clock(status_bar_config);
    mono_fast_clock.set_override(PolicyOverride::mono_fast);
    const auto mono_fast_prime =
        mono_fast_clock.decide(hint_none, below_status_bar, 1);
    mono_fast_clock.record_applied(mono_fast_prime, below_status_bar, 1);
    check(mono_fast_clock.decide(status_hint, status_icon, 2).mode ==
              UpdateMode::mono_fast,
          "Monochrome fast keeps a clock tick localized and partial");
    DisplayPolicy mono_clean_clock(status_bar_config);
    mono_clean_clock.set_override(PolicyOverride::mono_quality);
    const auto mono_clean_prime =
        mono_clean_clock.decide(hint_none, below_status_bar, 1);
    mono_clean_clock.record_applied(mono_clean_prime, below_status_bar, 1);
    check(mono_clean_clock.decide(status_hint, status_icon, 2).mode ==
              UpdateMode::mono_quality,
          "Monochrome clean keeps a clock tick localized and partial");

    DisplayPolicy complete_scan_policy;
    complete_scan_policy.set_override(PolicyOverride::color_full_gpu_ghost);
    auto complete_scan_decision =
        complete_scan_policy.decide(hint_none, below_status_bar, 1);
    complete_scan_policy.record_applied(complete_scan_decision, below_status_bar, 1);
    complete_scan_policy.set_transient_override(PolicyOverride::mono_fast);
    // Color #6 cleans whatever comes to rest, and the whole-panel pigment
    // cycle is the reason to choose it: no status, damage-size or transient
    // scroll heuristic may substitute a partial waveform for it here. The one
    // exception - a launch still assembling its first screen - is displayd's,
    // because only displayd knows the foreground ledger's state.
    check(complete_scan_policy.decide(hint_none, below_status_bar, 2).mode ==
                  UpdateMode::color_full &&
              complete_scan_policy.decide(status_hint, status_icon, 3).mode ==
                  UpdateMode::color_full &&
              complete_scan_policy.decide(hint_interactive, status_icon, 4).mode ==
                  UpdateMode::color_full &&
              !complete_scan_policy.automatic_full_refresh_deadline(),
          "Color #6 cleans every settled change, whatever its shape or size");
    check(is_complete_scan_override(PolicyOverride::color_full_gpu_ghost) &&
              !is_complete_scan_override(PolicyOverride::color) &&
              is_activity_clean_override(
                  PolicyOverride::color_full_gpu_ghost) &&
              !is_activity_clean_override(PolicyOverride::color) &&
              is_activity_refresh_override(
                  PolicyOverride::color_full_gpu_ghost),
          "Color #6 keeps complete-scan delivery and shares the foreground ledger");
    check(complete_scan_policy.decide(hint_force_full, below_status_bar, 5)
                  .full_refresh_cause == FullRefreshCause::manual &&
              complete_scan_policy.decide(hint_none, below_status_bar, 6)
                  .full_refresh_cause == FullRefreshCause::none,
          "only an explicit request is attributed; the standing clean carries no cause");
    check(automatic_cleanup_method(
              PolicyOverride::color_full_gpu_ghost,
              FullRefreshCause::activity_debt) ==
              PanelCleanupMethod::color_full &&
              automatic_cleanup_method(
                  PolicyOverride::color,
                  FullRefreshCause::pixel_debt) ==
                  PanelCleanupMethod::color_full,
          "every automatic cleanup is the plain colour-full waveform");
    check(std::string(panel_cleanup_method_name(
              PanelCleanupMethod::ghost_bleach_then_color_full)) ==
                  "ghost-bleach-then-color-full",
          "the combined cleanup retains a stable metric name");
    check(full_gpu_cleanup_method(FullGpuCleanupStage::color_full_only) ==
                  PanelCleanupMethod::color_full,
          "Color #6 cleans with plain color_full; the bleach prefix is not default");
    check(full_gpu_cleanup_method(FullGpuCleanupStage::ghost_bleach_then_color_full) ==
                  PanelCleanupMethod::ghost_bleach_then_color_full &&
              full_gpu_cleanup_method(FullGpuCleanupStage::ghost_bleach_only) ==
                  PanelCleanupMethod::ghost_bleach_now,
          "Color #6 retains both GhostControl actuators as diagnostics");
    check(parse_full_gpu_cleanup_stage(nullptr) ==
                  FullGpuCleanupStage::color_full_only &&
              parse_full_gpu_cleanup_stage("") ==
                  FullGpuCleanupStage::color_full_only &&
              parse_full_gpu_cleanup_stage("1") ==
                  FullGpuCleanupStage::color_full_only &&
              parse_full_gpu_cleanup_stage("off") ==
                  FullGpuCleanupStage::color_full_only,
          "unset, empty and stale RM_DISPLAYD_GPU_FULL_COLOR_STAGE spellings stay on color_full");
    check(parse_full_gpu_cleanup_stage("bleach+color") ==
                  FullGpuCleanupStage::ghost_bleach_then_color_full &&
              parse_full_gpu_cleanup_stage("bleach") ==
                  FullGpuCleanupStage::ghost_bleach_only,
          "a GhostControl diagnostic must be named explicitly");
    check(is_activity_refresh_override(PolicyOverride::color) &&
              !is_activity_clean_override(PolicyOverride::color) &&
              is_activity_refresh_override(PolicyOverride::color_full_gpu_ghost) &&
              !is_activity_refresh_override(PolicyOverride::mono_quality),
          "flicker-reduced bounds foreground debt without becoming a clean mode");

    DisplayPolicy pinned_plain_color;
    pinned_plain_color.set_override(PolicyOverride::color);
    auto pinned_plain_decision = pinned_plain_color.decide(status_hint, status_icon, 1);
    pinned_plain_color.record_applied(pinned_plain_decision, status_icon, 1);
    check(pinned_plain_color.decide(status_hint, status_icon, 2).mode ==
              UpdateMode::mono_quality &&
              pinned_plain_color.decide(hint_color | status_hint, status_icon, 3).mode ==
              UpdateMode::color,
          "pinned colour avoids the colour engine for monochrome status glyphs only");

    PolicyConfig automatic_status_config;
    automatic_status_config.full_refresh_changed_pixels = 1;
    automatic_status_config.full_refresh_idle_ns = 0;
    automatic_status_config.minimum_full_refresh_interval_ns = 0;
    automatic_status_config.status_bar_height_pixels = 52;
    DisplayPolicy automatic_status(automatic_status_config);
    auto automatic_status_decision =
        automatic_status.decide(status_hint, status_icon, 1);
    automatic_status.record_applied(automatic_status_decision, status_icon, 1);
    automatic_status.record_completed(UpdateMode::color, 1, 2);
    automatic_status_decision = automatic_status.decide(status_hint, status_icon, 3);
    check(automatic_status_decision.mode != UpdateMode::color_full,
          "automatic ghost debt also defers on status-bar-only damage");
    automatic_status_decision =
        automatic_status.decide(hint_none, below_status_bar, 4);
    check(automatic_status_decision.mode == UpdateMode::color_full &&
              automatic_status_decision.automatic_full_refresh,
          "automatic ghost debt remains due below the status bar");

    constexpr std::uint32_t diff_width = 64;
    constexpr std::uint32_t diff_height = 64;
    constexpr std::uint32_t diff_stride = diff_width * 4;
    TileDiffer differ(diff_width, diff_height, diff_stride, 32);
    std::vector<std::byte> frame(static_cast<std::size_t>(diff_stride) * diff_height);
    auto changed = differ.changed(frame, {});
    check(changed.size() == 1 && changed.front() == Rect{0, 0, 64, 64},
          "first tile diff covers full frame");
    check(differ.is_exact(), "a complete tile walk establishes an exact canonical frame");
    check(differ.changed(frame, {}).empty(), "unchanged frame has no damage");
    const auto gray_pixel = static_cast<std::size_t>(40) * diff_stride + 40 * 4;
    frame[gray_pixel] = std::byte{0xff};
    frame[gray_pixel + 1] = std::byte{0xff};
    frame[gray_pixel + 2] = std::byte{0xff};
    changed = differ.changed(frame, {});
    check(changed.size() == 1 && changed.front() == Rect{32, 32, 32, 32},
          "tile diff isolates a changed tile");
    check(!differ.changed_content_has_color(), "grayscale tile is classified as monochrome");
    frame[static_cast<std::size_t>(8) * diff_stride + 8 * 4] = std::byte{0x10};
    frame[static_cast<std::size_t>(8) * diff_stride + 8 * 4 + 1] = std::byte{0x20};
    frame[static_cast<std::size_t>(8) * diff_stride + 8 * 4 + 2] = std::byte{0x30};
    const std::vector<Rect> top_left_hint{{0, 0, 16, 16}};
    changed = differ.changed(frame, top_left_hint);
    check(changed.size() == 1 && changed.front() == Rect{0, 0, 32, 32},
          "tile diff restricts comparison to hinted tiles");
    check(differ.changed_content_has_color(), "changed color tile is classified as color");
    check(!differ.is_exact(), "bounded damage marks the canonical frame unverified");
    frame[static_cast<std::size_t>(56) * diff_stride + 56 * 4] = std::byte{0xff};
    check(differ.changed(frame, top_left_hint).empty(),
          "tile diff does not scan outside an explicit damage hint");
    changed = differ.changed_exact(frame);
    check(changed.size() == 1 && changed.front() == Rect{32, 32, 32, 32},
          "an exact audit repairs pixels omitted by a producer hint");
    check(differ.is_exact(), "an exact audit re-establishes canonical exactness");

    const std::vector<Rect> whole_frame_hint{{0, 0, 64, 64}};
    frame[0] = std::byte{0x55};
    changed = differ.changed(frame, whole_frame_hint);
    check(changed.size() == 1 && changed.front() == Rect{0, 0, 32, 32} &&
              differ.is_exact(),
          "a producer hint covering every tile is exact without a second scan");

    // The row clamp keeps a scan from reading rows it was not allowed to
    // trust, even when they share a tile with trusted rows: without it, a
    // hint ending at a bar edge still made the boundary tile's compare read
    // the bar rows from a retained present's application buffer.
    {
        TileDiffer clamped(diff_width, diff_height, diff_stride, 32);
        std::vector<std::byte> base(static_cast<std::size_t>(diff_stride) *
                                    diff_height);
        static_cast<void>(clamped.changed(base, {}));
        auto poisoned = base;
        // A change in a "bar" row (row 8) and one in a content row (row 40).
        poisoned[static_cast<std::size_t>(8) * diff_stride] = std::byte{0x77};
        poisoned[static_cast<std::size_t>(40) * diff_stride] = std::byte{0x77};
        auto clamped_damage = clamped.changed(poisoned, {}, 0, 20, 64);
        check(clamped_damage.size() == 1 &&
                  clamped_damage.front() == Rect{0, 32, 32, 32},
              "a clamped scan reports only rows inside the clamp");
        check(!clamped.is_exact(),
              "a clamped scan never claims panel-wide exactness");
        // The bar row was neither compared nor folded into the canonical:
        // an unclamped scan of the same frame still finds it.
        auto follow_up = clamped.changed(poisoned, {});
        check(follow_up.size() == 1 && follow_up.front() == Rect{0, 0, 32, 32},
              "rows outside the clamp were not absorbed into the canonical");
    }

    // Byte-order normalisation. Direct app buffers arrive as RGBA and
    // host-composed frames as XRGB; the canonical keeps the first frame's
    // order and converts the other, so an identical image in either order is
    // zero damage, only a genuine RGB change is reported, and the alpha/X
    // byte can never manufacture a panel update.
    {
        const auto pixel_offset = [&](std::uint32_t x, std::uint32_t y) {
            return static_cast<std::size_t>(y) * diff_stride +
                   static_cast<std::size_t>(x) * kBytesPerPixel;
        };
        std::vector<std::byte> rgba(static_cast<std::size_t>(diff_stride) * diff_height);
        std::vector<std::byte> xrgb(rgba.size());
        for (std::uint32_t y = 0; y < diff_height; ++y) {
            for (std::uint32_t x = 0; x < diff_width; ++x) {
                const auto offset = pixel_offset(x, y);
                // A chromatic pixel: R=0x10, G=0x20, B=0x30.
                rgba[offset] = std::byte{0x10};
                rgba[offset + 1] = std::byte{0x20};
                rgba[offset + 2] = std::byte{0x30};
                rgba[offset + 3] = std::byte{0xff};
                xrgb[offset] = std::byte{0x30};
                xrgb[offset + 1] = std::byte{0x20};
                xrgb[offset + 2] = std::byte{0x10};
                xrgb[offset + 3] = std::byte{0x00};
            }
        }
        TileDiffer normalized(diff_width, diff_height, diff_stride, 32);
        check(normalized.changed(rgba, {}, 0, 0, -1, PixelFormat::rgba8888).size() == 1 &&
                  normalized.canonical_format() == PixelFormat::rgba8888,
              "the first absorbed frame fixes the canonical byte order");
        check(normalized.changed(xrgb, {}, 0, 0, -1, PixelFormat::xrgb8888).empty() &&
                  normalized.canonical_format() == PixelFormat::rgba8888 &&
                  normalized.format_conversions() == 1 &&
                  normalized.is_exact(),
              "an identical image delivered in the other byte order is zero damage");
        check(normalized.last_frame()[pixel_offset(3, 3)] == std::byte{0x10} &&
                  normalized.last_frame()[pixel_offset(3, 3) + 2] == std::byte{0x30},
              "the canonical stays in its own byte order after a converted frame");
        auto changed_xrgb = xrgb;
        changed_xrgb[pixel_offset(40, 40) + 2] = std::byte{0x80};  // red in XRGB order
        auto converted = normalized.changed(changed_xrgb, {}, 0, 0, -1,
                                            PixelFormat::xrgb8888);
        check(converted.size() == 1 && converted.front() == Rect{32, 32, 32, 32},
              "a genuine RGB change in the converted order is reported in its tile");
        check(normalized.last_frame()[pixel_offset(40, 40)] == std::byte{0x80} &&
                  normalized.last_frame()[pixel_offset(40, 40) + 1] == std::byte{0x20} &&
                  normalized.last_frame()[pixel_offset(40, 40) + 2] == std::byte{0x30} &&
                  normalized.last_frame()[pixel_offset(40, 40) + 3] == std::byte{0xff},
              "converted pixels are folded into the canonical in canonical order, opaque");
        auto alpha_only = rgba;
        alpha_only[pixel_offset(40, 40)] = std::byte{0x80};
        alpha_only[pixel_offset(8, 8) + 3] = std::byte{0x00};
        alpha_only[pixel_offset(50, 10) + 3] = std::byte{0x7f};
        check(normalized.changed(alpha_only, {}, 0, 0, -1, PixelFormat::rgba8888).empty(),
              "alpha/X-only differences never become damage");
        check(normalized.changed_exact(changed_xrgb, 0, PixelFormat::xrgb8888).empty(),
              "an exact audit in the other byte order repairs nothing when nothing changed");
        // The latest-frame motion copy converts as well.
        auto moved = changed_xrgb;
        moved[pixel_offset(8, 8) + 1] = std::byte{0x77};
        const std::vector<Rect> corner{{0, 0, 16, 16}};
        static_cast<void>(normalized.accept_damage(moved, corner, 0, PixelFormat::xrgb8888));
        check(normalized.last_frame()[pixel_offset(8, 8)] == std::byte{0x10} &&
                  normalized.last_frame()[pixel_offset(8, 8) + 1] == std::byte{0x77} &&
                  normalized.last_frame()[pixel_offset(8, 8) + 2] == std::byte{0x30} &&
                  normalized.last_frame()[pixel_offset(8, 8) + 3] == std::byte{0xff},
              "latest-frame motion copies convert into the canonical order");
        // Reset lets the next frame choose the order again.
        normalized.reset();
        check(!normalized.canonical_format(),
              "reset forgets the canonical byte order");
        check(normalized.changed(xrgb, {}, 0, 0, -1, PixelFormat::xrgb8888).size() == 1 &&
                  normalized.canonical_format() == PixelFormat::xrgb8888,
              "after a reset the first frame fixes the order again");
        // Color #6's complete-scene path keeps its established reset on a
        // byte-order change: the frame is a first frame and the whole panel
        // is reported, exactly as the former displayd-side reset produced.
        TileDiffer complete(diff_width, diff_height, diff_stride, 32);
        static_cast<void>(complete.accept_full_frame(rgba, 0, PixelFormat::rgba8888));
        check(complete.canonical_format() == PixelFormat::rgba8888 &&
                  complete.accept_full_frame(rgba, 0, PixelFormat::rgba8888).empty(),
              "complete-scene path is stable for an identical frame in its own order");
        const auto reinitialised = complete.accept_full_frame(xrgb, 0, PixelFormat::xrgb8888);
        check(reinitialised.size() == 1 && complete.full_frame_delta().first_frame &&
                  complete.canonical_format() == PixelFormat::xrgb8888,
              "complete-scene path re-initialises on a byte-order change");
        // The straight-memcmp walk and the lane-split walk agree with the
        // single-read walk on converted frames.
        TileDiffer straight_walk(diff_width, diff_height, diff_stride, 32);
        straight_walk.set_single_read(false);
        static_cast<void>(straight_walk.changed(rgba, {}, 0, 0, -1, PixelFormat::rgba8888));
        check(straight_walk.changed(xrgb, {}, 0, 0, -1, PixelFormat::xrgb8888).empty() &&
                  straight_walk.changed(changed_xrgb, {}, 0, 0, -1,
                                        PixelFormat::xrgb8888) ==
                      std::vector<Rect>{{32, 32, 32, 32}},
              "the straight walk converts the other byte order identically");
    }

    {
        // RGB565: a 16-bit source expands to the same 32-bit canonical as the
        // equivalent 8-bit frame, so the differ reports the same damage.
        const auto pixel_offset = [&](std::uint32_t x, std::uint32_t y) {
            return static_cast<std::size_t>(y) * diff_stride +
                   static_cast<std::size_t>(x) * kBytesPerPixel;
        };
        constexpr std::uint32_t s565_stride = diff_width * 2;
        auto pack565 = [](std::uint32_t r, std::uint32_t g, std::uint32_t b) {
            return static_cast<std::uint16_t>(((r & 0x1fU) << 11) |
                                              ((g & 0x3fU) << 5) | (b & 0x1fU));
        };
        auto put565 = [&](std::vector<std::byte>& buffer, std::uint32_t x,
                          std::uint32_t y, std::uint16_t value) {
            const auto off = static_cast<std::size_t>(y) * s565_stride +
                             static_cast<std::size_t>(x) * 2U;
            buffer[off] = static_cast<std::byte>(value & 0xffU);
            buffer[off + 1] = static_cast<std::byte>(value >> 8U);
        };
        std::vector<std::byte> f565(
            static_cast<std::size_t>(s565_stride) * diff_height, std::byte{0});
        put565(f565, 40, 40, pack565(0x1f, 0x3f, 0x1f));  // white
        put565(f565, 8, 8, pack565(0x1f, 0, 0));          // pure red

        TileDiffer differ565(diff_width, diff_height, diff_stride, 32);
        check(differ565.changed(f565, {}, s565_stride, 0, -1, PixelFormat::rgb565)
                      .size() == 1 &&
                  differ565.canonical_format() == PixelFormat::xrgb8888,
              "a 565 first frame expands to the 32-bit canonical");
        // White (0x1f/0x3f/0x1f) bit-replicates to 0xff on every channel; the
        // canonical byte order is [blue, green, red, 0xff].
        check(differ565.last_frame()[pixel_offset(40, 40)] == std::byte{0xff} &&
                  differ565.last_frame()[pixel_offset(40, 40) + 1] == std::byte{0xff} &&
                  differ565.last_frame()[pixel_offset(40, 40) + 2] == std::byte{0xff} &&
                  differ565.last_frame()[pixel_offset(40, 40) + 3] == std::byte{0xff},
              "565 white expands to opaque 0xff/0xff/0xff in canonical order");
        // Pure red 5-bit 0x1f -> 8-bit 0xff; blue/green zero.
        check(differ565.last_frame()[pixel_offset(8, 8)] == std::byte{0x00} &&
                  differ565.last_frame()[pixel_offset(8, 8) + 1] == std::byte{0x00} &&
                  differ565.last_frame()[pixel_offset(8, 8) + 2] == std::byte{0xff},
              "565 pure red expands to red in canonical byte 2");
        check(differ565.changed(f565, {}, s565_stride, 0, -1, PixelFormat::rgb565)
                      .empty(),
              "an identical 565 frame is zero damage");
        auto f565_changed = f565;
        put565(f565_changed, 40, 40, pack565(0, 0, 0x1f));  // white -> blue
        auto d565 = differ565.changed(f565_changed, {}, s565_stride, 0, -1,
                                      PixelFormat::rgb565);
        check(d565.size() == 1 && d565.front() == Rect{32, 32, 32, 32},
              "a genuine 565 colour change is reported in its tile");
        // The complete-scene (#6) path also consumes 565.
        TileDiffer complete565(diff_width, diff_height, diff_stride, 32);
        static_cast<void>(complete565.accept_full_frame(f565, s565_stride,
                                                        PixelFormat::rgb565));
        check(complete565.canonical_format() == PixelFormat::xrgb8888 &&
                  complete565.accept_full_frame(f565, s565_stride,
                                                PixelFormat::rgb565).empty(),
              "the complete-scene path is stable for an identical 565 frame");
    }

    constexpr std::uint32_t padded_stride = diff_stride + 16;
    TileDiffer padded_differ(diff_width, diff_height, diff_stride, 32);
    std::vector<std::byte> padded_frame(
        static_cast<std::size_t>(padded_stride) * diff_height, std::byte{0});
    for (std::uint32_t y = 0; y < diff_height; ++y)
        std::fill(padded_frame.begin() + static_cast<std::ptrdiff_t>(
                      static_cast<std::size_t>(y) * padded_stride + diff_stride),
                  padded_frame.begin() + static_cast<std::ptrdiff_t>(
                      static_cast<std::size_t>(y + 1) * padded_stride),
                  std::byte{0x7e});
    changed = padded_differ.changed(padded_frame, {}, padded_stride);
    check(changed.size() == 1 && changed.front() == Rect{0, 0, 64, 64},
          "padded first frame is accepted at native visible geometry");
    check(padded_differ.last_frame().size() ==
              static_cast<std::size_t>(diff_stride) * diff_height &&
              padded_differ.last_frame()[diff_stride] == std::byte{0},
          "tile differ canonicalizes padded rows without copying padding");
    {
        TileDiffer full_frame(diff_width, diff_height, diff_stride, 32);
        const auto accepted = full_frame.accept_full_frame(
            padded_frame, padded_stride);
        const auto first_delta = full_frame.full_frame_delta();
        check(accepted == std::vector<Rect>{{0, 0, 64, 64}} &&
                  full_frame.is_exact() && full_frame.is_initialized() &&
                  full_frame.last_frame()[diff_stride] == std::byte{0} &&
                  full_frame.full_frame_change_intersects({0, 0, 64, 64}) &&
                  full_frame.full_frame_rgb_changed_pixels_in_rows(0, 32) ==
                      64U * 32U &&
                  full_frame.full_frame_rgb_changed_pixels_in_rows(32, 64) ==
                      64U * 32U &&
                  first_delta.first_frame &&
                  first_delta.rgb_changed_pixels == 64U * 64U &&
                  !first_delta.changed_target_has_color &&
                  first_delta.bounds == Rect{0, 0, 64, 64} &&
                  first_delta.generation == 1 &&
                  first_delta.scene_identity != 0,
              "unfiltered full-frame copy ignores padding and declares the whole panel");
        check(full_frame.accept_full_frame(padded_frame, padded_stride).empty() &&
                  full_frame.is_exact() &&
                  full_frame.full_frame_changed_damage().empty() &&
                  !full_frame.full_frame_change_intersects({0, 0, 64, 64}) &&
                  full_frame.full_frame_rgb_changed_pixels_in_rows(0, 64) == 0 &&
                  full_frame.full_frame_delta().rgb_changed_pixels == 0 &&
                  full_frame.full_frame_delta().generation == 1 &&
                  full_frame.full_frame_delta().scene_identity ==
                      first_delta.scene_identity,
              "an identical Color #6 frame is an exact whole-frame no-op");
        const auto ignored_pixel = static_cast<std::size_t>(12) * padded_stride +
                                   13 * kBytesPerPixel + 3;
        padded_frame[ignored_pixel] = std::byte{0x7e};
        check(full_frame.accept_full_frame(padded_frame, padded_stride).empty() &&
                  !full_frame.full_frame_change_intersects({0, 0, 64, 64}) &&
                  full_frame.full_frame_delta().rgb_changed_pixels == 0 &&
                  full_frame.full_frame_delta().ignored_byte_changed_pixels == 1 &&
                  full_frame.full_frame_delta().generation == 1 &&
                  full_frame.full_frame_delta().scene_identity ==
                      first_delta.scene_identity &&
                  full_frame.last_frame()[static_cast<std::size_t>(12) * diff_stride +
                                          13 * kBytesPerPixel + 3] ==
                      std::byte{0xff},
              "Color #6 ignores alpha/X churn and keeps its panel copy opaque");
        padded_frame[static_cast<std::size_t>(33) * padded_stride + 34 * 4] =
            std::byte{0x44};
        check(full_frame.accept_full_frame(padded_frame, padded_stride) == accepted &&
                  full_frame.last_frame()[static_cast<std::size_t>(33) * diff_stride +
                                          34 * 4] == std::byte{0x44} &&
                  full_frame.full_frame_changed_damage() ==
                      std::vector<Rect>{{34, 33, 1, 1}} &&
                  !full_frame.full_frame_change_intersects({0, 0, 32, 32}) &&
                  full_frame.full_frame_change_intersects({32, 32, 32, 32}) &&
                  full_frame.full_frame_rgb_changed_pixels_in_rows(0, 32) == 0 &&
                  full_frame.full_frame_rgb_changed_pixels_in_rows(32, 64) == 1 &&
                  full_frame.full_frame_delta().rgb_changed_pixels == 1 &&
                  full_frame.full_frame_delta().changed_target_has_color &&
                  full_frame.full_frame_delta().maximum_rgb_delta == 0x44 &&
                  full_frame.full_frame_delta().bounds == Rect{34, 33, 1, 1} &&
                  full_frame.full_frame_delta().generation == 2 &&
                  full_frame.full_frame_delta().scene_identity !=
                      first_delta.scene_identity,
              "one changed Color #6 pixel retains exact pixel-bounded partial damage");
        padded_frame[static_cast<std::size_t>(33) * padded_stride + 34 * 4] =
            std::byte{0};
        check(full_frame.accept_full_frame(padded_frame, padded_stride) == accepted &&
                  full_frame.full_frame_changed_damage() ==
                      std::vector<Rect>{{34, 33, 1, 1}} &&
                  full_frame.full_frame_delta().rgb_changed_pixels == 1 &&
                  !full_frame.full_frame_delta().changed_target_has_color &&
                  full_frame.full_frame_delta().generation == 3 &&
                  full_frame.full_frame_delta().scene_identity ==
                      first_delta.scene_identity,
              "Color #6 recognizes a transient scene returning to clean pixels");
        const auto left_status_pixel =
            static_cast<std::size_t>(20) * padded_stride + 2 * kBytesPerPixel;
        const auto right_status_pixel =
            static_cast<std::size_t>(20) * padded_stride + 60 * kBytesPerPixel;
        padded_frame[left_status_pixel] = std::byte{0x22};
        padded_frame[right_status_pixel] = std::byte{0x44};
        check(full_frame.accept_full_frame(padded_frame, padded_stride) == accepted &&
                  full_frame.full_frame_changed_damage() ==
                      std::vector<Rect>{{2, 20, 1, 1}, {60, 20, 1, 1}} &&
                  full_frame.full_frame_delta().rgb_changed_pixels == 2,
              "separate exact status changes do not bridge untouched row pixels");
        padded_frame[left_status_pixel] = std::byte{0};
        padded_frame[right_status_pixel] = std::byte{0};
        padded_frame[ignored_pixel] = std::byte{0};
        static_cast<void>(full_frame.accept_full_frame(
            padded_frame, padded_stride));
        const auto vertical_pixel =
            static_cast<std::size_t>(33) * padded_stride + 34 * kBytesPerPixel;
        const auto vertical_pixel_below =
            static_cast<std::size_t>(34) * padded_stride + 34 * kBytesPerPixel;
        const auto separated_same_tile =
            static_cast<std::size_t>(33) * padded_stride + 36 * kBytesPerPixel;
        padded_frame[vertical_pixel] = std::byte{0x11};
        padded_frame[vertical_pixel_below] = std::byte{0x11};
        padded_frame[separated_same_tile] = std::byte{0x22};
        static_cast<void>(full_frame.accept_full_frame(
            padded_frame, padded_stride));
        check(full_frame.full_frame_changed_damage() ==
                  std::vector<Rect>{{34, 33, 1, 2}, {36, 33, 1, 1}},
              "Color #6 keeps exact glyph runs separate inside one differ tile");
        padded_frame[vertical_pixel] = std::byte{0};
        padded_frame[vertical_pixel_below] = std::byte{0};
        padded_frame[separated_same_tile] = std::byte{0};
    }
    padded_frame[diff_stride] = std::byte{0x55};
    check(padded_differ.changed(padded_frame, {}, padded_stride).empty(),
          "changes in row padding do not create display damage");
    const auto padded_pixel = static_cast<std::size_t>(33) * padded_stride + 34 * 4;
    padded_frame[padded_pixel] = std::byte{0x44};
    changed = padded_differ.changed(padded_frame, {}, padded_stride);
    check(changed.size() == 1 && changed.front() == Rect{32, 32, 32, 32} &&
              padded_differ.last_frame()[static_cast<std::size_t>(33) * diff_stride + 34 * 4] ==
                  std::byte{0x44},
          "padded visible pixels are diffed into the canonical frame");
    const auto later_padded_pixel =
        static_cast<std::size_t>(61) * padded_stride + 58 * kBytesPerPixel;
    padded_frame[later_padded_pixel] = std::byte{0x66};
    changed = padded_differ.changed(padded_frame, {}, padded_stride);
    check(changed.size() == 1 && changed.front() == Rect{32, 32, 32, 32} &&
              padded_differ.last_frame()[static_cast<std::size_t>(61) * diff_stride +
                                         58 * kBytesPerPixel] == std::byte{0x66} &&
              padded_differ.changed(padded_frame, {}, padded_stride).empty(),
          "single-pass tile copy remembers changed rows without rereading the source");

    // The single-read walk (compare forward, stream the remainder through the
    // cached scratch row at the first mismatch) must be observationally
    // identical to the straight memcmp walk: same damage, same canonical
    // frame, same colour classification - across mid-row mismatches, hinted
    // walks, padded strides, and unchanged frames.
    {
        constexpr std::uint32_t eq_stride = diff_stride + 32;
        TileDiffer single(diff_width, diff_height, diff_stride, 32);
        TileDiffer straight(diff_width, diff_height, diff_stride, 32);
        straight.set_single_read(false);
        std::vector<std::byte> eq_frame(
            static_cast<std::size_t>(eq_stride) * diff_height, std::byte{0x20});
        const std::vector<Rect> eq_hints[] = {
            {},                       // full walk
            {{0, 0, 64, 64}},         // full-frame hint
            {{16, 16, 40, 40}},       // partial hint straddling tiles
        };
        std::uint32_t stamp = 1;
        for (int round = 0; round < 6; ++round) {
            // Mutations chosen to hit: first byte of a row, mid-row (after an
            // equal prefix, exercising the straddle clip), last visible byte,
            // a colour pixel, and a padding byte that must stay invisible.
            const std::size_t mutations[] = {
                static_cast<std::size_t>((round * 11) % diff_height) * eq_stride,
                static_cast<std::size_t>((round * 7 + 3) % diff_height) * eq_stride +
                    ((round % 2 == 0) ? 148 : 40 * kBytesPerPixel),
                static_cast<std::size_t>((round * 13 + 5) % diff_height) * eq_stride +
                    (diff_width - 1) * kBytesPerPixel,
                static_cast<std::size_t>((round * 5 + 1) % diff_height) * eq_stride +
                    diff_stride + 4, // padding
            };
            for (const auto offset : mutations)
                eq_frame[offset] = static_cast<std::byte>(0x30 + ((stamp++) % 0x4f));
            if (round == 4) { // colour change for classification parity
                const auto colour = static_cast<std::size_t>(50) * eq_stride +
                                    50 * kBytesPerPixel;
                eq_frame[colour] = std::byte{0x80};
                eq_frame[colour + 1] = std::byte{0x10};
            }
            const auto& hint = eq_hints[round % 3];
            const auto damage_single = single.changed(eq_frame, hint, eq_stride);
            const auto damage_straight = straight.changed(eq_frame, hint, eq_stride);
            check(damage_single == damage_straight,
                  "single-read walk reports identical damage");
            check(single.changed_content_has_color() ==
                      straight.changed_content_has_color(),
                  "single-read walk classifies colour identically");
            check(std::equal(single.last_frame().begin(), single.last_frame().end(),
                             straight.last_frame().begin(), straight.last_frame().end()),
                  "single-read walk folds an identical canonical frame");
        }
        check(single.changed(eq_frame, {}, eq_stride).empty() &&
                  straight.changed(eq_frame, {}, eq_stride).empty(),
              "both walks agree an unchanged frame has no damage");
    }

    // Lane-split normal scan must be indistinguishable from the serial walk:
    // same damage, same canonical bytes, same exactness and colour
    // classification - under position-unique content, a padded source stride
    // and both hinted and full scans. Color #6 scans the complete frame on
    // every present, so this is the path that runs lane-split in production.
    {
        constexpr std::uint32_t scan_width = 512;
        constexpr std::uint32_t scan_height = 640;
        constexpr std::uint32_t scan_stride = scan_width * kBytesPerPixel;
        constexpr std::uint32_t scan_source_stride = scan_stride + 128;
        TileDiffer scan_serial(scan_width, scan_height, scan_stride, 32);
        TileDiffer scan_lanes(scan_width, scan_height, scan_stride, 32);
        scan_serial.set_scan_lanes(1);
        scan_lanes.set_scan_lanes(4);
        const auto scan_hash = [](std::uint32_t x, std::uint32_t y,
                                  std::uint32_t salt) {
            return static_cast<std::byte>(
                (x * 29U + y * 23U + salt * 101U + (y >> 4) * 7U) & 0xFFU);
        };
        std::vector<std::byte> scan_base(
            static_cast<std::size_t>(scan_source_stride) * scan_height);
        for (std::uint32_t y = 0; y < scan_height; ++y)
            for (std::uint32_t x = 0; x < scan_width * kBytesPerPixel; ++x)
                scan_base[static_cast<std::size_t>(y) * scan_source_stride + x] =
                    scan_hash(x, y, 1);
        static_cast<void>(scan_serial.changed(scan_base, {}, scan_source_stride));
        static_cast<void>(scan_lanes.changed(scan_base, {}, scan_source_stride));
        auto scan_next = scan_base;
        // Mutate scattered regions, including colour-bearing bytes, leaving
        // untouched gaps so the differ must separate them.
        for (std::uint32_t y = 40; y < 200; ++y)
            for (std::uint32_t x = 64 * kBytesPerPixel;
                 x < 300 * kBytesPerPixel; ++x)
                scan_next[static_cast<std::size_t>(y) * scan_source_stride + x] =
                    scan_hash(x, y, 2);
        for (std::uint32_t y = 400; y < 639; ++y)
            for (std::uint32_t x = 0; x < 80 * kBytesPerPixel; ++x)
                scan_next[static_cast<std::size_t>(y) * scan_source_stride + x] =
                    scan_hash(x, y, 3);
        const auto serial_full =
            scan_serial.changed(scan_next, {}, scan_source_stride);
        const auto lanes_full =
            scan_lanes.changed(scan_next, {}, scan_source_stride);
        check(serial_full == lanes_full &&
                  scan_serial.is_exact() == scan_lanes.is_exact() &&
                  scan_serial.changed_content_has_color() ==
                      scan_lanes.changed_content_has_color() &&
                  std::equal(scan_serial.last_frame().begin(),
                             scan_serial.last_frame().end(),
                             scan_lanes.last_frame().begin()),
              "lane-split full scan matches the serial walk exactly");
        auto scan_third = scan_next;
        for (std::uint32_t y = 300; y < 360; ++y)
            for (std::uint32_t x = 200 * kBytesPerPixel;
                 x < 512 * kBytesPerPixel; ++x)
                scan_third[static_cast<std::size_t>(y) * scan_source_stride + x] =
                    scan_hash(x, y, 4);
        const std::vector<Rect> scan_hint{{0, 0, 512, 640}};
        const auto serial_hinted =
            scan_serial.changed(scan_third, scan_hint, scan_source_stride);
        const auto lanes_hinted =
            scan_lanes.changed(scan_third, scan_hint, scan_source_stride);
        check(serial_hinted == lanes_hinted &&
                  std::equal(scan_serial.last_frame().begin(),
                             scan_serial.last_frame().end(),
                             scan_lanes.last_frame().begin()),
              "lane-split hinted scan matches the serial walk exactly");
        // Two and three lanes are production candidates too; every count must
        // land on the same canonical bytes as the serial walk.
        for (std::uint32_t lanes = 2; lanes <= 4; ++lanes) {
            TileDiffer counted(scan_width, scan_height, scan_stride, 32);
            counted.set_scan_lanes(lanes);
            static_cast<void>(counted.changed(scan_base, {}, scan_source_stride));
            static_cast<void>(counted.changed(scan_next, {}, scan_source_stride));
            const auto counted_damage =
                counted.changed(scan_third, scan_hint, scan_source_stride);
            check(counted_damage == serial_hinted &&
                      std::equal(scan_serial.last_frame().begin(),
                                 scan_serial.last_frame().end(),
                                 counted.last_frame().begin()),
                      "every lane count agrees with the serial canonical frame");
        }
        TileDiffer scene_serial(scan_width, scan_height, scan_stride, 32);
        TileDiffer scene_lanes(scan_width, scan_height, scan_stride, 32);
        scene_serial.set_scan_lanes(1);
        scene_lanes.set_scan_lanes(4);
        const auto first_scene_serial = scene_serial.accept_full_frame(
            scan_base, scan_source_stride);
        const auto first_scene_lanes = scene_lanes.accept_full_frame(
            scan_base, scan_source_stride);
        const auto changed_scene_serial = scene_serial.accept_full_frame(
            scan_next, scan_source_stride);
        const auto changed_scene_lanes = scene_lanes.accept_full_frame(
            scan_next, scan_source_stride);
        const auto& serial_delta = scene_serial.full_frame_delta();
        const auto& lanes_delta = scene_lanes.full_frame_delta();
        check(first_scene_serial == first_scene_lanes &&
                  changed_scene_serial == changed_scene_lanes &&
                  serial_delta.rgb_changed_pixels == lanes_delta.rgb_changed_pixels &&
                  serial_delta.ignored_byte_changed_pixels ==
                      lanes_delta.ignored_byte_changed_pixels &&
                  serial_delta.maximum_rgb_delta == lanes_delta.maximum_rgb_delta &&
                  serial_delta.bounds == lanes_delta.bounds &&
                  serial_delta.scene_identity == lanes_delta.scene_identity &&
                  scene_serial.changed_content_has_color() ==
                      scene_lanes.changed_content_has_color() &&
                  std::equal(scene_serial.last_frame().begin(),
                             scene_serial.last_frame().end(),
                             scene_lanes.last_frame().begin()),
              "lane-split Color #6 scene gate matches the serial gate exactly");
    }

    // Latest-frame motion trusts conservative producer damage, copies every
    // declared row exactly, and defers cache-only colour classification until
    // the one terminal quality pass.
    {
        TileDiffer latest(diff_width, diff_height, diff_stride, 32);
        std::vector<std::byte> base(
            static_cast<std::size_t>(diff_stride) * diff_height, std::byte{0x10});
        check(latest.changed(base, {}).size() == 1,
              "latest-frame differ starts from a complete canonical frame");
        auto moving = base;
        for (std::uint32_t y = 0; y < diff_height; ++y) {
            const auto begin = moving.begin() +
                static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * diff_stride);
            std::fill(begin, begin + diff_width * kBytesPerPixel,
                      static_cast<std::byte>(0x20U + y));
        }
        moving[0] = std::byte{0x10};
        moving[1] = std::byte{0x80};
        const std::vector<Rect> whole_hint{{0, 0, 64, 64}};
        const auto accepted = latest.accept_damage(moving, whole_hint, diff_stride);
        check(accepted == whole_hint &&
                  std::equal(latest.last_frame().begin(), latest.last_frame().end(),
                             moving.begin()) &&
                  !latest.changed_content_has_color(),
              "latest-frame motion copies every declared pixel without classifying");
        latest.reclassify(whole_hint);
        check(latest.content_has_color(whole_hint),
              "terminal repair classifies the exact canonical motion region once");
        check(latest.changed(moving, {}, diff_stride).empty(),
              "full-resolution latest-frame canonical copy is stable at the exact tail");
    }

    PenRefreshGesture pen_refresh_gesture(600'000'000ULL, 20);
    check(pen_refresh_gesture.update(true, {100, 100}, 100'000'000ULL) ==
              PenRefreshGestureAction::none &&
              pen_refresh_gesture.update(false, {100, 100}, 500'000'000ULL) ==
              PenRefreshGestureAction::refresh,
          "short marker tap requests one panel refresh at pen-up");
    check(pen_refresh_gesture.update(true, {100, 100}, 1'000'000'000ULL) ==
              PenRefreshGestureAction::none &&
              pen_refresh_gesture.update(false, {100, 100}, 1'700'000'000ULL) ==
              PenRefreshGestureAction::open_quick_mode,
          "long stationary marker tap opens the E-Ink Center");
    check(pen_refresh_gesture.update(true, {100, 100}, 2'000'000'000ULL) ==
              PenRefreshGestureAction::none &&
              pen_refresh_gesture.update(true, {125, 100}, 2'300'000'000ULL) ==
              PenRefreshGestureAction::none &&
              pen_refresh_gesture.update(false, {100, 100}, 2'700'000'000ULL) ==
              PenRefreshGestureAction::refresh,
          "long moving marker contact refreshes instead of opening UI");
    pen_refresh_gesture.reset(true);
    check(pen_refresh_gesture.update(true, {100, 100}, 3'000'000'000ULL) ==
              PenRefreshGestureAction::none &&
              pen_refresh_gesture.update(false, {100, 100}, 3'700'000'000ULL) ==
              PenRefreshGestureAction::none,
          "enabling pen refresh mid-contact suppresses the incomplete gesture");

    InkState ink;
    check(speculative_ink_contact(true, false) &&
              !speculative_ink_contact(false, false) &&
              !speculative_ink_contact(true, true),
          "predictive ink follows pen contact but never paints eraser contact");
    ink.enable({0, 0, static_cast<std::int32_t>(kDisplayWidth),
                static_cast<std::int32_t>(kDisplayHeight)},
               0xff000000, 3);
    check(!ink.sample({static_cast<std::int32_t>(kDisplayWidth), 100},
                      2048, true, 999).has_value(),
          "ink surface excludes its right edge");
    const auto first_segment = ink.sample({100, 100}, 2048, true, 1000);
    check(first_segment && first_segment->from == Point{100, 100} &&
              first_segment->to == Point{100, 100},
          "first ink sample paints an immediate contact dot");
    const auto segment = ink.sample({110, 120}, 2048, true, 1010);
    check(segment.has_value() && ink.overlay_pending(), "second ink sample predicts a segment");
    ink.end_stroke(1020);
    ink.frame_committed(1019, hint_stroke_committed);
    check(ink.overlay_pending(), "old frame does not reconcile ink");
    ink.frame_committed(1021, hint_stroke_committed);
    check(!ink.overlay_pending() && ink.dirty_regions().empty(), "committed frame reconciles ink");

    InkLease ink_lease;
    ink_lease.activate("eink-center", 15'000, 1'000'000);
    check(ink_lease.owned_by("eink-center") && !ink_lease.owned_by("inkpad") &&
              !ink_lease.expired(15'000'999'999ULL),
          "ink control lease records an exclusive owner and finite deadline");
    check(!ink_lease.renew("inkpad", 15'000, 2'000'000) &&
              ink_lease.renew("eink-center", 15'000, 2'000'000),
          "only the active ink owner can renew its lease");
    check(ink_lease.expired(15'002'000'000ULL),
          "automatic ink lease eventually fails closed");
    ink_lease.activate("inkpad", 0, 100);
    check(!ink_lease.deadline_ns() && !ink_lease.expired(UINT64_MAX),
          "legacy explicit client may retain its enable-disable lifetime");
    ink_lease.clear();
    check(!ink_lease.owned_by("inkpad"), "clearing an ink lease drops ownership");

    InkOverlay overlay(50, 3);
    const auto event = [](std::uint64_t time, InkEventKind kind,
                          std::uint64_t observed = 0) {
        InkEventWire wire{};
        wire.magic = kInkMagic;
        wire.version = kInkProtocolVersion;
        wire.size = sizeof(wire);
        wire.kind = kind;
        wire.from_x = 10;
        wire.from_y = 10;
        wire.to_x = 20;
        wire.to_y = 20;
        wire.pressure = 1024;
        wire.width_px = 3;
        wire.rgba = 0xff000000U;
        wire.event_time_ns = time;
        wire.observed_time_ns = observed;
        return wire;
    };
    overlay.accept(event(100, InkEventKind::segment));
    overlay.accept(event(110, InkEventKind::stroke_end));
    check(overlay.reconcile(159, hint_stroke_committed).size() == 1,
          "predictive stroke survives frames inside reconciliation grace period");
    check(overlay.reconcile(160, hint_none).size() == 1,
          "frame without commit hint cannot discard predictive ink");
    check(overlay.reconcile(160, hint_stroke_committed).empty(),
          "new committed frame reconciles completed predictive stroke");
    overlay.accept(event(200, InkEventKind::segment));
    overlay.accept(event(201, InkEventKind::segment));
    overlay.accept(event(202, InkEventKind::segment));
    overlay.accept(event(203, InkEventKind::segment));
    check(overlay.pending_segments() == 3, "predictive overlay queue is bounded");
    overlay.accept(event(204, InkEventKind::clear));
    check(overlay.pending_segments() == 0, "predictive overlay clear drops retained strokes");

    for (const auto kind : {InkEventKind::segment, InkEventKind::stroke_end,
                            InkEventKind::clear, InkEventKind::stroke_begin,
                            InkEventKind::frame_commit, InkEventKind::session_start,
                            InkEventKind::panel_refresh}) {
        check(valid_ink_event_header(event(1, kind)),
              "protocol validator accepts every defined v3 ink event");
    }
    auto unknown_ink_event = event(1, static_cast<InkEventKind>(99));
    check(!valid_ink_event_header(unknown_ink_event),
          "protocol validator rejects unknown ink events");

    // A commit-aware client makes predictive ink the sole panel owner during
    // contact, then identifies the first Android frame known to contain the
    // final sample. A bounded fallback prevents a crashed app from wedging the
    // display after pen-up.
    InkOverlay gated_overlay(50, 16, 250, 2);
    auto session = event(0, InkEventKind::session_start, 900);
    session.reserved = ink_flag_explicit_frame_commits;
    gated_overlay.accept(session);
    gated_overlay.accept(event(100, InkEventKind::stroke_begin, 1000));
    gated_overlay.accept(event(105, InkEventKind::segment, 1005));
    check(gated_overlay.gate_frame(1010, hint_stroke_committed, 1010).action ==
              InkOverlay::FrameAction::hold,
          "commit-aware overlay holds Android frames while the pen is down");
    gated_overlay.accept(event(110, InkEventKind::stroke_end, 1020));
    const auto waiting = gated_overlay.gate_frame(1030, hint_stroke_committed, 1030);
    check(waiting.action == InkOverlay::FrameAction::wait_for_commit && waiting.wait_ns == 240,
          "pen-up waits only for the bounded explicit-commit window");
    auto commit = event(110, InkEventKind::frame_commit, 1040);
    commit.duration_ns = 4;
    commit.detail = 2;
    gated_overlay.accept(commit);
    check(gated_overlay.committed_frame_floor() == std::optional<std::uint64_t>{1040},
          "explicit watermark publishes the first eligible HWC frame time");
    check(gated_overlay.gate_frame(1039, hint_stroke_committed, 1041).action ==
              InkOverlay::FrameAction::wait_for_commit,
          "frame older than the completed app draw remains held");
    check(gated_overlay.gate_frame(1040, hint_stroke_committed, 1041).action ==
              InkOverlay::FrameAction::present,
          "frame at the explicit watermark floor may replace predictive ink");
    auto equal_commit = event(110, InkEventKind::frame_commit, 1045);
    gated_overlay.accept(equal_commit);
    check(gated_overlay.committed_frame_floor() == std::optional<std::uint64_t>{1045},
          "an equal sample watermark advances to the newest completed draw");
    check(gated_overlay.reconcile(1045, hint_stroke_committed).empty(),
          "explicitly committed frame retires the predictive stroke without replay");

    InkOverlay equal_timestamp_overlay(50, 16, 250, 2);
    equal_timestamp_overlay.accept(session);
    equal_timestamp_overlay.accept(event(100, InkEventKind::stroke_begin, 1000));
    equal_timestamp_overlay.accept(event(110, InkEventKind::segment, 1005));
    equal_timestamp_overlay.accept(event(110, InkEventKind::frame_commit, 1010));
    equal_timestamp_overlay.accept(event(110, InkEventKind::stroke_end, 1020));
    check(!equal_timestamp_overlay.committed_frame_floor(),
          "a pre-lift draw with the same sample timestamp cannot retire the stroke");

    gated_overlay.accept(session);
    gated_overlay.accept(event(200, InkEventKind::stroke_begin, 2000));
    gated_overlay.accept(event(210, InkEventKind::stroke_end, 2010));
    check(gated_overlay.gate_frame(220, hint_stroke_committed, 2259).action ==
              InkOverlay::FrameAction::wait_for_commit &&
          gated_overlay.gate_frame(220, hint_stroke_committed, 2260).action ==
              InkOverlay::FrameAction::present,
          "missing app commit falls back after a finite post-stroke wait");

    // Universal fast ink uses the real third-party app's untouched input and
    // recognizes its eventual pixels in a SurfaceFlinger frame. It does not
    // trust the global HWC stroke hint, because every app frame currently has
    // that hint; spatial coverage of the predicted path is the commit proof.
    InkOverlay automatic_overlay(50, 64, 250, 2);
    auto automatic_session = event(0, InkEventKind::session_start, 900);
    automatic_session.reserved = ink_flag_automatic_frame_commits;
    automatic_overlay.accept(automatic_session);
    automatic_overlay.accept(event(100, InkEventKind::stroke_begin, 1000));
    automatic_overlay.accept(event(105, InkEventKind::segment, 1005));
    automatic_overlay.accept(event(110, InkEventKind::stroke_end, 1020));
    constexpr std::uint32_t ink_match_width = 64;
    constexpr std::uint32_t ink_match_height = 64;
    constexpr std::uint32_t ink_match_stride = ink_match_width * 4;
    std::vector<std::byte> ink_baseline(
        static_cast<std::size_t>(ink_match_stride) * ink_match_height, std::byte{0});
    auto ink_candidate = ink_baseline;
    check(!automatic_overlay.observe_automatic_frame(
              ink_candidate, ink_match_stride, ink_baseline, ink_match_stride,
              110, 1030, ink_match_width, ink_match_height),
          "unchanged app frame cannot retire universal predictive ink");
    for (std::uint32_t x = 10; x <= 20; ++x) {
        const auto offset = static_cast<std::size_t>(x) * ink_match_stride + x * 4;
        ink_candidate[offset] = std::byte{0xff};
        ink_candidate[offset + 1] = std::byte{0xff};
        ink_candidate[offset + 2] = std::byte{0xff};
    }
    check(automatic_overlay.observe_automatic_frame(
              ink_candidate, ink_match_stride, ink_baseline, ink_match_stride,
              110, 1040, ink_match_width, ink_match_height),
          "app pixels covering the completed path publish an automatic commit");
    check(automatic_overlay.committed_frame_floor() == std::optional<std::uint64_t>{110} &&
              automatic_overlay.gate_frame(110, hint_none, 1040).action ==
                  InkOverlay::FrameAction::present,
          "automatic commit releases without relying on a global HWC hint");
    check(!automatic_overlay.pending_damage(ink_match_width, ink_match_height).empty(),
          "universal overlay publishes cleanup damage for every speculative pixel");
    check(automatic_overlay.reconcile(110, hint_none, 1040).empty(),
          "matched third-party app frame retires the speculative stroke");

    InkOverlay automatic_fallback(50, 64, 250, 2);
    automatic_fallback.accept(automatic_session);
    automatic_fallback.accept(event(200, InkEventKind::stroke_begin, 2000));
    automatic_fallback.accept(event(210, InkEventKind::segment, 2005));
    automatic_fallback.accept(event(220, InkEventKind::stroke_end, 2010));
    check(automatic_fallback.gate_frame(220, hint_none, 2259).action ==
              InkOverlay::FrameAction::wait_for_commit &&
          automatic_fallback.gate_frame(220, hint_none, 2260).action ==
              InkOverlay::FrameAction::present &&
          automatic_fallback.reconcile(220, hint_none, 2260).empty(),
          "unmatched third-party frame is released and cleaned after the bounded timeout");

    std::string rpc_error;
    const auto rpc = parse_json_rpc_request(
        R"({"jsonrpc":"2.0","id":7,"method":"wifi.connect","params":{"ssid":"A\"B"}})",
        rpc_error);
    check(rpc.has_value() && rpc->id == "7" && rpc->method == "wifi.connect",
          "JSON-RPC envelope parsing");
    check(json_string_field(rpc->raw, "ssid") == std::optional<std::string>{"A\"B"},
          "JSON string unescaping");
    check(json_rpc_error(*rpc, -1, "bad").find("\"id\":7") != std::string::npos,
          "JSON-RPC response preserves request id");

    PerformanceMetrics performance;
    performance.record_frame({true, false, 2, 2048, 10, 20, 30, 40, 50, 60});
    performance.record_ink(3, 100, 200, 300, true);
    performance.record_ink_input(5, 6);
    performance.record_ink_stroke(7, 8, 3);
    performance.record_ink_commit(9, 10, 2);
    performance.record_ink_frame_held(true);
    performance.record_ink_release(true);
    performance.record_ink_automatic_match();
    performance.record_motion_entry();
    performance.record_motion_fast_frame();
    performance.record_motion_skip();
    performance.record_motion_repaint_request();
    performance.record_motion_touch_entry();
    performance.record_motion_absorbed_repair();
    performance.set_motion_ghost_debt_threshold(1000);
    performance.record_motion_quality_settle(999, false);
    performance.record_motion_quality_settle(1000, true);
    performance.record_exact_repair();
    performance.record_admission_lock_wait(42);
    performance.record_motion_exit();
    performance.record_transport({true, true, true, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    performance.set_backend({1, 2, 1, 2048, 300, 400});
    performance.set_panel_queue(true, true, false, 4, 2, 1);
    const auto metrics_json = performance.to_json();
    // The two thresholds are deliberately asymmetric: area debt tracks visible
    // pigment load and was tightened; presentation count is only a backstop for
    // content that never accumulates area, and tightening both compounds into a
    // higher flash rate without evidence that count alone tracks ghosting.
    check(PolicyConfig{}.full_refresh_changed_pixels ==
              static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * 8 &&
              PolicyConfig{}.full_refresh_present_count == 900 &&
              PolicyConfig{}.minimum_full_refresh_interval_ns == 30'000'000'000ULL,
          "de-ghosting keeps the tightened area debt and the wider count backstop");
    {
        // Attribution: the same due refresh is reported by the threshold that
        // actually earned it.
        PolicyConfig cause_config;
        cause_config.full_refresh_changed_pixels = 100;
        cause_config.full_refresh_present_count = 4;
        cause_config.full_refresh_idle_ns = 0;
        cause_config.minimum_full_refresh_interval_ns = 0;
        DisplayPolicy by_area(cause_config);
        by_area.record_completed(UpdateMode::color, 500, 10);
        check(by_area.pending_full_refresh_cause() == FullRefreshCause::pixel_debt,
              "an area-driven cleanup is attributed to pixel debt");
        DisplayPolicy by_count(cause_config);
        for (int present = 0; present < 5; ++present)
            by_count.record_completed(UpdateMode::color, 1, 10 + present);
        check(by_count.pending_full_refresh_cause() == FullRefreshCause::present_count,
              "a count-driven cleanup is attributed to the backstop");
        check(std::string(full_refresh_cause_name(FullRefreshCause::motion_debt)) ==
                  "motion-debt",
              "refresh causes have stable names for the metrics HUD");
    }
    {
        // An obligation must survive having no further frames. Policy holds its
        // pending flag until a whole-panel refresh actually completes, so the
        // scheduler cannot conclude the debt was paid by a job that was
        // accepted and then cancelled.
        PolicyConfig owed_config;
        owed_config.full_refresh_changed_pixels = 10;
        owed_config.full_refresh_idle_ns = 0;
        owed_config.minimum_full_refresh_interval_ns = 0;
        DisplayPolicy owed(owed_config);
        owed.record_completed(UpdateMode::color, 100, 1000);
        check(owed.automatic_full_refresh_deadline().has_value(),
              "accumulated debt schedules a cleanup deadline");
        owed.mark_full_refresh_pending();
        check(!owed.automatic_full_refresh_deadline(),
              "a queued cleanup is not scheduled twice");
        // The panel owner cancelled it; no frame follows. The obligation is
        // still owed, and clears only when one completes.
        owed.record_completed(UpdateMode::mono_quality, 10, 2000);
        check(!owed.automatic_full_refresh_deadline(),
              "an unrelated completion does not discharge the obligation");
        owed.record_completed(UpdateMode::color_full, 0, 3000);
        owed.record_completed(UpdateMode::color, 100, 4000);
        check(owed.automatic_full_refresh_deadline().has_value(),
              "a completed whole-panel refresh clears the obligation");
    }
    check(metrics_json.find("\"refreshCauses\"") != std::string::npos &&
              metrics_json.find("\"tapCount\":") != std::string::npos,
          "refresh causes are published for attribution");
    check(metrics_json.find("\"auditFrames\":") != std::string::npos &&
              metrics_json.find("\"auditCorrectedPixels\":") != std::string::npos,
          "audit corrections are published");
    check(metrics_json.find("\"dmaSyncTimeouts\":") != std::string::npos &&
              metrics_json.find("\"cleanupInFlightDeferrals\":") != std::string::npos &&
              metrics_json.find("\"directQuarantines\":") != std::string::npos &&
              metrics_json.find("\"cleanupMaximumAgeNs\":") != std::string::npos &&
              metrics_json.find("\"directRecoveries\":") != std::string::npos,
          "direct-transport health is published for the metrics HUD");
    check(metrics_json.find("\"schemaVersion\":13") != std::string::npos &&
              metrics_json.find("\"frameProtocolVersion\":3") != std::string::npos &&
              metrics_json.find("\"direct\":1") != std::string::npos &&
              metrics_json.find("\"immediateFirstSegments\":1") != std::string::npos &&
              metrics_json.find("\"inkProtocolVersion\":3") != std::string::npos &&
              metrics_json.find("\"recentP95\"") != std::string::npos &&
              metrics_json.find("\"explicitReleases\":1") != std::string::npos &&
              metrics_json.find("\"automaticMatches\":1") != std::string::npos &&
              metrics_json.find("\"packetToAckNs\"") != std::string::npos &&
              metrics_json.find("\"postAckNs\"") != std::string::npos &&
              metrics_json.find("\"metadataDropped\":1") != std::string::npos &&
              metrics_json.find("\"fenceDeferred\":1") != std::string::npos &&
              metrics_json.find("\"motion\":{\"active\":0,\"entries\":1") !=
                  std::string::npos &&
              metrics_json.find("\"fastFrames\":1,\"skipped\":1") !=
                  std::string::npos &&
              metrics_json.find("\"touchEntries\":1,\"absorbedRepairs\":1") !=
                  std::string::npos &&
              metrics_json.find("\"qualitySettles\":2") != std::string::npos &&
              metrics_json.find("\"boundedSettles\":1") != std::string::npos &&
              metrics_json.find("\"ghostDebtFlashes\":1") != std::string::npos &&
              metrics_json.find("\"ghostDebtThresholdPixels\":1000") != std::string::npos &&
              metrics_json.find("\"lastGhostDebtPixels\":1000") != std::string::npos &&
              metrics_json.find("\"exactRepairs\":1") != std::string::npos &&
              metrics_json.find("\"admissionLockWaitNs\"") != std::string::npos &&
              metrics_json.find("\"panelQueue\":{\"executing\":1,\"pending\":1") !=
                  std::string::npos &&
              metrics_json.find("\"enqueued\":4,\"replaced\":2,\"completed\":1") !=
                  std::string::npos &&
              metrics_json.find("\"submittedRects\":1") != std::string::npos,
          "performance metrics expose transport, ink, and backend counters");

    const auto boost_root = std::filesystem::temp_directory_path() /
                            ("rm-cpu-boost-" + std::to_string(::getpid()));
    const auto policy_root = boost_root / "cpufreq/policy0";
    const auto thermal_root = boost_root / "thermal/thermal_zone0";
    std::filesystem::create_directories(policy_root);
    std::filesystem::create_directories(thermal_root);
    { std::ofstream(policy_root / "scaling_min_freq") << "400000\n"; }
    { std::ofstream(policy_root / "scaling_max_freq") << "1800000\n"; }
    { std::ofstream(policy_root / "scaling_available_frequencies")
          << "400000 800000 1200000 1800000\n"; }
    { std::ofstream(thermal_root / "type") << "cpu-thermal\n"; }
    { std::ofstream(thermal_root / "temp") << "45000\n"; }
    {
        CpuBoostController booster({(boost_root / "cpufreq").string(),
                                    (boost_root / "thermal").string(), 70000, 100});
        std::string boost_error;
        check(booster.initialize(boost_error) && booster.boost(20, boost_error),
              "CPU boost discovers policies and accepts a cool interaction");
        std::ifstream raised(policy_root / "scaling_min_freq");
        std::int64_t raised_value{};
        raised >> raised_value;
        check(raised_value == 1800000, "CPU boost raises only the policy minimum");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        std::ifstream restored(policy_root / "scaling_min_freq");
        std::int64_t restored_value{};
        restored >> restored_value;
        check(restored_value == 400000, "CPU boost restores the captured minimum");
        { std::ofstream(thermal_root / "temp") << "75000\n"; }
        boost_error.clear();
        check(!booster.boost(20, boost_error) && booster.status().suppressed == 1,
              "CPU boost thermal guard suppresses hot requests");
    }
    std::filesystem::remove_all(boost_root);

    // Tap-hold-slide gesture. Units are arbitrary ticks/pixels.
    TouchGestureDetector gesture({300, 5});
    check(gesture.on_down(0, 0, 0) == TouchGestureDetector::Transition::none, "touch down is quiet");
    check(gesture.on_move(0, 40, 100) == TouchGestureDetector::Transition::none,
          "a fling that slides before the hold elapses does not arm");
    check(gesture.on_move(0, 40, 400) == TouchGestureDetector::Transition::activate,
          "holding then sliding arms the quick mode");
    check(gesture.on_move(0, 80, 450) == TouchGestureDetector::Transition::none,
          "already-armed gesture reports no further activation");
    check(gesture.on_up(500) == TouchGestureDetector::Transition::deactivate,
          "releasing an armed gesture deactivates");
    TouchGestureDetector long_press({300, 5});
    static_cast<void>(long_press.on_down(0, 0, 0));
    check(long_press.on_move(1, 1, 400) == TouchGestureDetector::Transition::none,
          "a long press without a slide never arms");
    check(long_press.on_up(500) == TouchGestureDetector::Transition::none,
          "releasing an unarmed long press is quiet");

    // Dynamic-mode tuning round-trips through its key=value serialization.
    DisplayTuning tuning;
    check(!tuning.keep_wifi_awake_during_sleep,
          "Wi-Fi defaults to off during standby");
    tuning.keep_wifi_awake_during_sleep = true;
    tuning.finger_feedback_enabled = true;
    tuning.gesture_enabled = true;
    tuning.gesture_hold_ns = 250'000'000ULL;
    tuning.gesture_slide_px = 64;
    tuning.animation_detect_enabled = true;
    tuning.animation_area_fraction = 0.4;
    tuning.update_delay_enabled = true;
    tuning.update_delay_ns = 120'000'000ULL;
    tuning.auto_full_refresh_enabled = false;
    tuning.auto_full_refresh_interval_ns = 45'000'000'000ULL;
    tuning.refresh_after_taps = 12;
    tuning.ghost_debt_percent = 1250;
    tuning.ghost_debt_present_count = 321;
    tuning.settle_interval_ns = 275'000'000ULL;
    tuning.full_refresh_idle_ns = 725'000'000ULL;
    tuning.animation_detection_window_ns = 350'000'000ULL;
    tuning.animation_quiet_interval_ns = 650'000'000ULL;
    tuning.small_update_area_percent = 9;
    tuning.small_update_window_ns = 2'250'000'000ULL;
    tuning.override_full_refresh_interval_ns = 9'000'000'000ULL;
    tuning.motion_flash_debt_percent = 475;
    const auto reparsed = parse_display_tuning(serialize_display_tuning(tuning));
    check(reparsed.keep_wifi_awake_during_sleep &&
              reparsed.finger_feedback_enabled && reparsed.gesture_enabled &&
              reparsed.gesture_hold_ns == 250'000'000ULL &&
              reparsed.gesture_slide_px == 64 && reparsed.animation_detect_enabled &&
              reparsed.update_delay_enabled && reparsed.update_delay_ns == 120'000'000ULL &&
              !reparsed.auto_full_refresh_enabled &&
              reparsed.auto_full_refresh_interval_ns == 45'000'000'000ULL &&
              reparsed.refresh_after_taps == 12 &&
              reparsed.ghost_debt_percent == 1250 &&
              reparsed.ghost_debt_present_count == 321 &&
              reparsed.settle_interval_ns == 275'000'000ULL &&
              reparsed.full_refresh_idle_ns == 725'000'000ULL &&
              reparsed.animation_detection_window_ns == 350'000'000ULL &&
              reparsed.animation_quiet_interval_ns == 650'000'000ULL &&
              reparsed.small_update_area_percent == 9 &&
              reparsed.small_update_window_ns == 2'250'000'000ULL &&
              reparsed.override_full_refresh_interval_ns == 9'000'000'000ULL &&
              reparsed.motion_flash_debt_percent == 475,
          "display tuning round-trips");
    check(reparsed.animation_area_fraction > 0.39 && reparsed.animation_area_fraction < 0.41,
          "display tuning fraction round-trips");
    check(update_delay_remaining_ns(tuning, true, false, false,
                                    1'000'000'000ULL, 1'050'000'000ULL) ==
              70'000'000ULL,
          "update delay remains active for normal latest-frame admission");
    check(update_delay_remaining_ns(tuning, true, false, false,
                                    1'000'000'000ULL, 1'120'000'000ULL) == 0 &&
              update_delay_remaining_ns(tuning, false, false, false,
                                        1'000'000'000ULL, 1'050'000'000ULL) == 0 &&
              update_delay_remaining_ns(tuning, true, true, false,
                                        1'000'000'000ULL, 1'050'000'000ULL) == 0 &&
              update_delay_remaining_ns(tuning, true, false, true,
                                        1'000'000'000ULL, 1'050'000'000ULL) == 0,
          "expired, motion, forced, and ink frames bypass update delay");
    TapRefreshCounter tap_refresh;
    tap_refresh.set_threshold(3);
    check(!tap_refresh.completed_tap() && !tap_refresh.completed_tap() &&
              tap_refresh.completed_tap() && tap_refresh.completed_taps() == 0,
          "tap refresh triggers once at its completed-tap threshold");
    static_cast<void>(tap_refresh.completed_tap());
    tap_refresh.set_threshold(2);
    check(tap_refresh.completed_taps() == 0 && !tap_refresh.completed_tap() &&
              tap_refresh.completed_tap(),
          "tap refresh configuration changes cannot inherit an old app count");
    tap_refresh.set_threshold(0);
    check(!tap_refresh.completed_tap() && tap_refresh.completed_taps() == 0,
          "zero tap refresh threshold is disabled");
    check(tap_refresh_response_qualifies(100, 300, 250, 500),
          "a screen response during the threshold contact qualifies");
    check(!tap_refresh_response_qualifies(100, 300, 100, 500) &&
              !tap_refresh_response_qualifies(100, 300, 801, 500),
          "unchanged content and a later idle tick cannot claim a tap refresh");
    check(parse_display_tuning("animation_area_fraction=2.0\n").animation_area_fraction == 0.5,
          "out-of-range fraction keeps the default");
    const auto rejected_debt = parse_display_tuning(
        "ghost_debt_percent=0\n"
        "ghost_debt_present_count=0\n"
        "small_update_area_percent=101\n");
    check(rejected_debt.ghost_debt_percent == 800 &&
              rejected_debt.ghost_debt_present_count == 300 &&
              rejected_debt.small_update_area_percent == 15,
          "unsafe display debt values keep their defaults");
    const auto live_config = reparsed.dynamic_config();
    check(live_config.full_refresh_changed_pixels &&
              *live_config.full_refresh_changed_pixels ==
              static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * 1250 / 100 &&
              live_config.full_refresh_present_count &&
              *live_config.full_refresh_present_count == 321 &&
              live_config.settle_interval_ns &&
              *live_config.settle_interval_ns == 275'000'000ULL &&
              live_config.small_update_area_fraction &&
              *live_config.small_update_area_fraction > 0.089 &&
              *live_config.small_update_area_fraction < 0.091,
          "display tuning maps workbench units into live policy units");

    DisplayPolicy live_policy;
    auto live_first = live_policy.decide(hint_none, small, 1);
    live_policy.record_applied(live_first, small, 1);
    DynamicModeConfig live_override;
    live_override.full_refresh_changed_pixels = 1;
    live_override.full_refresh_present_count = 1000;
    live_override.full_refresh_idle_ns = 0;
    live_override.settle_interval_ns = 42'000'000ULL;
    live_policy.set_dynamic_config(live_override);
    const auto live_interactive = live_policy.decide(hint_interactive, small, 2);
    check(live_interactive.defer_for_settle &&
              live_interactive.settle_delay_ns == 42'000'000ULL,
          "live policy applies the workbench settle interval");
    const auto live_debt = live_policy.decide(hint_none, small, 31'000'000'001ULL);
    check(live_debt.mode == UpdateMode::color_full && live_debt.automatic_full_refresh,
          "live policy applies the workbench ghost-debt threshold");

    // Transient override and large-area animation detection in the policy.
    DisplayPolicy dynamic_policy;
    auto dynamic_decision = dynamic_policy.decide(hint_none, small, 1);
    dynamic_policy.record_applied(dynamic_decision, small, 1);
    dynamic_policy.set_transient_override(PolicyOverride::mono_fast);
    dynamic_decision = dynamic_policy.decide(hint_color, small, 100);
    check(dynamic_decision.mode == UpdateMode::mono_fast && !dynamic_decision.defer_for_settle,
          "transient override forces quick mode over content and base override");
    dynamic_policy.set_transient_override(PolicyOverride::automatic);
    const std::vector<Rect> full_panel{
        {0, 0, static_cast<std::int32_t>(kDisplayWidth), static_cast<std::int32_t>(kDisplayHeight)}};
    dynamic_policy.set_dynamic_config({true, 0.5});
    auto first_large = dynamic_policy.decide(hint_none, full_panel, 200);
    check(!first_large.defer_for_settle && first_large.mode != UpdateMode::mono_fast,
          "one large-area repaint remains a quality update");
    auto second_large = dynamic_policy.decide(hint_none, full_panel, 300);
    check(second_large.defer_for_settle && second_large.mode == UpdateMode::mono_quality,
          "repeated large repaint enters fast animation mode with a settled refresh");
    auto quiet_large = dynamic_policy.decide(hint_none, full_panel, 300'000'301);
    check(!quiet_large.defer_for_settle && quiet_large.mode != UpdateMode::mono_fast,
          "animation mode expires before a lone repaint after a quiet interval");
    dynamic_policy.set_dynamic_config({false, 0.5});
    check(dynamic_policy.decide(hint_none, full_panel, 300).mode != UpdateMode::mono_fast,
          "disabling animation detection stops forcing quick mode");

    DisplayPolicy pinned_color_animation;
    pinned_color_animation.set_override(PolicyOverride::color);
    auto pinned_prime = pinned_color_animation.decide(hint_color, small, 1);
    pinned_color_animation.record_applied(pinned_prime, small, 1);
    pinned_color_animation.set_dynamic_config({true, 0.5});
    auto pinned_first = pinned_color_animation.decide(hint_color, full_panel, 200);
    auto pinned_second = pinned_color_animation.decide(hint_color, full_panel, 300);
    check(!pinned_first.defer_for_settle && pinned_first.mode == UpdateMode::color &&
              pinned_second.defer_for_settle &&
              pinned_second.mode == UpdateMode::color &&
              pinned_second.settle_delay_ns == 250'000'000ULL,
          "large colour animation uses mono-fast before restoring the pinned colour mode");

    DisplayPolicy pinned_clean_animation;
    pinned_clean_animation.set_override(PolicyOverride::color_full_gpu_ghost);
    auto clean_prime = pinned_clean_animation.decide(hint_color, small, 1);
    pinned_clean_animation.record_applied(clean_prime, small, 1);
    pinned_clean_animation.set_dynamic_config({true, 0.5});
    static_cast<void>(pinned_clean_animation.decide(hint_color, full_panel, 200));
    const auto clean_animation =
        pinned_clean_animation.decide(hint_color, full_panel, 300);
    check(clean_animation.defer_for_settle &&
              clean_animation.mode == UpdateMode::color_full,
          "large animation restores Color clean with one quiet full settle");

    LargeAnimationDetector admission_animation;
    auto admission_observation = admission_animation.observe(
        true, false, kDisplayWidth * kDisplayHeight, kDisplayWidth * kDisplayHeight,
        0.5, 100, 250, 250);
    check(!admission_observation.active,
          "one pre-coalescing complete scene remains a settled candidate");
    admission_observation = admission_animation.observe(
        true, false, kDisplayWidth * kDisplayHeight, kDisplayWidth * kDisplayHeight,
        0.5, 200, 250, 250);
    check(admission_observation.active && admission_observation.entered,
          "two pre-coalescing complete scenes establish a large animation");
    const auto panel_pixel_count =
        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight;
    check(!large_animation_evidence_is_substantive(
              184, panel_pixel_count, 0.5) &&
              large_animation_evidence_is_substantive(
                  panel_pixel_count / 2, panel_pixel_count, 0.5) &&
              !large_animation_evidence_is_substantive(
                  panel_pixel_count, 0, 0.5),
          "producer-wide damage needs a substantive measured RGB delta");
    admission_observation = admission_animation.observe(
        true, false, 1, kDisplayWidth * kDisplayHeight,
        0.5, 451, 250, 250);
    check(!admission_observation.active,
          "pre-coalescing animation evidence expires after real quiet");

    DisplayPolicy coalesced_clean_animation;
    coalesced_clean_animation.set_override(PolicyOverride::color_full_gpu_ghost);
    auto coalesced_prime =
        coalesced_clean_animation.decide(hint_color, small, 1);
    coalesced_clean_animation.record_applied(coalesced_prime, small, 1);
    coalesced_clean_animation.set_dynamic_config({true, 0.5});
    const auto admitted_animation = coalesced_clean_animation.decide(
        hint_color, full_panel, 300, true);
    check(admitted_animation.defer_for_settle &&
              admitted_animation.mode == UpdateMode::color_full,
          "pre-coalescing evidence bypasses Color clean's missing first policy frame");

    const auto changed_animation_probe =
        large_animation_probe_decision(true, 600'000'000ULL);
    const auto stable_animation_probe =
        large_animation_probe_decision(false, 600'000'000ULL);
    check(changed_animation_probe.defer_for_settle &&
              changed_animation_probe.mode == UpdateMode::color_full &&
              changed_animation_probe.settle_delay_ns == 600'000'000ULL &&
              changed_animation_probe.full_refresh_cause ==
                  FullRefreshCause::motion_debt &&
              !stable_animation_probe.defer_for_settle &&
              stable_animation_probe.mode == UpdateMode::color_full &&
              stable_animation_probe.full_refresh_cause ==
                  FullRefreshCause::motion_debt,
          "Color clean keeps a changed exact probe fast and cleans only a stable probe");

    // The automatic de-ghosting full refresh is user-tunable: it can be turned
    // off entirely, and its minimum spacing overridden.
    DisplayPolicy refresh_off({100, 1, 100, 500, 1000});
    auto off_decision = refresh_off.decide(hint_none, small, 100);
    refresh_off.record_applied(off_decision, small, 100);
    refresh_off.set_dynamic_config({false, 0.5, false, 0});
    check(refresh_off.decide(hint_none, small, 5000).mode != UpdateMode::color_full,
          "disabling the automatic full refresh stops the periodic panel flash");
    refresh_off.set_dynamic_config({false, 0.5, true, 0});
    check(refresh_off.decide(hint_none, small, 6000).mode == UpdateMode::color_full,
          "re-enabling the automatic full refresh restores it");
    DisplayPolicy refresh_slow({100, 1, 100, 500, 1000});
    auto slow_decision = refresh_slow.decide(hint_none, small, 100);
    refresh_slow.record_applied(slow_decision, small, 100);
    refresh_slow.set_dynamic_config({false, 0.5, true, 100'000});
    check(refresh_slow.decide(hint_none, small, 5000).mode != UpdateMode::color_full,
          "a longer configured interval defers the automatic full refresh");
    check(refresh_slow.decide(hint_none, small, 200'000).mode == UpdateMode::color_full,
          "the automatic full refresh runs once the configured interval elapses");

    if (failures == 0) std::cout << "All core tests passed\n";
    return failures == 0 ? 0 : 1;
}
