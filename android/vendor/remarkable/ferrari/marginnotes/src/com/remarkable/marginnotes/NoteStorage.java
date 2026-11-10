// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.content.Context;
import android.util.Log;

import com.remarkable.inkpad.Sketchbook;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.regex.Pattern;

/** Stable private filesystem layout for Margin Notes and its embedded editor.
 *
 * Every target gets its own directory:
 *   /data/user/0/com.remarkable.marginnotes/files/apps/&lt;package&gt;/sketchbook.bin
 *
 * Reusing the Sketch editor inside this application keeps editing under the
 * same private-file owner, without sharing UIDs, exposing paths to another
 * application, or copying notes into public storage.
 */
final class NoteStorage {
    private static final String TAG = "MarginNotes";
    private static final int CONTEXT_INFO_VERSION = 1;
    static final String APP_DIRECTORY = "apps";
    static final String INKPAD_EXTRA_PACKAGE =
            "com.remarkable.inkpad.extra.MARGIN_PACKAGE";
    private static final Pattern PACKAGE_NAME =
            Pattern.compile("[A-Za-z0-9_]+(?:\\.[A-Za-z0-9_]+)+");

    private NoteStorage() {}

    static boolean validPackage(String packageName) {
        return packageName != null && PACKAGE_NAME.matcher(packageName).matches();
    }

    static File root(Context context) {
        final File root = new File(context.getFilesDir(), APP_DIRECTORY);
        if (!root.isDirectory() && !root.mkdirs()) {
            Log.w(TAG, "could not create note root " + root);
        }
        return root;
    }

    static File forPackage(Context context, String packageName) {
        if (!validPackage(packageName)) {
            throw new IllegalArgumentException("invalid target package");
        }
        final File directory = new File(root(context), packageName);
        if (!directory.isDirectory() && !directory.mkdirs()) {
            throw new IllegalStateException("could not create app note directory");
        }
        return directory;
    }

    static List<String> packages(Context context) {
        // Only books that hold something: an opened-then-abandoned overlay
        // leaves its directory behind, and an empty row in the manager reads
        // as lost notes.
        final String[] names = root(context).list((directory, name) ->
                validPackage(name)
                        && new File(new File(directory, name), "sketchbook.bin").isFile());
        if (names == null || names.length == 0) return Collections.emptyList();
        final List<String> packages = new ArrayList<>(Arrays.asList(names));
        packages.sort((left, right) -> {
            final long leftTime = new File(new File(root(context), left),
                    "sketchbook.bin").lastModified();
            final long rightTime = new File(new File(root(context), right),
                    "sketchbook.bin").lastModified();
            final int recent = Long.compare(rightTime, leftTime);
            return recent != 0 ? recent : left.compareTo(right);
        });
        return packages;
    }

    /** The captured screen context for one page, keyed by its stable id, so
     *  reviewing an old page can show what it was written over even after the
     *  underlying app has moved on. */
    static File contextFile(File bookDirectory, long pageId) {
        return new File(bookDirectory, "context-" + pageId + ".jpg");
    }

    static File contextInfoFile(File bookDirectory, long pageId) {
        return new File(bookDirectory, "context-" + pageId + ".info");
    }

    static File pageTouchFile(File bookDirectory, long pageId) {
        return new File(bookDirectory, "page-" + pageId + ".time");
    }

    static void touchPage(File bookDirectory, long pageId) {
        final File marker = pageTouchFile(bookDirectory, pageId);
        try {
            if (!marker.exists() && !marker.createNewFile()) {
                Log.w(TAG, "could not create page timestamp " + marker);
                return;
            }
            if (!marker.setLastModified(System.currentTimeMillis())) {
                Log.w(TAG, "could not update page timestamp " + marker);
            }
        } catch (IOException error) {
            Log.w(TAG, "could not touch page timestamp", error);
        }
    }

    static void writeContextInfo(File bookDirectory, long pageId, int width, int height) {
        if (width <= 0 || height <= 0) return;
        final File target = contextInfoFile(bookDirectory, pageId);
        final File temporary = new File(target.getPath() + ".tmp");
        try (FileOutputStream file = new FileOutputStream(temporary);
                DataOutputStream output = new DataOutputStream(file)) {
            output.writeInt(CONTEXT_INFO_VERSION);
            output.writeInt(width);
            output.writeInt(height);
            output.flush();
            file.getFD().sync();
        } catch (IOException error) {
            Log.w(TAG, "could not write context metadata", error);
            temporary.delete();
            return;
        }
        if (!temporary.renameTo(target)) {
            Log.w(TAG, "could not place context metadata " + target);
            temporary.delete();
        }
    }

