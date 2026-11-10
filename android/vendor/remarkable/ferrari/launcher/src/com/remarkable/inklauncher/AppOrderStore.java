// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inklauncher;

import android.content.Context;
import android.content.SharedPreferences;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

/**
 * The user's chosen icon order.
 *
 * Stored as an ordered list of flattened component names rather than indices,
 * so installing or removing an app cannot silently shuffle everything else.
 * Anything not in the list is new and sorts after the arranged apps, keeping a
 * freshly installed app visible at the end instead of hidden mid-grid.
 */
final class AppOrderStore {
    private static final String PREFS = "ink_launcher";
    private static final String ORDER_KEY = "icon_order";
    private static final String PAGES_KEY = "icon_pages_v2";
    /** Component names cannot contain this, and it survives round-tripping. */
    private static final String SEPARATOR = "\n";
    private static final String PAGE_SEPARATOR = "\t";
    /** Avoid allocating a silly number of pages if preferences are corrupt. */
    private static final int MAX_STORED_PAGE_OFFSET = 64;
    /**
     * Deliberate first-run order. Components are stable across translations,
     * unlike their visible labels. Missing optional apps are simply skipped;
     * anything not listed follows these entries in alphabetic order.
     */
    private static final List<String> DEFAULT_ORDER = Collections.unmodifiableList(Arrays.asList(
            "com.remarkable.android/.SwitchToStockActivity",
            "com.remarkable.eink.center/.EinkCenterActivity",
            "com.remarkable.eink.metrics/.MetricsActivity",
            "com.remarkable.eink.center/.StandbyActivity",
            "com.remarkable.inkpad/.DrawActivity",
            "com.remarkable.marginnotes/.MarginNotesActivity",
            "com.android.settings/.Settings",
            "com.remarkable.appstarter/.InstallFdroid",
            "com.remarkable.appstarter/.InstallEinkBro",
            "com.android.calendar/.AllInOneActivity",
            "com.android.deskclock/.DeskClock",
            "com.android.contacts/.activities.PeopleActivity",
            "com.android.documentsui/.LauncherActivity",
            "com.android.quicksearchbox/.SearchActivity",
            "org.chromium.webview_shell/.WebViewBrowserActivity",
            "dev.imranr.obtainium/.MainActivity"));

    private final SharedPreferences prefs;

