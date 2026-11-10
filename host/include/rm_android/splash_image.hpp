// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <string>

namespace rm::android {

// Decodes a JPEG and scales it into a BGRA framebuffer, which is the byte
// order both the Quill panel buffer and the display backend use. The image is
// fitted without distortion and any unused panel rows/columns are filled
// white. This lets one reviewed handoff artwork serve both Paper Pro panel
// geometries without allowing a target mismatch to fail the display service.
//
// Shared by the standalone session-splash helper and by the display daemon,
// which paints the same frame from inside its own Quill session: a second
// process opening the vendor engine costs a full 3.3 s initialization and,
// worse, is a second panel owner in a window where exclusivity is the whole
// safety property (docs/SESSION_SWITCH.md).
[[nodiscard]] bool render_splash_bgra(const std::string& jpeg_path, unsigned char* destination,
                                      int stride, int width, int height, std::string& error);

} // namespace rm::android
