// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace rm::android {

// Restricted field extractors for the project's bounded local control protocol,
// not a general JSON parser or validator. Keys are found textually, without
// object/nesting or duplicate-key validation; Unicode escapes are unsupported.
// Parse success does not authenticate a peer or authorize a method. Callers
// must authenticate the Unix-socket peer and validate/authorize each operation.
// Do not reuse for untrusted/public network input: that requires a proper JSON
// parser with schema validation, plus its own authentication and size limits.
struct JsonRpcRequest {
    std::string id{"null"};
    std::string method;
    std::string raw;
};

[[nodiscard]] std::optional<JsonRpcRequest> parse_json_rpc_request(std::string_view input,
                                                                   std::string& error);
[[nodiscard]] std::optional<std::string> json_string_field(std::string_view input,
                                                           std::string_view field);
[[nodiscard]] std::optional<std::int64_t> json_integer_field(std::string_view input,
                                                             std::string_view field);
[[nodiscard]] std::string json_escape(std::string_view value);
[[nodiscard]] std::string json_rpc_result(const JsonRpcRequest& request, std::string_view result);
[[nodiscard]] std::string json_rpc_error(const JsonRpcRequest& request, int code,
                                         std::string_view message);

} // namespace rm::android
