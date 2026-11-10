// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.UserHandle;
import android.text.format.DateUtils;
import android.util.Log;
import android.util.LruCache;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.FrameLayout;
import android.widget.GridView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Two-level, screenshot-first browser for per-app margin notebooks. */
public final class MarginNotesActivity extends Activity {
    private static final String TAG = "MarginNotes";
    private static final String PREFERENCES = "margin_notes_browser";
    private static final String PREF_TILES = "tiles";
    private static final long SCREEN_REFRESH_SETTLE_MS = 450L;
    private static final long SCREEN_REFRESH_MAX_WAIT_MS = 3_000L;
    private static final ComponentName EINK_REFRESH_RECEIVER = new ComponentName(
            "com.remarkable.eink.center",
            "com.remarkable.eink.center.NavButtonReceiver");
    /** A bounded preview width; height follows the selected device panel. */
    private static final int THUMBNAIL_WIDTH = 480;

    private enum Screen { BOOKS, PAGES, PAGE }

    private final ExecutorService previewWork = Executors.newFixedThreadPool(2);
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Object previewLock = new Object();
    /** GridView may create more than one ImageView for a position while it
     *  measures. All of those views wait on the single render for the key. */
    private final Map<String, List<PreviewTarget>> previewWaiters = new HashMap<>();
    private final LruCache<String, Bitmap> previews = new LruCache<String, Bitmap>(18 * 1024) {
        @Override protected int sizeOf(String key, Bitmap value) {
            return Math.max(1, value.getAllocationByteCount() / 1024);
        }
    };

    private LinearLayout root;
    private TextView backButton;
    private TextView title;
    private TextView subtitle;
    private TextView layoutButton;
    private TextView backgroundButton;
    private TextView editButton;
    private FrameLayout content;
    private boolean tileView;
    private boolean showBackground = true;
    private Screen screen = Screen.BOOKS;
    private Notebook selectedBook;
    private NotePage selectedPage;
    private int screenGeneration;
    private long screenRefreshStartedAtMs;
    private boolean screenRefreshArmed;

