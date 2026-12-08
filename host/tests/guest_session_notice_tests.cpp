// SPDX-License-Identifier: GPL-3.0-or-later
#include "rm_android/guest_session_notice.hpp"
#include <cstdlib>
#include <iostream>

int main() {
    using namespace rm::android::session;
    const std::string a = "aaaaaaaa-1234-4567-8901-123456789abc";
    const std::string b = "bbbbbbbb-1234-4567-8901-123456789abc";
    const auto check = [](bool ok) { if (!ok) std::abort(); };
    check(guest_session_notice(false, "android " + a, b) == "inactive");
    check(guest_session_notice(true, "inactive", a) == "android " + a);
    check(guest_session_notice(true, "android " + a, b) == "android " + a);
    check(guest_session_notice(true, "inactive", b) == "android " + b);
    check(guest_session_notice(true, "", "") == "inactive");
    for (const auto& invalid : {"", "android ", "android ../../bad",
                               "android aaaaaaaa-1234-4567-8901-123456789abz",
                               "android aaaaaaaa-1234-4567-8901-123456789abc\n"})
        check(!active_guest_session_notice(invalid));

    const auto sample = parse_cpu_sample("cpu  100 5 50 800 40 3 2 0 7 0");
    check(sample && sample->idle == 840 && sample->total == 1000);
    for (const char* invalid : {"", "cpu0 1 2 3 4", "cpu  1 2 3", "cpu  1 x 3 4",
                                "cpu  0 0 0 0", "intr 1 2 3 4"})
        check(!parse_cpu_sample(invalid));
    check(parse_cpu_sample("cpu  1 2 3 4") && parse_cpu_sample("cpu  1 2 3 4")->idle == 4);

    // A busy start-up holds the notice until one half-idle window.
    GuestSettleGate gate;
    CpuSample busy{0, 0};
    const auto advance = [](CpuSample s, std::uint64_t idle, std::uint64_t total) {
        return CpuSample{s.idle + idle, s.total + total};
    };
    check(!gate.settled(busy, 0));                              // opens a window
    busy = advance(busy, 5, 400);
    check(!gate.settled(busy, 1000));                           // window too short
    busy = advance(busy, 5, 400);
    check(!gate.settled(busy, 2000));                           // 1% idle: still busy
    busy = advance(busy, 150, 400);
    check(!gate.settled(busy, 3000));
    busy = advance(busy, 300, 400);
    check(gate.settled(busy, 4000) && gate.settled_by_idle());  // 56% idle over 2 s
    check(gate.settled(busy, 4500));                            // latched
    gate.reset();
    check(!gate.settled(busy, 10000));
    check(gate.waited_ms(15000) == 5000);
    check(gate.settled(busy, 10000 + GuestSettleGate::limit_ms) && !gate.settled_by_idle());
    gate.reset();
    check(gate.settled(std::nullopt, 0) && !gate.settled_by_idle());  // no reading
    gate.reset();
    check(!gate.settled(CpuSample{500, 1000}, 0));
    check(!gate.settled(CpuSample{10, 20}, 3000));              // counters reset: new window
    check(gate.settled(CpuSample{1010, 2020}, 5000));
    std::cout << "guest session notice tests passed\n";
}
