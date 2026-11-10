// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/json_rpc.hpp"

#include <charconv>
#include <cctype>

namespace rm::android {
namespace {
// Deliberately limited to the local protocol documented in json_rpc.hpp.
// This textual search does not establish JSON structure or field scope.
std::optional<std::size_t> value_start(std::string_view input, std::string_view field) {
    const std::string needle = "\"" + std::string(field) + "\"";
    auto position = input.find(needle);
    if (position == std::string_view::npos) return std::nullopt;
    position = input.find(':', position + needle.size());
    if (position == std::string_view::npos) return std::nullopt;
    ++position;
    while (position < input.size() && std::isspace(static_cast<unsigned char>(input[position]))) ++position;
    return position;
}
}

std::optional<std::string> json_string_field(std::string_view input, std::string_view field) {
    auto position_value = value_start(input, field);
    if (!position_value || *position_value >= input.size() || input[*position_value] != '"') return std::nullopt;
    std::size_t position = *position_value + 1;
    std::string result;
    while (position < input.size()) {
        const char value = input[position++];
        if (value == '"') return result;
        if (value != '\\') { result.push_back(value); continue; }
        if (position >= input.size()) return std::nullopt;
        const char escape = input[position++];
        switch (escape) {
        case '"': case '\\': case '/': result.push_back(escape); break;
        case 'b': result.push_back('\b'); break;
        case 'f': result.push_back('\f'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        default: return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::int64_t> json_integer_field(std::string_view input, std::string_view field) {
    auto position_value = value_start(input, field);
    if (!position_value) return std::nullopt;
    std::size_t end = *position_value;
    if (end < input.size() && input[end] == '-') ++end;
    while (end < input.size() && std::isdigit(static_cast<unsigned char>(input[end]))) ++end;
    if (end == *position_value) return std::nullopt;
    std::int64_t result{};
    const auto parse = std::from_chars(input.data() + *position_value, input.data() + end, result);
    if (parse.ec != std::errc{}) return std::nullopt;
    return result;
}

std::optional<JsonRpcRequest> parse_json_rpc_request(std::string_view input, std::string& error) {
    if (input.empty() || input.size() > 16384 || input.front() != '{' || input.back() != '}') {
        error = "request must be one JSON object no larger than 16 KiB";
        return std::nullopt;
    }
    const auto version = json_string_field(input, "jsonrpc");
    const auto method = json_string_field(input, "method");
    if (!version || *version != "2.0" || !method || method->empty()) {
        error = "invalid JSON-RPC 2.0 envelope";
        return std::nullopt;
    }
    JsonRpcRequest request;
    request.method = *method;
    request.raw = std::string(input);
    if (const auto id_string = json_string_field(input, "id")) request.id = "\"" + json_escape(*id_string) + "\"";
    else if (const auto id_number = json_integer_field(input, "id")) request.id = std::to_string(*id_number);
    return request;
}

std::string json_escape(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char character : value) {
        switch (character) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (character < 0x20) {
                result += "\\u00";
                result.push_back(hex[character >> 4]);
                result.push_back(hex[character & 0xf]);
            } else result.push_back(static_cast<char>(character));
        }
    }
    return result;
}

std::string json_rpc_result(const JsonRpcRequest& request, std::string_view result) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + request.id + ",\"result\":" +
           std::string(result) + "}\n";
}

std::string json_rpc_error(const JsonRpcRequest& request, int code, std::string_view message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + request.id + ",\"error\":{\"code\":" +
           std::to_string(code) + ",\"message\":\"" + json_escape(message) + "\"}}\n";
}
} // namespace rm::android
