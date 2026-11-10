// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import com.remarkable.inkpad.Stroke;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/** Immutable page snapshot used by the manager and its thumbnail workers. */
final class NotePage {
    final long id;
    final int number;
    final int bookPageCount;
    final List<Stroke> strokes;
    final File contextFile;
    final int canvasWidth;
    final int canvasHeight;
    final long modifiedAt;

    NotePage(long id, int number, int bookPageCount, List<Stroke> strokes,
            File contextFile, int canvasWidth, int canvasHeight, long modifiedAt) {
        this.id = id;
        this.number = number;
        this.bookPageCount = bookPageCount;
        this.strokes = new ArrayList<>(strokes);
        this.contextFile = contextFile;
        this.canvasWidth = canvasWidth;
        this.canvasHeight = canvasHeight;
        this.modifiedAt = modifiedAt;
    }

    String cacheKey(String packageName, boolean background, int width, int height) {
        final long contextStamp = contextFile.isFile() ? contextFile.lastModified() : 0L;
        return packageName + ':' + id + ':' + modifiedAt + ':' + contextStamp + ':'
                + background + ':' + width + 'x' + height;
    }
}
