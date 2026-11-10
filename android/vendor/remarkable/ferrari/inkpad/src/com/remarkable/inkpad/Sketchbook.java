// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inkpad;

import android.util.Log;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;

/** The pages and their strokes, with just enough persistence to survive being
 *  killed.
 *
 *  Saving is not a feature request - it is a consequence of the device. This
 *  build runs with ro.config.low_ram, which trims background processes hard,
 *  so an in-memory-only sketch would routinely be gone by the time the user
 *  came back to it. The format is deliberately trivial and versioned; if it
 *  ever fails to parse, the sketchbook opens empty rather than refusing to
 *  start.
 *
 *  Version 2 gives every page a stable identifier. Margin Notes keys each
 *  page's captured screen context to that identifier, so pages can be added
 *  or reordered without their context images drifting to the wrong page.
 *  Version 1 books (both InkPad's own and early margin books) load
 *  losslessly and are rewritten as version 2 on the next save.
 */
public final class Sketchbook {

    private static final String TAG = "InkPad";
    private static final String FILE_NAME = "sketchbook.bin";
    private static final int FORMAT_VERSION_IDS = 2;
    private static final int FORMAT_VERSION_PLAIN = 1;
    /** A guard against a runaway file, not a product limit. */
    private static final int MAXIMUM_PAGES = 200;

    /** One page: a stable identity plus its strokes in drawing order. */
    public static final class Page {
        public final long id;
        public final List<Stroke> strokes = new ArrayList<>();

        Page(long id) {
            this.id = id;
        }
    }

    private final List<Page> pages = new ArrayList<>();
    private int current;
    private long nextPageId = 1;

    public Sketchbook() {
        pages.add(new Page(nextPageId++));
    }

    public List<Stroke> currentPage() {
        return pages.get(current).strokes;
    }

    /** Stable identity of the page currently shown. */
    public long currentPageId() {
        return pages.get(current).id;
    }

    public int pageNumber() {
        return current + 1;
    }

    public int pageCount() {
        return pages.size();
    }

    /** Every page identity in order; margin context images are keyed by these. */
    public List<Long> pageIds() {
        final List<Long> ids = new ArrayList<>(pages.size());
        for (Page page : pages) ids.add(page.id);
        return ids;
    }

    /** True when no page in the whole book holds a stroke. */
    public boolean isEmpty() {
        for (Page page : pages) {
            if (!page.strokes.isEmpty()) return false;
        }
        return true;
    }

    public boolean hasPrevious() {
        return current > 0;
    }

    public boolean hasNext() {
        return current < pages.size() - 1;
    }

    public void previous() {
        if (hasPrevious()) current--;
    }

    public void next() {
        if (hasNext()) current++;
    }

    /** Adds a page after the current one and moves to it. */
    public void addPage() {
        if (pages.size() >= MAXIMUM_PAGES) return;
        current++;
        pages.add(current, new Page(nextPageId++));
    }

    /** Empties the current page; the page itself stays, so the page numbering
     *  the user is looking at does not shift under them. */
    public void clearPage() {
        currentPage().clear();
    }

    public void undo() {
        final List<Stroke> page = currentPage();
        if (!page.isEmpty()) page.remove(page.size() - 1);
    }

    public void load(File directory) {
        final File file = new File(directory, FILE_NAME);
        if (!file.isFile()) return;
        try (DataInputStream input = new DataInputStream(new FileInputStream(file))) {
            final int version = input.readInt();
            if (version != FORMAT_VERSION_PLAIN && version != FORMAT_VERSION_IDS) {
                Log.w(TAG, "leaving sketchbook of unknown version " + version + " untouched");
                return;
            }
            final int pageCount = input.readInt();
            if (pageCount <= 0 || pageCount > MAXIMUM_PAGES) return;
            final List<Page> loaded = new ArrayList<>(pageCount);
            long highestId = 0;
            for (int index = 0; index < pageCount; index++) {
                final long id = version == FORMAT_VERSION_IDS ? input.readLong() : index + 1L;
                if (id <= 0) throw new IOException("bad page id");
                highestId = Math.max(highestId, id);
                final Page page = new Page(id);
                final int strokeCount = input.readInt();
                for (int stroke = 0; stroke < strokeCount; stroke++) {
                    final int color = input.readInt();
                    final boolean eraser = input.readBoolean();
                    final int length = input.readInt();
                    if (length < 0 || length % 3 != 0) throw new IOException("bad stroke length");
                    final float[] raw = new float[length];
                    for (int value = 0; value < length; value++) raw[value] = input.readFloat();
                    page.strokes.add(Stroke.fromRaw(color, eraser, raw, length));
                }
                loaded.add(page);
            }
            final int savedCurrent = input.readInt();
            pages.clear();
            pages.addAll(loaded);
            current = savedCurrent >= 0 && savedCurrent < pages.size() ? savedCurrent : 0;
            nextPageId = highestId + 1;
        } catch (IOException | RuntimeException problem) {
            // A half-written file from a kill mid-save is the expected way to
            // get here. Start clean rather than making the app unopenable.
            Log.w(TAG, "discarding unreadable sketchbook: " + problem);
            pages.clear();
            nextPageId = 1;
            pages.add(new Page(nextPageId++));
            current = 0;
        }
    }

    public void save(File directory) {
        final File file = new File(directory, FILE_NAME);
        final File temporary = new File(directory, FILE_NAME + ".tmp");
        try (DataOutputStream output = new DataOutputStream(new FileOutputStream(temporary))) {
            output.writeInt(FORMAT_VERSION_IDS);
            output.writeInt(pages.size());
            for (Page page : pages) {
                output.writeLong(page.id);
                output.writeInt(page.strokes.size());
                for (Stroke stroke : page.strokes) {
                    output.writeInt(stroke.color);
                    output.writeBoolean(stroke.eraser);
                    output.writeInt(stroke.rawLength());
                    final float[] raw = stroke.rawPoints();
                    for (int index = 0; index < stroke.rawLength(); index++) output.writeFloat(raw[index]);
                }
            }
            output.writeInt(current);
        } catch (IOException problem) {
            Log.w(TAG, "could not save sketchbook: " + problem);
            return;
        }
        // Rename last so a kill during the write leaves the previous good file
        // in place instead of a truncated one.
        if (!temporary.renameTo(file)) Log.w(TAG, "could not replace the saved sketchbook");
    }
}