    private final Runnable settledScreenRefresh = new Runnable() {
        @Override public void run() {
            if (!screenRefreshArmed || isFinishing() || isDestroyed()) return;
            if (!hasWindowFocus()) {
                main.postDelayed(this, 200L);
                return;
            }
            if (hasPendingPreview(screenGeneration)
                    && SystemClock.uptimeMillis() - screenRefreshStartedAtMs
                            < SCREEN_REFRESH_MAX_WAIT_MS) {
                main.postDelayed(this, 120L);
                return;
            }
            screenRefreshArmed = false;
            final Intent refresh = new Intent(
                    "com.remarkable.eink.center.action.FULL_REFRESH")
                    .setComponent(EINK_REFRESH_RECEIVER)
                    .addFlags(Intent.FLAG_RECEIVER_FOREGROUND
                            | Intent.FLAG_INCLUDE_STOPPED_PACKAGES)
                    .putExtra("settled", true);
            try {
                sendBroadcastAsUser(refresh, UserHandle.of(UserHandle.myUserId()));
                Log.i(TAG, "screen settled; requested one full refresh");
            } catch (Throwable error) {
                Log.w(TAG, "could not request settled screen refresh", error);
            }
        }
    };

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        final SharedPreferences preferences = getSharedPreferences(PREFERENCES, MODE_PRIVATE);
        tileView = preferences.getBoolean(PREF_TILES, true);
        buildChrome();
        showBooks();
    }

    @Override protected void onResume() {
        super.onResume();
        if (screen == Screen.BOOKS) {
            showBooks();
        } else if (selectedBook != null) {
            final long selectedId = selectedPage == null ? 0L : selectedPage.id;
            selectedBook = loadNotebook(selectedBook.packageName);
            if (selectedBook == null) {
                showBooks();
            } else if (screen == Screen.PAGES) {
                showPages(selectedBook);
            } else {
                selectedPage = findPage(selectedBook.pages, selectedId);
                if (selectedPage == null) showPages(selectedBook);
                else showPage(selectedBook, selectedPage);
            }
        }
    }

    @Override protected void onPause() {
        screenRefreshArmed = false;
        main.removeCallbacks(settledScreenRefresh);
        super.onPause();
    }

    @Override public void onBackPressed() {
        if (screen == Screen.PAGE && selectedBook != null) showPages(selectedBook);
        else if (screen == Screen.PAGES) showBooks();
        else super.onBackPressed();
    }

    private void buildChrome() {
        root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(24), dp(18), dp(24), dp(18));
        root.setBackgroundColor(Color.WHITE);

        final LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        backButton = action("‹ BACK", view -> onBackPressed());
        bar.addView(backButton);
        title = text("", 27f, true);
        final LinearLayout.LayoutParams titleParams = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        titleParams.setMarginStart(dp(14));
        bar.addView(title, titleParams);
        editButton = action(getString(R.string.edit_in_inkpad), view -> {
            if (selectedBook != null) openInInkPad(selectedBook.packageName);
        });
        bar.addView(editButton);
        backgroundButton = action("", view -> {
            showBackground = !showBackground;
            updateBackgroundButton();
            if (selectedBook != null && selectedPage != null) {
                beginScreenTransition();
                showPageImage(selectedBook, selectedPage);
                noteScreenContentChanged();
            }
        });
        bar.addView(backgroundButton);
        layoutButton = action("", view -> {
            tileView = !tileView;
            getSharedPreferences(PREFERENCES, MODE_PRIVATE).edit()
                    .putBoolean(PREF_TILES, tileView).apply();
            updateLayoutButton();
            if (screen == Screen.BOOKS) showBooks();
            else if (screen == Screen.PAGES && selectedBook != null) showPages(selectedBook);
        });
        bar.addView(layoutButton);
        root.addView(bar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(58)));

        subtitle = text("", 15f, false);
        subtitle.setTextColor(0xFF444444);
        final LinearLayout.LayoutParams subtitleParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        subtitleParams.topMargin = dp(8);
        subtitleParams.bottomMargin = dp(14);
        root.addView(subtitle, subtitleParams);

        final View rule = new View(this);
        rule.setBackgroundColor(Color.BLACK);
        root.addView(rule, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(2)));
        content = new FrameLayout(this);
        final LinearLayout.LayoutParams contentParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        contentParams.topMargin = dp(14);
        root.addView(content, contentParams);
        setContentView(root);
    }

    private void showBooks() {
        beginScreenTransition();
        screen = Screen.BOOKS;
        selectedBook = null;
        selectedPage = null;
        title.setText(R.string.manager_title);
        subtitle.setText(R.string.manager_help);
        backButton.setVisibility(View.GONE);
        editButton.setVisibility(View.GONE);
        backgroundButton.setVisibility(View.GONE);
        layoutButton.setVisibility(View.VISIBLE);
        updateLayoutButton();

        final List<CardEntry> cards = new ArrayList<>();
        for (String packageName : NoteStorage.packages(this)) {
            final Notebook notebook = loadNotebook(packageName);
            if (notebook == null || notebook.pages.isEmpty()) continue;
            final NotePage latest = notebook.pages.get(0);
            cards.add(new CardEntry(notebook.label,
                    getResources().getQuantityString(R.plurals.note_pages,
                            notebook.pages.size(), notebook.pages.size())
                            + " · " + relative(latest.modifiedAt),
                    packageName, latest, () -> showPages(notebook)));
        }
        showCards(cards, getString(R.string.manager_empty));
        noteScreenContentChanged();
    }

    private void showPages(Notebook notebook) {
        beginScreenTransition();
        screen = Screen.PAGES;
        selectedBook = notebook;
        selectedPage = null;
        title.setText(notebook.label);
        subtitle.setText(getResources().getQuantityString(R.plurals.notes_for_app,
                notebook.pages.size(), notebook.pages.size(), notebook.label));
        backButton.setVisibility(View.VISIBLE);
        editButton.setVisibility(View.VISIBLE);
        backgroundButton.setVisibility(View.GONE);
        layoutButton.setVisibility(View.VISIBLE);
        updateLayoutButton();

        final List<CardEntry> cards = new ArrayList<>();
        for (NotePage page : notebook.pages) {
            cards.add(new CardEntry(getString(R.string.note_page, page.number),
                    relative(page.modifiedAt), notebook.packageName, page,
                    () -> showPage(notebook, page)));
        }
        showCards(cards, getString(R.string.no_saved_pages));
        noteScreenContentChanged();
    }

    private void showPage(Notebook notebook, NotePage page) {
        beginScreenTransition();
        screen = Screen.PAGE;
        selectedBook = notebook;
        selectedPage = page;
        title.setText(getString(R.string.note_page_title,
                notebook.label, page.number, page.bookPageCount));
        subtitle.setText(getString(R.string.note_background_help));
        backButton.setVisibility(View.VISIBLE);
        editButton.setVisibility(View.VISIBLE);
        layoutButton.setVisibility(View.GONE);
        backgroundButton.setVisibility(View.VISIBLE);
        updateBackgroundButton();
        showPageImage(notebook, page);
        noteScreenContentChanged();
    }

    private void showCards(List<CardEntry> cards, String emptyMessage) {
        content.removeAllViews();
        if (cards.isEmpty()) {
            final TextView empty = text(emptyMessage, 17f, false);
            empty.setGravity(Gravity.CENTER);
            content.addView(empty, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            return;
        }
        final GridView grid = new GridView(this);
        grid.setNumColumns(tileView ? 4 : 1);
        grid.setVerticalSpacing(dp(12));
        grid.setHorizontalSpacing(dp(12));
        grid.setStretchMode(GridView.STRETCH_COLUMN_WIDTH);
        grid.setSelector(android.R.color.transparent);
        grid.setAdapter(new CardAdapter(cards, tileView));
        content.addView(grid, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void showPageImage(Notebook notebook, NotePage page) {
        content.removeAllViews();
        final ImageView image = new ImageView(this);
        image.setBackgroundColor(Color.WHITE);
        image.setScaleType(ImageView.ScaleType.FIT_CENTER);
        image.setContentDescription(getString(R.string.note_page, page.number));
        content.addView(image, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        image.post(() -> {
            final int availableWidth = Math.max(1, image.getWidth());
            final int availableHeight = Math.max(1, image.getHeight());
            final int renderWidth = Math.min(1200, availableWidth);
            final int renderHeight = Math.min(1600, availableHeight);
            requestPreview(image, notebook.packageName, page,
                    showBackground, renderWidth, renderHeight);
        });
    }

    private Notebook loadNotebook(String packageName) {
        if (!NoteStorage.validPackage(packageName)) return null;
        final List<NotePage> pages = NoteStorage.pages(this, packageName);
        return pages.isEmpty() ? null : new Notebook(packageName, labelFor(packageName), pages);
    }

    private static NotePage findPage(List<NotePage> pages, long id) {
        for (NotePage page : pages) if (page.id == id) return page;
        return null;
    }

    private void openInInkPad(String packageName) {
        final Intent intent = new Intent(this, NoteEditorActivity.class);
        intent.putExtra(NoteStorage.INKPAD_EXTRA_PACKAGE, packageName);
        intent.addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        startActivity(intent);
    }

    private void requestPreview(ImageView image, String packageName, NotePage page,
            boolean background, int width, int height) {
        final String key = page.cacheKey(packageName, background, width, height);
        final int generation = screenGeneration;
        image.setTag(key);
        final Bitmap cached = previews.get(key);
        if (cached != null && !cached.isRecycled()) {
            bindPreview(image, key, cached, generation);
            return;
        }
        image.setImageDrawable(null);
        image.setBackgroundColor(Color.WHITE);
        boolean startRender = false;
        synchronized (previewLock) {
            List<PreviewTarget> targets = previewWaiters.get(key);
            if (targets == null) {
                targets = new ArrayList<>();
                previewWaiters.put(key, targets);
                startRender = true;
            }
            targets.add(new PreviewTarget(image, generation));
        }
        if (!startRender) return;
        previewWork.execute(() -> {
            Bitmap rendered = null;
            try {
                rendered = NotePreviewRenderer.render(page, width, height, background);
                if (rendered != null) previews.put(key, rendered);
            } catch (Throwable error) {
                Log.w(TAG, "could not render note preview", error);
            }
            final List<PreviewTarget> targets;
            synchronized (previewLock) {
                targets = previewWaiters.remove(key);
            }
            final Bitmap result = rendered;
            runOnUiThread(() -> {
                if (result == null || targets == null || isFinishing() || isDestroyed()) return;
                for (PreviewTarget target : targets) {
                    final ImageView waiting = target.image.get();
                    if (waiting != null) {
                        bindPreview(waiting, key, result, target.generation);
                    }
                }
            });
        });
    }

    private void bindPreview(ImageView image, String key, Bitmap preview, int generation) {
        if (!key.equals(image.getTag()) || preview == null || preview.isRecycled()) return;
        image.setImageBitmap(preview);
        image.postInvalidateOnAnimation();
        if (generation == screenGeneration) noteScreenContentChanged();
    }

    private void beginScreenTransition() {
        screenGeneration++;
        screenRefreshStartedAtMs = SystemClock.uptimeMillis();
        screenRefreshArmed = true;
        main.removeCallbacks(settledScreenRefresh);
    }

    private void noteScreenContentChanged() {
        if (!screenRefreshArmed) return;
        main.removeCallbacks(settledScreenRefresh);
        main.postDelayed(settledScreenRefresh, SCREEN_REFRESH_SETTLE_MS);
    }

    private boolean hasPendingPreview(int generation) {
        synchronized (previewLock) {
            for (List<PreviewTarget> targets : previewWaiters.values()) {
                for (PreviewTarget target : targets) {
                    if (target.generation == generation && target.image.get() != null) return true;
                }
            }
        }
        return false;
    }

    private void updateLayoutButton() {
        layoutButton.setText(tileView ? R.string.list_view : R.string.tile_view);
    }

    private void updateBackgroundButton() {
        backgroundButton.setText(showBackground
                ? R.string.hide_background : R.string.show_background);
    }

    private String labelFor(String packageName) {
        try {
            final PackageManager packages = getPackageManager();
            final ApplicationInfo info = packages.getApplicationInfo(packageName, 0);
            return packages.getApplicationLabel(info).toString();
        } catch (PackageManager.NameNotFoundException absent) {
            return packageName;
        }
    }

    private CharSequence relative(long timestamp) {
        if (timestamp <= 0L) return getString(R.string.saved_note);
        return DateUtils.getRelativeTimeSpanString(timestamp, System.currentTimeMillis(),
                DateUtils.MINUTE_IN_MILLIS, DateUtils.FORMAT_ABBREV_RELATIVE);
    }

    private TextView action(String value, View.OnClickListener listener) {
        final TextView button = text(value, 14f, true);
        button.setGravity(Gravity.CENTER);
        button.setMinWidth(dp(70));
        button.setPadding(dp(12), 0, dp(12), 0);
        button.setBackground(border(Color.WHITE));
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(46));
        params.setMarginStart(dp(8));
        button.setLayoutParams(params);
        button.setOnClickListener(listener);
        return button;
    }

    private TextView text(String value, float sp, boolean bold) {
        final TextView view = new TextView(this);
        view.setText(value);
        view.setTextColor(Color.BLACK);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        if (bold) view.setTypeface(Typeface.DEFAULT_BOLD);
        return view;
    }

    private GradientDrawable border(int fill) {
        final GradientDrawable shape = new GradientDrawable();
        shape.setColor(fill);
        shape.setStroke(dp(2), Color.BLACK);
        shape.setCornerRadius(0f);
        return shape;
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    @Override protected void onDestroy() {
        main.removeCallbacks(settledScreenRefresh);
        synchronized (previewLock) {
            previewWaiters.clear();
        }
        previewWork.shutdownNow();
        previews.evictAll();
        super.onDestroy();
    }

    private static final class PreviewTarget {
        final WeakReference<ImageView> image;
        final int generation;

        PreviewTarget(ImageView image, int generation) {
            this.image = new WeakReference<>(image);
            this.generation = generation;
        }
    }

    private final class CardAdapter extends BaseAdapter {
        private final List<CardEntry> entries;
        private final boolean tiles;

        CardAdapter(List<CardEntry> entries, boolean tiles) {
            this.entries = entries;
            this.tiles = tiles;
        }

        @Override public int getCount() { return entries.size(); }
        @Override public CardEntry getItem(int position) { return entries.get(position); }
        @Override public long getItemId(int position) { return position; }

        @Override public View getView(int position, View recycled, ViewGroup parent) {
            final CardEntry entry = getItem(position);
            final LinearLayout card = new LinearLayout(MarginNotesActivity.this);
            card.setOrientation(tiles ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
            card.setGravity(Gravity.CENTER_VERTICAL);
            card.setPadding(dp(10), dp(10), dp(10), dp(10));
            card.setBackground(border(Color.WHITE));

            final ImageView preview = tiles
                    ? new DisplayAspectImageView(MarginNotesActivity.this)
                    : new ImageView(MarginNotesActivity.this);
            preview.setScaleType(ImageView.ScaleType.CENTER_CROP);
            preview.setBackgroundColor(Color.WHITE);
            final LinearLayout.LayoutParams previewParams = tiles
                    ? new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT,
                            ViewGroup.LayoutParams.WRAP_CONTENT)
                    : new LinearLayout.LayoutParams(dp(122), dp(163));
            card.addView(preview, previewParams);

            final LinearLayout labels = new LinearLayout(MarginNotesActivity.this);
            labels.setOrientation(LinearLayout.VERTICAL);
            labels.setPadding(tiles ? 0 : dp(16), dp(10), 0, dp(6));
            final TextView label = text(entry.label, tiles ? 15f : 19f, true);
            label.setMaxLines(2);
            labels.addView(label);
            final TextView detail = text(entry.detail, tiles ? 12f : 14f, false);
            detail.setMaxLines(2);
            detail.setTextColor(0xFF444444);
            final LinearLayout.LayoutParams detailParams = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            detailParams.topMargin = dp(6);
            labels.addView(detail, detailParams);
            card.addView(labels, new LinearLayout.LayoutParams(
                    tiles ? ViewGroup.LayoutParams.MATCH_PARENT : 0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, tiles ? 0f : 1f));

            card.setOnClickListener(view -> entry.open.run());
            requestPreview(preview, entry.packageName, entry.page,
                    true, THUMBNAIL_WIDTH, previewHeight(THUMBNAIL_WIDTH));
            final GridView.LayoutParams params = new GridView.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    tiles ? ViewGroup.LayoutParams.WRAP_CONTENT : dp(185));
            card.setLayoutParams(params);
            return card;
        }
    }

    private int previewHeight(int width) {
        final android.graphics.Rect panel = getWindowManager()
                .getMaximumWindowMetrics().getBounds();
        return Math.max(1, Math.round(width * (float) panel.height() / panel.width()));
    }

    /** ImageView whose measured height follows the current device panel.
     * GridView supplies the exact column width. */
    private static final class DisplayAspectImageView extends ImageView {
        private final float panelAspect;

        DisplayAspectImageView(Activity context) {
            super(context);
            final android.graphics.Rect panel = context.getWindowManager()
                    .getMaximumWindowMetrics().getBounds();
            panelAspect = (float) panel.height() / panel.width();
        }

        @Override protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
            final int width = MeasureSpec.getSize(widthMeasureSpec);
            final int height = Math.round(width * panelAspect);
            setMeasuredDimension(resolveSize(width, widthMeasureSpec),
                    resolveSize(height, heightMeasureSpec));
        }
    }

    private static final class CardEntry {
        final String label;
        final String detail;
        final String packageName;
        final NotePage page;
        final Runnable open;

        CardEntry(String label, CharSequence detail, String packageName,
                NotePage page, Runnable open) {
            this.label = label;
            this.detail = detail.toString();
            this.packageName = packageName;
            this.page = page;
            this.open = open;
        }
    }

    private static final class Notebook {
        final String packageName;
        final String label;
        final List<NotePage> pages;

        Notebook(String packageName, String label, List<NotePage> pages) {
            this.packageName = packageName;
            this.label = label;
            this.pages = pages;
        }
    }
}
