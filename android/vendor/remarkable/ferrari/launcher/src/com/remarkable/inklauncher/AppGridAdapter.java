// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inklauncher;

import android.content.Context;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ImageView;
import android.widget.TextView;
import androidx.annotation.NonNull;
import androidx.recyclerview.widget.RecyclerView;
import java.util.ArrayList;
import java.util.List;

/**
 * Backs the icon grid and holds exactly the page currently on screen.
 */
final class AppGridAdapter extends RecyclerView.Adapter<AppGridAdapter.Cell> {

    interface Listener {
        void onAppClicked(AppEntry entry);
        /** Starts the framework drag which can cross launcher pages. */
        void onAppLongPressed(AppEntry entry, View source);
    }

    private final LayoutInflater inflater;
    private final Listener listener;
    private final List<AppEntry> shown = new ArrayList<>();
    private boolean rearranging;

    AppGridAdapter(Context context, Listener listener) {
        this.inflater = LayoutInflater.from(context);
        this.listener = listener;
        // Stable ids keep a dragged cell bound to its app across rebinds.
        setHasStableIds(true);
    }

    void show(List<AppEntry> entries) {
        shown.clear();
        shown.addAll(entries);
        notifyDataSetChanged();
    }

    void setRearranging(boolean value) {
        if (rearranging == value) return;
        rearranging = value;
        notifyDataSetChanged();
    }

    @Override public long getItemId(int position) {
        return shown.get(position).component.flattenToShortString().hashCode();
    }

    @Override public int getItemCount() { return shown.size(); }

    @NonNull @Override public Cell onCreateViewHolder(@NonNull ViewGroup parent, int viewType) {
        return new Cell(inflater.inflate(R.layout.cell_app, parent, false));
    }

    @Override public void onBindViewHolder(@NonNull Cell holder, int position) {
        final AppEntry entry = shown.get(position);
        holder.icon.setImageDrawable(entry.icon);
        holder.label.setText(entry.label);
        // Keep both starter names readable on Move's narrow four-column grid.
        // Other apps retain their established single-line label behaviour.
        final boolean starter = "com.remarkable.appstarter".equals(entry.component.getPackageName());
        holder.label.setSingleLine(!starter);
        holder.label.setMaxLines(starter ? 2 : 1);
        holder.itemView.setContentDescription(entry.label);
        // While rearranging a cell is a handle rather than a launch target: the
        // drag helper owns long press, and a tap opens the app's details.
        holder.itemView.setOnClickListener(view -> listener.onAppClicked(entry));
        holder.itemView.setOnLongClickListener(view -> {
            listener.onAppLongPressed(entry, holder.itemView);
            return true;
        });
        holder.itemView.setSelected(rearranging);
    }

    static final class Cell extends RecyclerView.ViewHolder {
        final ImageView icon;
        final TextView label;

        Cell(View view) {
            super(view);
            icon = view.findViewById(R.id.icon);
            label = view.findViewById(R.id.label);
        }
    }
}
