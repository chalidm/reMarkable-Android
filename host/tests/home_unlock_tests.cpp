// SPDX-License-Identifier: GPL-3.0-or-later
#include "rm_android/home_unlock.hpp"
#include <cstdlib>
#include <iostream>

using namespace rm::android::unlock;
namespace {
unsigned checks = 0;
void check(bool condition, const char* message) {
    ++checks;
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}
}
int main() {
    const std::string request = "[Ask]\nId=homekey\nPID=123\nNotAfter=0\n";
    check(homekey_request(request, 100).has_value(), "live homekey metadata recognized");
    check(!homekey_request("[Ask]\nId=other\nPID=123\n", 0), "other password prompt cannot start UI");
    check(!homekey_request("Id=homekey\nPID=123\n", 0), "missing section rejected");
    check(!homekey_request("[Ask]\nId=homekey\nPID=0\n", 0), "zero PID rejected");
    check(!homekey_request("[Ask]\nId=homekey\nPID=-3\n", 0), "negative PID rejected");
    check(!homekey_request("[Ask]\nId=homekey\nPID=123tail\n", 0), "numeric garbage rejected");
    check(!homekey_request(request + "Id=homekey\n", 0), "duplicate ID rejected");
    check(!homekey_request(request + "PID=321\n", 0), "duplicate PID rejected");
    check(!homekey_request(request + "NotAfter=4\n", 0), "duplicate expiry rejected");
    check(!homekey_request("[Ask]\nId=homekey\nPID=123\nNotAfter=100\n", 100), "expired request rejected");
    check(homekey_request("[Ask]\nId=homekey\nPID=123\nNotAfter=101\n", 100).has_value(), "unexpired request accepted");
    check(homekey_request(request + "FutureKey=ignored\n", 0).has_value(), "unknown systemd metadata ignored");
    check(!homekey_request(std::string(8193, 'x'), 0), "oversized request rejected");
    check(!homekey_request(request + std::string(1, '\0'), 0), "embedded NUL rejected");

    const std::string mounted = "53 21 253:0 / /home rw,relatime - ext4 /dev/mapper/home-encrypted-disk rw\n";
    check(encrypted_home_mounted(mounted, 253, 0), "verified encrypted rw home");
    check(!encrypted_home_mounted(mounted, 253, 1), "wrong block device rejected");
    check(!encrypted_home_mounted("53 21 253:0 / /home ro - ext4 /dev/dm-0 ro\n", 253, 0), "read-only home rejected");
    check(!encrypted_home_mounted("53 21 253:0 /subdir /home rw - ext4 /dev/dm-0 rw\n", 253, 0), "bind mount rejected");
    check(!encrypted_home_mounted("53 21 0:1 / /home rw - tmpfs tmpfs rw\n", 253, 0), "tmpfs not encrypted home");
    check(!encrypted_home_mounted(mounted + mounted, 253, 0), "ambiguous stacked mounts rejected");
    check(!encrypted_home_mounted("53 21 253:0 / /home rw\n", 253, 0), "malformed mount rejected");

    check(decide({}) == Action::wait, "wait before encrypted home or PIN request");
    check(decide({true}) == Action::ready, "no-PIN boot does not start stock UI");
    check(decide({false, true}) == Action::start_stock_ui, "PIN request starts stock UI");
    check(decide({false, true, false, true}) == Action::wait, "wrong or unentered PIN cannot authorize Android");
    check(decide({true, false, false, true}) == Action::stop_stock_ui, "unlock must stop stock UI first");
    check(decide({true, false, false, true, false, true}) == Action::ready, "verified stop permits handoff");
    check(decide({true, false, false, true, true}) == Action::fail, "crashed UI fails closed even if mounted");
    check(decide({false, true, true}) == Action::fail, "cryptor failure is not authentication success");
    check(decide({false, false, false, true, false, true}) == Action::wait, "lost mount cannot authorize Android");
    std::cout << "Passed " << checks << " home-unlock checks\n";
}
