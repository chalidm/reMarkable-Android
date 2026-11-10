// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace rm::android::xovi {

// XOVI's upstream launcher mounts tmpfs over xochitl.service.d. On the Android
// host that hides the session broker's Condition/Conflicts safety gate, so the
// broker must distinguish that known overlay from an unrelated mount it must
// never unmount automatically.
enum class DropinMount {
    none,
    upstream_tmpfs,
    foreign,
};

[[nodiscard]] bool preference_enabled(std::string_view value) noexcept;

// Only fixed, unambiguous absolute paths may be interpolated into a systemd
// Environment= assignment. Keeping this deliberately narrower than systemd's
// full quoting grammar makes the generated drop-in auditable byte-for-byte.
[[nodiscard]] bool safe_systemd_path(std::string_view value) noexcept;

[[nodiscard]] std::string service_root_environment(std::string_view service_root);

// Returns nullopt for an unsafe path instead of emitting a partially escaped
// unit fragment.
[[nodiscard]] std::optional<std::string> make_dropin(
    std::string_view library, std::string_view service_root);

[[nodiscard]] bool guard_content_valid(std::string_view content,
                                       std::string_view grant_file,
                                       std::string_view display_unit);

[[nodiscard]] DropinMount classify_dropin_mount(
    std::string_view mountinfo, std::string_view dropin_directory);

[[nodiscard]] bool process_environment_matches(
    std::string_view environment, std::string_view library,
    std::string_view service_root);

[[nodiscard]] bool process_maps_library(std::string_view maps,
                                        std::string_view library) noexcept;

} // namespace rm::android::xovi
