// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.os.Bundle;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Index and detail: launchable apps on the left, the complete profile of the
 * selected one on the right. A leading "All apps" row is the default every app
 * starts from; it is edited in the same pane as any app, which is the only
 * place the default is edited. Whether an app follows the default or has its
 * own settings is always on screen (a square of ink in the index, a tag in
 * the detail header) - there is exactly one scope model.
 *
 * Edits apply as they are made. While this screen is in front the edited app
 * is not, so an edit costs the panel only the control that changed.
 */
public final class EinkCenterActivity extends Activity {
    private ModeStore store;
    private ColorProfileStore colorStore;
    private AppAdapter adapter;
    private View scopeDefault;
    private View compactIndex;
    private View compactDetail;
    private boolean compactLayout;
    private View profileScroll;
    private View colorPane;
    private LinearLayout colorHost;
    private TextView colorTitle;
    private SegmentedControl colorScope;
    private ProfilePane pane;
    private ColorProfileEditor colorEditor;
    /** null == the default row. */
    private String selected;
    private CharSequence selectedLabel;
    private Drawable selectedIcon;

    private static final class Row {
        final String packageName; // null == the default row
        final CharSequence label;
        final Drawable icon;
        Row(String packageName, CharSequence label, Drawable icon) {
            this.packageName = packageName;
            this.label = label;
            this.icon = icon;
        }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_eink_center);
        store = new ModeStore(this);
        colorStore = new ColorProfileStore(this);

        final View compactBack = findViewById(R.id.compact_back_to_apps);
        compactLayout = compactBack != null;
        if (compactLayout) {
            compactIndex = findViewById(R.id.index_pane);
            compactDetail = findViewById(R.id.detail_container);
            compactBack.setOnClickListener(view -> showCompactIndex());
        }

        final ListView list = findViewById(R.id.app_list);
        adapter = new AppAdapter(loadRows());
        list.setAdapter(adapter);
        list.setOnItemClickListener((parent, view, position, id) -> {
            final Row row = adapter.rows.get(position);
            select(row.packageName, row.label, row.icon);
        });
        scopeDefault = findViewById(R.id.scope_default);
        scopeDefault.setOnClickListener(view ->
                select(null, getString(R.string.default_row), null));

        findViewById(R.id.open_settings).setOnClickListener(view ->
                startActivity(new Intent(this, EinkSettingsActivity.class)));

        profileScroll = findViewById(R.id.detail_scroll);
        colorPane = findViewById(R.id.detail_color);
        colorHost = findViewById(R.id.color_editor_host);
        colorTitle = findViewById(R.id.color_title);
        colorScope = findViewById(R.id.color_scope);
        colorScope.setOptions(new CharSequence[] {
                getString(R.string.default_row), getString(R.string.scope_this_app)},
                new int[] {0, 1});
        colorScope.setOnValueChanged(value -> {
            if (selected == null || colorEditor == null) return;
            if (value == 0) {
                colorStore.setProfile(selected, null);
                buildColorEditor();
            } else {
                colorStore.setProfile(selected, colorEditor.value());
                colorEditor.setEditorEnabled(true);
            }
            adapter.notifyDataSetChanged();
        });
        findViewById(R.id.color_done).setOnClickListener(view -> hideColorPane());

        pane = new ProfilePane(findViewById(R.id.detail_profile), new ProfilePane.Listener() {
            @Override public void onProfileChanged(DisplayProfile profile) {
                if (selected == null) store.setDefaultProfile(profile);
                else store.setProfile(selected, profile);
                bindDetail();
                adapter.notifyDataSetChanged();
            }

            @Override public void onAdjustColor() {
                showColorPane();
            }

            @Override public void onRevert() {
                if (selected == null) return;
                store.clearProfile(selected);
                colorStore.setProfile(selected, null);
                bindDetail();
                adapter.notifyDataSetChanged();
            }
        });

