// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/xovi_session.hpp"

#include <cctype>
#include <sstream>
#include <vector>

namespace rm::android::xovi {
namespace {

bool has_line_in_section(std::string_view content, std::string_view section,
                         std::string_view expected) noexcept {
    std::size_t begin = 0;
    std::string_view current_section;
    while (begin <= content.size()) {
        const auto end = content.find('\n', begin);
        auto line = content.substr(begin, end == std::string_view::npos
                                              ? content.size() - begin
                                              : end - begin);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']')
            current_section = line;
        else if (current_section == section && line == expected)
            return true;
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return false;
}

bool has_environment_entry(std::string_view environment,
                           std::string_view expected) noexcept {
    std::size_t begin = 0;
    while (begin <= environment.size()) {
        const auto end = environment.find('\0', begin);
        const auto entry = environment.substr(
            begin, end == std::string_view::npos ? environment.size() - begin
                                                 : end - begin);
        if (entry == expected) return true;
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return false;
}

std::string unescape_mount_field(std::string_view field) {
    std::string result;
    result.reserve(field.size());
    for (std::size_t index = 0; index < field.size(); ++index) {
        if (field[index] == '\\' && index + 3 < field.size() &&
            field[index + 1] >= '0' && field[index + 1] <= '7' &&
            field[index + 2] >= '0' && field[index + 2] <= '7' &&
            field[index + 3] >= '0' && field[index + 3] <= '7') {
            const unsigned value = static_cast<unsigned>(field[index + 1] - '0') * 64U +
                                   static_cast<unsigned>(field[index + 2] - '0') * 8U +
                                   static_cast<unsigned>(field[index + 3] - '0');
            result.push_back(static_cast<char>(value));
            index += 3;
            continue;
        }
        result.push_back(field[index]);
    }
    return result;
}

} // namespace

bool preference_enabled(std::string_view value) noexcept {
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\t' ||
            value.front() == '\r' || value.front() == '\n'))
        value.remove_prefix(1);
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' ||
            value.back() == '\r' || value.back() == '\n'))
        value.remove_suffix(1);
    return value == "enabled";
}

bool safe_systemd_path(std::string_view value) noexcept {
    if (value.empty() || value.front() != '/') return false;
    for (const unsigned char character : value) {
        if (std::isalnum(character) != 0) continue;
        switch (character) {
            case '/':
            case '_':
            case '-':
            case '.':
            case '+':
            case '@':
                continue;
            default:
                return false;
        }
    }
    return value.find("/../") == std::string_view::npos &&
           !value.ends_with("/..") && !value.starts_with("/../");
}

std::string service_root_environment(std::string_view service_root) {
    std::string result{service_root};
    if (!result.empty() && result.back() != '/') result.push_back('/');
    return result;
}

std::optional<std::string> make_dropin(std::string_view library,
                                      std::string_view service_root) {
    if (!safe_systemd_path(library) || !safe_systemd_path(service_root))
        return std::nullopt;
    const std::string root = service_root_environment(service_root);
    return "# Managed by rm-android-sessiond; do not run xovi/start on this root.\n"
           "[Service]\n"
           "Environment=\"LD_PRELOAD=" + std::string(library) + "\"\n"
           "Environment=\"XOVI_ROOT=" + root + "\"\n"
           "Environment=\"QML_DISABLE_DISK_CACHE=1\"\n"
           "Environment=\"QML_XHR_ALLOW_FILE_WRITE=1\"\n"
           "Environment=\"QML_XHR_ALLOW_FILE_READ=1\"\n";
}

bool guard_content_valid(std::string_view content, std::string_view grant_file,
                         std::string_view display_unit) {
    constexpr std::string_view unit_section = "[Unit]";
    return has_line_in_section(
               content, unit_section,
               "ConditionPathExists=" + std::string(grant_file)) &&
           has_line_in_section(content, unit_section, "OnFailure=") &&
           has_line_in_section(content, unit_section,
                               "Conflicts=" + std::string(display_unit)) &&
           has_line_in_section(content, unit_section,
                               "After=" + std::string(display_unit));
}

DropinMount classify_dropin_mount(std::string_view mountinfo,
                                  std::string_view dropin_directory) {
    DropinMount result = DropinMount::none;
    std::istringstream lines{std::string(mountinfo)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields_stream{line};
        std::vector<std::string> fields;
        std::string field;
        while (fields_stream >> field) fields.push_back(field);
        if (fields.size() < 8 || unescape_mount_field(fields[4]) != dropin_directory)
            continue;
        std::size_t separator = 0;
        while (separator < fields.size() && fields[separator] != "-") ++separator;
        if (separator >= fields.size() || separator + 2 >= fields.size())
            return DropinMount::foreign;
        const std::string& filesystem = fields[separator + 1];
        const std::string source = unescape_mount_field(fields[separator + 2]);
        if (filesystem != "tmpfs" || source != "tmpfs")
            return DropinMount::foreign;
        result = DropinMount::upstream_tmpfs;
    }
    return result;
}

bool process_environment_matches(std::string_view environment,
                                 std::string_view library,
                                 std::string_view service_root) {
    const std::string preload = "LD_PRELOAD=" + std::string(library);
    const std::string root =
        "XOVI_ROOT=" + service_root_environment(service_root);
    return has_environment_entry(environment, preload) &&
           has_environment_entry(environment, root);
}

bool process_maps_library(std::string_view maps,
                          std::string_view library) noexcept {
    std::size_t begin = 0;
    while (begin <= maps.size()) {
        const auto end = maps.find('\n', begin);
        const auto line = maps.substr(begin, end == std::string_view::npos
                                                ? maps.size() - begin
                                                : end - begin);
        const auto location = line.find(library);
        if (location != std::string_view::npos && location > 0 &&
            line[location - 1] == ' ') {
            const auto after = location + library.size();
            if (after == line.size() || line.substr(after) == " (deleted)")
                return true;
        }
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return false;
}

} // namespace rm::android::xovi