    AppOrderStore(Context context) {
        prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static final class PageLayout {
        final List<List<AppEntry>> pages;
        final int homePage;

        PageLayout(List<List<AppEntry>> pages, int homePage) {
            this.pages = pages;
            this.homePage = homePage;
        }
    }

    private List<String> savedOrder() {
        final String stored = prefs.getString(ORDER_KEY, "");
        final List<String> order = new ArrayList<>();
        if (stored.isEmpty()) return order;
        Collections.addAll(order, stored.split(SEPARATOR, -1));
        order.remove("");
        return order;
    }

    /**
     * Reorders {@code entries} in place to match the saved arrangement. Entries
     * with no saved position keep the caller's ordering and follow the rest.
     */
    void apply(List<AppEntry> entries) {
        final List<String> saved = savedOrder();
        final List<String> order = saved.isEmpty() ? DEFAULT_ORDER : saved;
        final List<AppEntry> arranged = new ArrayList<>(entries.size());
        for (String key : order) {
            for (AppEntry entry : entries) {
                if (key.equals(entry.component.flattenToShortString())) {
                    arranged.add(entry);
                    break;
                }
            }
        }
        // Whatever the saved order did not mention is new; keep it at the end.
        for (AppEntry entry : entries) {
            if (!arranged.contains(entry)) arranged.add(entry);
        }
        entries.clear();
        entries.addAll(arranged);
    }

    /**
     * Restores persistent page membership as well as icon order. Old launcher
     * preferences contain only {@link #ORDER_KEY}; they migrate by placing the
     * ordered icons on Home and spilling any excess onto pages to its right.
     */
    PageLayout restorePages(List<AppEntry> entries, int pageCapacity) {
        if (pageCapacity <= 0) {
            throw new IllegalArgumentException("pageCapacity must be positive");
        }
        apply(entries);

        final Map<String, AppEntry> available = new HashMap<>();
        for (AppEntry entry : entries) {
            available.put(entry.component.flattenToShortString(), entry);
        }

        final TreeMap<Integer, List<AppEntry>> relativePages = new TreeMap<>();
        relativePages.put(0, new ArrayList<>());
        final Set<String> assigned = new HashSet<>();
        final String stored = prefs.getString(PAGES_KEY, "");
        if (!stored.isEmpty()) {
            for (String line : stored.split(SEPARATOR, -1)) {
                final int separator = line.indexOf(PAGE_SEPARATOR);
                if (separator <= 0 || separator == line.length() - 1) continue;
                final int relativePage;
                try {
                    relativePage = Integer.parseInt(line.substring(0, separator));
                } catch (NumberFormatException ignored) {
                    continue;
                }
                if (relativePage < -MAX_STORED_PAGE_OFFSET
                        || relativePage > MAX_STORED_PAGE_OFFSET) continue;
                final String key = line.substring(separator + PAGE_SEPARATOR.length());
                final AppEntry entry = available.get(key);
                if (entry == null || !assigned.add(key)) continue;
                relativePages.computeIfAbsent(relativePage, unused -> new ArrayList<>())
                        .add(entry);
            }
        }

        final int firstRelative = relativePages.firstKey();
        final int lastRelative = relativePages.lastKey();
        final List<List<AppEntry>> pages = new ArrayList<>();
        for (int relative = firstRelative; relative <= lastRelative; ++relative) {
            pages.add(new ArrayList<>(relativePages.getOrDefault(
                    relative, Collections.emptyList())));
        }
        int homePage = -firstRelative;

        // New or not-yet-assigned applications follow the existing layout.
        // Starting at the rightmost page preserves the documented global order.
        for (AppEntry entry : entries) {
            final String key = entry.component.flattenToShortString();
            if (assigned.contains(key)) continue;
            List<AppEntry> destination = pages.get(pages.size() - 1);
            if (destination.size() >= pageCapacity) {
                destination = new ArrayList<>();
                pages.add(destination);
            }
            destination.add(entry);
        }

        // A display-density change can lower capacity. Preserve left-to-right
        // order while cascading overflow into existing/new pages on the right.
        for (int index = 0; index < pages.size(); ++index) {
            final List<AppEntry> current = pages.get(index);
            if (current.size() <= pageCapacity) continue;
            final List<AppEntry> overflow = new ArrayList<>(
                    current.subList(pageCapacity, current.size()));
            current.subList(pageCapacity, current.size()).clear();
            if (index + 1 == pages.size()) pages.add(new ArrayList<>());
            pages.get(index + 1).addAll(0, overflow);
        }

        // Ignore empty/corrupt side-page records. Home itself always remains.
        for (int index = pages.size() - 1; index >= 0; --index) {
            if (index == homePage || !pages.get(index).isEmpty()) continue;
            pages.remove(index);
            if (index < homePage) --homePage;
        }
        return new PageLayout(pages, homePage);
    }

    /** Saves page membership and global order in one atomic preference edit. */
    void savePages(List<List<AppEntry>> pages, int homePage) {
        if (homePage < 0 || homePage >= pages.size()) {
            throw new IllegalArgumentException("homePage is outside pages");
        }
        final LinkedHashSet<String> ordered = new LinkedHashSet<>();
        final StringBuilder pageRecords = new StringBuilder();
        for (int page = 0; page < pages.size(); ++page) {
            final int relativePage = page - homePage;
            for (AppEntry entry : pages.get(page)) {
                final String key = entry.component.flattenToShortString();
                if (!ordered.add(key)) continue;
                if (pageRecords.length() > 0) pageRecords.append(SEPARATOR);
                pageRecords.append(relativePage).append(PAGE_SEPARATOR).append(key);
            }
        }
        prefs.edit()
                .putString(ORDER_KEY, String.join(SEPARATOR, ordered))
                .putString(PAGES_KEY, pageRecords.toString())
                .apply();
    }

    /** Forgets the arrangement, restoring the product's default order. */
    void clear() {
        prefs.edit().remove(ORDER_KEY).remove(PAGES_KEY).apply();
    }
}