    static ContextInfo readContextInfo(File bookDirectory, long pageId,
            int fallbackWidth, int fallbackHeight) {
        final File source = contextInfoFile(bookDirectory, pageId);
        try (DataInputStream input = new DataInputStream(new FileInputStream(source))) {
            if (input.readInt() != CONTEXT_INFO_VERSION) throw new IOException("bad version");
            final int width = input.readInt();
            final int height = input.readInt();
            if (width <= 0 || height <= 0 || width > 16_384 || height > 16_384) {
                throw new IOException("bad dimensions");
            }
            return new ContextInfo(width, height);
        } catch (IOException error) {
            return new ContextInfo(Math.max(1, fallbackWidth), Math.max(1, fallbackHeight));
        }
    }

    /** Loads immutable, newest-first snapshots and hides empty staging pages. */
    static List<NotePage> pages(Context context, String packageName) {
        final File directory = forPackage(context, packageName);
        final Sketchbook book = new Sketchbook();
        book.load(directory);
        while (book.hasPrevious()) book.previous();
        final List<NotePage> pages = new ArrayList<>();
        final int count = book.pageCount();
        for (int number = 1; number <= count; number++) {
            if (!book.currentPage().isEmpty()) {
                final long id = book.currentPageId();
                final File contextFile = contextFile(directory, id);
                final android.util.DisplayMetrics display =
                        context.getResources().getDisplayMetrics();
                int fallbackWidth = Math.max(1, display.widthPixels);
                int fallbackHeight = Math.max(1, display.heightPixels);
                if (contextFile.isFile()) {
                    final android.graphics.BitmapFactory.Options bounds =
                            new android.graphics.BitmapFactory.Options();
                    bounds.inJustDecodeBounds = true;
                    android.graphics.BitmapFactory.decodeFile(contextFile.getPath(), bounds);
                    if (bounds.outWidth > 0) fallbackWidth = bounds.outWidth;
                    if (bounds.outHeight > 0) fallbackHeight = bounds.outHeight;
                }
                final ContextInfo info = readContextInfo(
                        directory, id, fallbackWidth, fallbackHeight);
                final File touch = pageTouchFile(directory, id);
                final long modified = touch.isFile() ? touch.lastModified()
                        : contextFile.isFile() ? contextFile.lastModified()
                        : new File(directory, "sketchbook.bin").lastModified() + number;
                pages.add(new NotePage(id, number, count, book.currentPage(), contextFile,
                        info.width, info.height, modified));
            }
            if (book.hasNext()) book.next();
        }
        pages.sort(Comparator.comparingLong((NotePage page) -> page.modifiedAt)
                .thenComparingInt(page -> page.number).reversed());
        return pages;
    }

    static final class ContextInfo {
        final int width;
        final int height;

        ContextInfo(int width, int height) {
            this.width = width;
            this.height = height;
        }
    }

    /** Drops context images whose page no longer exists in the book. */
    static void pruneContexts(File bookDirectory, List<Long> livePageIds) {
        final Set<Long> live = new HashSet<>(livePageIds);
        final File[] entries = bookDirectory.listFiles((directory, name) ->
                (name.startsWith("context-")
                        && (name.endsWith(".jpg") || name.endsWith(".info")))
                        || (name.startsWith("page-") && name.endsWith(".time")));
        if (entries == null) return;
        for (File entry : entries) {
            final String name = entry.getName();
            final int prefix = name.startsWith("context-")
                    ? "context-".length() : "page-".length();
            final int suffix = name.endsWith(".jpg") ? ".jpg".length()
                    : name.endsWith(".info") ? ".info".length() : ".time".length();
            final String middle = name.substring(prefix, name.length() - suffix);
            boolean keep = false;
            try {
                keep = live.contains(Long.parseLong(middle));
            } catch (NumberFormatException ignored) {
            }
            if (!keep && !entry.delete()) {
                Log.w(TAG, "could not prune stale context " + entry);
            }
        }
    }
}
