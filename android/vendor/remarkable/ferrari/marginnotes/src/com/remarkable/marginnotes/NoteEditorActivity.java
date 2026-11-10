// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.content.Intent;
import android.util.Log;
import com.remarkable.inkpad.DrawActivity;
import java.io.File;

/** The same drawing editor, hosted beside the private files it edits. */
public final class NoteEditorActivity extends DrawActivity {
    @Override protected File resolveBookDirectory(Intent intent) {
        final String target = intent == null ? null
                : intent.getStringExtra(NoteStorage.INKPAD_EXTRA_PACKAGE);
        if (!NoteStorage.validPackage(target)) return null;
        try {
            return NoteStorage.forPackage(this, target);
        } catch (RuntimeException error) {
            Log.w("MarginNotes", "could not open notebook for editing", error);
            return null;
        }
    }
}
