// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inklauncher;

import android.content.ComponentName;
import android.graphics.drawable.Drawable;

final class AppEntry {
    final CharSequence label;
    final ComponentName component;
    final Drawable icon;

    AppEntry(CharSequence label, ComponentName component, Drawable icon) {
        this.label = label;
        this.component = component;
        this.icon = icon;
    }
}
