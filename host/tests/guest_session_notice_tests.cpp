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
    std::cout << "guest session notice tests passed\n";
}