        // The watcher grants itself the usage-stats appop and primarily reads
        // the task stack, so there is nothing for the user to grant by hand.
        // The banner only appears if the watcher somehow could not be started.
        findViewById(R.id.grant_usage).setVisibility(View.GONE);
        select(null, getString(R.string.default_row), null);
        if (compactLayout) showCompactIndex();
    }

    @Override protected void onResume() {
        super.onResume();
        // Keep the watcher alive whenever the user visits the app, so a fresh
        // install or a stopped service recovers without a reboot.
        try {
            startForegroundService(new Intent(this, DisplayModeService.class));
        } catch (Exception error) {
            final TextView grant = findViewById(R.id.grant_usage);
            grant.setVisibility(View.VISIBLE);
            grant.setText(R.string.watcher_unavailable);
        }
        adapter.notifyDataSetChanged();
        bindDetail();
    }

    @Override public void onBackPressed() {
        if (colorPane.getVisibility() == View.VISIBLE) {
            hideColorPane();
            return;
        }
        if (compactLayout && compactDetail.getVisibility() == View.VISIBLE) {
            showCompactIndex();
            return;
        }
        super.onBackPressed();
    }

    private List<Row> loadRows() {
        final PackageManager packageManager = getPackageManager();
        final Intent launcher = new Intent(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER);
        final List<ResolveInfo> resolved = packageManager.queryIntentActivities(launcher, 0);
        final List<Row> apps = new ArrayList<>();
        final List<String> seen = new ArrayList<>();
        for (ResolveInfo info : resolved) {
            final ApplicationInfo application = info.activityInfo.applicationInfo;
            if (application.packageName.equals(getPackageName())) continue;
            if (seen.contains(application.packageName)) continue;
            seen.add(application.packageName);
            apps.add(new Row(application.packageName, info.loadLabel(packageManager),
                    info.loadIcon(packageManager)));
        }
        Collections.sort(apps, (a, b) ->
                a.label.toString().compareToIgnoreCase(b.label.toString()));
        return apps;
    }

    private void select(String packageName, CharSequence label, Drawable icon) {
        selected = packageName;
        selectedLabel = label;
        selectedIcon = icon;
        if (colorPane.getVisibility() == View.VISIBLE) hideColorPane();
        scopeDefault.setActivated(packageName == null);
        scopeDefault.jumpDrawablesToCurrentState();
        adapter.notifyDataSetChanged();
        bindDetail();
        if (compactLayout) showCompactDetail();
    }

    private void showCompactIndex() {
        compactDetail.setVisibility(View.GONE);
        compactIndex.setVisibility(View.VISIBLE);
    }

    private void showCompactDetail() {
        compactIndex.setVisibility(View.GONE);
        compactDetail.setVisibility(View.VISIBLE);
    }

    private boolean hasOwnSettings(String packageName) {
        return packageName != null && (store.hasExplicitProfile(packageName)
                || colorStore.explicitProfileFor(packageName) != null);
    }

    private void bindDetail() {
        if (pane == null) return;
        final DisplayProfile profile = selected == null
                ? store.defaultProfile() : store.profileFor(selected);
        final ColorProfile color = selected == null
                ? colorStore.defaultProfile() : colorStore.profileFor(selected);
        pane.bind(selectedLabel, selected, selectedIcon, profile,
                selected != null && store.hasExplicitProfile(selected), color,
                selected != null && colorStore.explicitProfileFor(selected) != null);
    }

    /** Swaps the colour editor into the detail pane in place of the profile;
     * fine control over ten channels never stacks a dialog on a dialog. */
    private void showColorPane() {
        colorTitle.setText(getString(R.string.color_pane_title_fmt, selectedLabel));
        colorScope.setVisibility(selected == null ? View.GONE : View.VISIBLE);
        buildColorEditor();
        profileScroll.setVisibility(View.GONE);
        colorPane.setVisibility(View.VISIBLE);
    }

    private void buildColorEditor() {
        final boolean isDefault = selected == null;
        final ColorProfile explicit = isDefault ? colorStore.defaultProfile()
                : colorStore.explicitProfileFor(selected);
        final ColorProfile initial = explicit == null ? colorStore.defaultProfile() : explicit;
        final DisplayMode mode = isDefault ? store.defaultMode() : store.modeFor(selected);
        colorHost.removeAllViews();
        colorEditor = new ColorProfileEditor(this, initial, mode, (profile, finalChange) -> {
            if (isDefault) colorStore.setDefault(profile);
            else colorStore.setProfile(selected, profile);
            adapter.notifyDataSetChanged();
        });
        colorEditor.setEditorEnabled(isDefault || explicit != null);
        colorScope.setValue(!isDefault && explicit != null ? 1 : 0);
        colorHost.addView(colorEditor, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private void hideColorPane() {
        colorPane.setVisibility(View.GONE);
        profileScroll.setVisibility(View.VISIBLE);
        colorHost.removeAllViews();
        colorEditor = null;
        bindDetail();
        adapter.notifyDataSetChanged();
    }

    private final class AppAdapter extends BaseAdapter {
        final List<Row> rows;
        final LayoutInflater inflater = LayoutInflater.from(EinkCenterActivity.this);
        AppAdapter(List<Row> rows) { this.rows = rows; }

        @Override public int getCount() { return rows.size(); }
        @Override public Row getItem(int position) { return rows.get(position); }
        @Override public long getItemId(int position) { return position; }

        @Override public View getView(int position, View convertView, ViewGroup parent) {
            final View view = convertView != null ? convertView
                    : inflater.inflate(R.layout.row_app, parent, false);
            final Row row = rows.get(position);
            final ImageView icon = view.findViewById(R.id.app_icon);
            final TextView name = view.findViewById(R.id.app_name);
            final View override = view.findViewById(R.id.app_override);
            final boolean active = row.packageName != null && row.packageName.equals(selected);
            icon.setImageDrawable(row.icon);
            name.setText(row.label);
            name.setTypeface(active ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            override.setVisibility(hasOwnSettings(row.packageName)
                    ? View.VISIBLE : View.INVISIBLE);
            view.setActivated(active);
            view.jumpDrawablesToCurrentState();
            return view;
        }
    }
}
