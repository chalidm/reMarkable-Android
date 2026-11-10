// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.List;

/** Read-only, grant-only access to one verified random-name APK, never a directory. */
public final class ApkProvider extends ContentProvider {
    static final String AUTHORITY = AppSpec.PACKAGE + ".apk";
    static final String MIME = "application/vnd.android.package-archive";
    static Uri uri(File file) {
        return new Uri.Builder().scheme("content").authority(AUTHORITY)
                .appendPath("apk").appendPath(file.getName()).build();
    }
    @Override public boolean onCreate() { return true; }
    private File resolve(Uri uri) throws FileNotFoundException {
        List<String> path = uri.getPathSegments();
        if (!"content".equals(uri.getScheme()) || !AUTHORITY.equals(uri.getAuthority())
                || uri.getQuery() != null || uri.getFragment() != null || path.size() != 2
                || !"apk".equals(path.get(0))
                || !path.get(1).matches("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}\\.apk")) {
            throw new FileNotFoundException("No verified APK");
        }
        File root = new File(getContext().getCacheDir(), "verified");
        File file = new File(root, path.get(1));
        try {
            if (!file.isFile() || !file.getCanonicalFile().getParentFile().equals(root.getCanonicalFile())) {
                throw new FileNotFoundException("No verified APK");
            }
        } catch (IOException failure) {
            throw new FileNotFoundException("No verified APK");
        }
        return file;
    }
    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException("Read only");
        return ParcelFileDescriptor.open(resolve(uri), ParcelFileDescriptor.MODE_READ_ONLY);
    }
    @Override public String getType(Uri uri) { return MIME; }
    @Override public Cursor query(Uri uri, String[] projection, String selection,
            String[] args, String sort) {
        try {
            File file = resolve(uri);
            String[] columns = projection == null
                    ? new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE} : projection;
            MatrixCursor cursor = new MatrixCursor(columns, 1);
            Object[] values = new Object[columns.length];
            for (int index = 0; index < columns.length; index++) {
                if (OpenableColumns.DISPLAY_NAME.equals(columns[index])) values[index] = "Official app.apk";
                if (OpenableColumns.SIZE.equals(columns[index])) values[index] = file.length();
            }
            cursor.addRow(values);
            return cursor;
        } catch (FileNotFoundException missing) {
            return null;
        }
    }
    @Override public Uri insert(Uri uri, ContentValues values) { throw new UnsupportedOperationException(); }
    @Override public int delete(Uri uri, String selection, String[] args) { throw new UnsupportedOperationException(); }
    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) { throw new UnsupportedOperationException(); }
}
