// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <optional>

namespace rm::android::hall {

enum class Transition {
    none,
    lid_opened,
    lid_closed,
    pen_removed,
    pen_inserted,
};

// Tracks the two logical switches exposed by the Paper Pro's shared
// gpio-hall-sensors evdev device. The first observation establishes a
// baseline and is deliberately quiet: starting a daemon while the folio is
// closed or the pen is already detached must not synthesize an edge.
class SwitchTracker {
  public:
    Transition observe_lid(bool closed);
    Transition observe_pen(bool inserted);

    const std::optional<bool>& lid_closed() const { return lid_closed_; }
    const std::optional<bool>& pen_inserted() const { return pen_inserted_; }
    bool complete() const { return lid_closed_.has_value() && pen_inserted_.has_value(); }

  private:
    std::optional<bool> lid_closed_;
    std::optional<bool> pen_inserted_;
};

}  // namespace rm::android::hall
