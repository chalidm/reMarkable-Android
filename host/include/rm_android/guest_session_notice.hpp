// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <string>
#include <string_view>

namespace rm::android::session {

// An ephemeral session generation, never a device identifier. Shared with
// NavigationGuidePolicy in E-Ink Center; only sessiond may publish it.
inline bool valid_guest_session_id(std::string_view id) {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return false;
        } else if (!((id[i] >= '0' && id[i] <= '9') ||
                     (id[i] >= 'a' && id[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

inline bool active_guest_session_notice(std::string_view value) {
    return value.substr(0, 8) == "android " &&
           valid_guest_session_id(value.substr(8));
}

inline std::string guest_session_notice(bool ready, std::string_view previous,
                                        std::string_view fresh_id) {
    if (!ready) return "inactive";
    // A broker restart must not create a new user session.
    if (active_guest_session_notice(previous)) return std::string(previous);
    if (!valid_guest_session_id(fresh_id)) return "inactive";
    return "android " + std::string(fresh_id);
}

} // namespace rm::android::session
