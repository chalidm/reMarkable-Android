// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstddef>
#include <string>
#include <sys/types.h>

namespace rm::android {

// Standby frames cross the container boundary through fixed paths. Keep the
// promotion atomic so displayd can never observe a truncated replacement,
// and make the rename durable because the selected image is user state.
[[nodiscard]] bool standby_frame_has_exact_size(const std::string& path,
                                                 std::size_t expected_bytes);
[[nodiscard]] bool copy_standby_frame_atomic(const std::string& source,
                                             const std::string& destination,
                                             std::size_t expected_bytes,
                                             mode_t destination_mode,
                                             std::string& error);
[[nodiscard]] bool remove_standby_frame(const std::string& path,
                                        std::string& error);

} // namespace rm::android
