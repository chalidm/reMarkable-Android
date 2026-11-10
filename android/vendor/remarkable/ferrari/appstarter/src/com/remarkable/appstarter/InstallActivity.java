// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Bundle;
import android.provider.Settings;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedDispatcher;
import java.io.File;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/** A small consent window, launched only through either fixed app alias. */
public final class InstallActivity extends Activity implements DownloadJob.Listener {
    private static final int ALLOW_INSTALLS = 10, INSTALL_APK = 11;
    private AppSpec app;
    private DownloadJob job;
    private RemovalJob removal;
    private TextView status;
    private CheckBox agreement;
    private Button install, remove, close;
    private ProgressBar progress;
    private boolean resumed, waitingForPermission, waitingForInstaller;
    private String pendingFile;
    private long pendingVersion;
    private int lastMessage;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        ComponentName entry = getIntent().getComponent();
        app = entry == null ? null : AppSpec.forAlias(entry.getClassName());
        if (app == null || !AppSpec.PACKAGE.equals(entry.getPackageName())) { finish(); return; }
        setContentView(R.layout.dialog_install);
        getWindow().setLayout(Math.min(dp(560), getResources().getDisplayMetrics().widthPixels - dp(32)),
                Math.min(dp(780), (int) (getResources().getDisplayMetrics().heightPixels * 0.88f)));
        status = findViewById(R.id.status);
        agreement = findViewById(R.id.agree);
        install = findViewById(R.id.install);
        remove = findViewById(R.id.remove);
        close = findViewById(R.id.close);
        progress = findViewById(R.id.progress);
        ((TextView) findViewById(R.id.title)).setText(app == AppSpec.FDROID ? R.string.install_fdroid : R.string.install_einkbro);
        ((TextView) findViewById(R.id.description)).setText(app == AppSpec.FDROID ? R.string.fdroid_description : R.string.einkbro_description);
        ((TextView) findViewById(R.id.licence)).setText(app == AppSpec.FDROID ? R.string.fdroid_licence : R.string.einkbro_licence);
        ((TextView) findViewById(R.id.download_url)).setText(app.downloadUrl);
        ((TextView) findViewById(R.id.source_url)).setText(app.sourceUrl);
        findViewById(R.id.source_url).setOnClickListener(view -> openSource());
        findViewById(R.id.read_licence).setOnClickListener(view -> showLicence());
        agreement.setOnCheckedChangeListener((view, checked) -> updateButtons());
        install.setOnClickListener(view -> requestDownload());
        remove.setOnClickListener(view -> confirmRemoval());
        close.setOnClickListener(view -> leave());
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::leave);
        Object retained = getLastNonConfigurationInstance();
        if (retained instanceof Retained) {
            Retained previous = (Retained) retained;
            if (previous.app == app) { job = previous.job; removal = previous.removal; }
        }
        if (state != null) {
            agreement.setChecked(state.getBoolean("agreed"));
            waitingForPermission = state.getBoolean("permission");
            waitingForInstaller = state.getBoolean("installer");
            pendingFile = state.getString("file");
            pendingVersion = state.getLong("version");
            lastMessage = state.getInt("message");
        }
        if (lastMessage != 0) status.setText(lastMessage);
        else if (installed()) status.setText(getString(R.string.already_installed, app.label));
        else status.setText(R.string.ready);
        cleanExpired();
        updateButtons();
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        // Never transfer existing consent to another app, even when Android
        // reuses this task for an alias with the same underlying Activity.
        ComponentName entry = intent.getComponent();
        AppSpec next = entry == null ? null : AppSpec.forAlias(entry.getClassName());
        if (next == app) return;
        if (next != null && !waitingForInstaller && !waitingForPermission
                && (removal == null || !removal.running)) {
            leave();
            startActivity(new Intent(Intent.ACTION_MAIN)
                    .setComponent(new ComponentName(AppSpec.PACKAGE, next.alias)));
        }
    }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
    private boolean installed() {
        try { getPackageManager().getPackageInfo(app.packageName, 0); return true; }
        catch (PackageManager.NameNotFoundException absent) { return false; }
    }
    private void message(int id) { lastMessage = id; status.setText(id); }
    private void updateButtons() {
        boolean saving = removal != null && removal.running;
        boolean busy = (job != null && job.running) || waitingForInstaller || waitingForPermission || saving;
        install.setEnabled(agreement.isChecked() && !busy);
        agreement.setEnabled(!busy);
        remove.setEnabled(!waitingForInstaller && !waitingForPermission && !saving);
        close.setEnabled(!saving);
        close.setText(job != null && job.running ? R.string.cancel_download : R.string.close);
    }

    private void requestDownload() {
        if (!agreement.isChecked() || waitingForPermission || waitingForInstaller
                || (job != null && job.running) || (removal != null && removal.running)) return;
        if (!getPackageManager().canRequestPackageInstalls()) {
            waitingForPermission = true;
            message(R.string.allow_installs);
            updateButtons();
            try {
                startActivityForResult(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                        Uri.parse("package:" + getPackageName())), ALLOW_INSTALLS);
            } catch (ActivityNotFoundException unavailable) {
                waitingForPermission = false;
                message(R.string.permission_denied);
                updateButtons();
            }
            return;
        }
        if (job != null) { job.listener = null; job.discard(); }
        job = new DownloadJob(this, app);
        job.listener = this;
        if (!job.start()) { job = null; message(R.string.busy); updateButtons(); return; }
        message(R.string.connecting);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        updateButtons();
        progress.setVisibility(View.VISIBLE);
        progress.setProgress(0);
    }

    @Override public void changed(DownloadJob changed) {
        if (job != changed || !resumed || isFinishing()) return;
        if (job.message == R.string.downloading) {
            int percent = (int) (job.received * 100 / Math.max(1, job.total));
            status.setText(getString(R.string.downloading, job.received >> 20, (job.total + (1 << 20) - 1) >> 20, percent));
            progress.setProgress(percent);
        } else if (job.message == R.string.downloading_unknown) {
            status.setText(getString(R.string.downloading_unknown, job.received >> 20));
        } else if (job.message == R.string.space_needed) {
            status.setText(getString(R.string.space_needed, (job.requiredBytes + (1 << 20) - 1) >> 20));
        } else message(job.message);
        updateButtons();
        progress.setVisibility(job.running ? View.VISIBLE : View.GONE);
        if (!job.running) getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (!job.running && job.verified != null && !waitingForInstaller && !job.cancelled) launchInstaller();
    }

    private void launchInstaller() {
        try {
            ApplicationInfo installer = getPackageManager().getApplicationInfo("com.android.packageinstaller", 0);
            if ((installer.flags & ApplicationInfo.FLAG_SYSTEM) == 0) throw new SecurityException();
            Uri uri = ApkProvider.uri(job.verified);
            pendingFile = job.verified.getName();
            pendingVersion = job.version;
            waitingForInstaller = true;
            updateButtons();
            Intent intent = new Intent(Intent.ACTION_INSTALL_PACKAGE)
                    .setPackage(installer.packageName).setDataAndType(uri, ApkProvider.MIME)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    .putExtra(Intent.EXTRA_RETURN_RESULT, true);
            intent.setClipData(ClipData.newRawUri("Official APK", uri));
            startActivityForResult(intent, INSTALL_APK);
        } catch (Exception unavailable) {
            waitingForInstaller = false;
            clearApk();
            message(R.string.install_cancelled);
            updateButtons();
        }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request == ALLOW_INSTALLS) {
            waitingForPermission = false;
            if (agreement.isChecked() && getPackageManager().canRequestPackageInstalls()) requestDownload();
            else { message(R.string.permission_denied); updateButtons(); }
        } else if (request == INSTALL_APK) {
            waitingForInstaller = false;
            boolean success = false;
            try {
                PackageInfo info = getPackageManager().getPackageInfo(app.packageName, PackageManager.GET_SIGNING_CERTIFICATES);
                success = result == RESULT_OK && info.getLongVersionCode() >= pendingVersion && DownloadJob.matches(info, app);
            } catch (PackageManager.NameNotFoundException absent) { /* not installed */ }
            clearApk();
            if (success) hideShortcut(true);
            else message(R.string.install_cancelled);
            updateButtons();
        }
    }

    private void clearApk() {
        if (pendingFile != null && pendingFile.matches("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}\\.apk")) {
            File file = new File(new File(getCacheDir(), "verified"), pendingFile);
            revokeUriPermission(ApkProvider.uri(file), Intent.FLAG_GRANT_READ_URI_PERMISSION);
            file.delete();
        }
        pendingFile = null;
        if (job != null) { job.listener = null; job.discard(); job = null; }
    }

    private void confirmRemoval() {
        new AlertDialog.Builder(this).setTitle(R.string.remove_title)
                .setMessage(getString(R.string.remove_explanation, app.label))
                .setNegativeButton(R.string.cancel, null)
                .setPositiveButton(R.string.remove, (dialog, which) -> hideShortcut(false)).show();
    }
    private void hideShortcut(boolean installed) {
        if (removal != null && removal.running) return;
        if (job != null) { job.listener = null; job.cancel(); }
        clearApk();
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        removal = new RemovalJob(this, app, installed);
        removal.listener = this::removalChanged;
        message(R.string.removing);
        progress.setVisibility(View.GONE);
        updateButtons();
        removal.start();
    }
    private void removalChanged() {
        if (removal == null || !resumed || isFinishing()) return;
        if (removal.running) { message(R.string.removing); updateButtons(); return; }
        if (removal.success) {
            if (removal.installed) Toast.makeText(this, getString(R.string.success, app.label), Toast.LENGTH_LONG).show();
            finish();
        } else {
            removal.listener = null;
            removal = null;
            message(R.string.remove_failed);
            updateButtons();
        }
    }

    private void showLicence() {
        try (InputStream input = getResources().openRawResource(R.raw.gpl3)) {
            TextView text = new TextView(this);
            text.setText(new String(input.readAllBytes(), StandardCharsets.UTF_8));
            text.setTextSize(14);
            text.setTextIsSelectable(true);
            text.setPadding(dp(20), dp(12), dp(20), dp(12));
            ScrollView scroll = new ScrollView(this);
            scroll.addView(text);
            AlertDialog dialog = new AlertDialog.Builder(this).setTitle(R.string.licence_title)
                    .setView(scroll).setPositiveButton(R.string.close, null).create();
            dialog.show();
            dialog.getWindow().setLayout(Math.min(dp(560), getResources().getDisplayMetrics().widthPixels - dp(32)),
                    (int) (getResources().getDisplayMetrics().heightPixels * 0.8f));
        } catch (java.io.IOException unavailable) { message(R.string.download_failed); }
    }

    private void openSource() {
        try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(app.sourceUrl))); }
        catch (ActivityNotFoundException unavailable) { Toast.makeText(this, R.string.no_browser, Toast.LENGTH_LONG).show(); }
    }
    private void cleanExpired() {
        File[] files = new File(getCacheDir(), "verified").listFiles();
        if (files != null) for (File file : files) {
            if (!file.getName().equals(pendingFile) && file.getName().matches("[a-f0-9-]{36}\\.apk")
                    && System.currentTimeMillis() - file.lastModified() > 86400000L) file.delete();
        }
    }
    private void leave() {
        if (removal != null && removal.running) return;
        if (job != null) { job.listener = null; job.cancel(); }
        if (!waitingForInstaller) clearApk();
        finish();
    }
    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        if (job != null) { job.listener = this; changed(job); }
        if (removal != null) { removal.listener = this::removalChanged; removalChanged(); }
    }
    @Override protected void onStop() {
        resumed = false;
        if (removal != null) removal.listener = null;
        if (job != null) {
            job.listener = null;
            if (!isChangingConfigurations() && !waitingForInstaller) {
                job.cancel();
                message(R.string.cancelled);
            }
        }
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        super.onStop();
    }
    private static final class Retained {
        final AppSpec app;
        final DownloadJob job;
        final RemovalJob removal;
        Retained(AppSpec app, DownloadJob job, RemovalJob removal) {
            this.app = app; this.job = job; this.removal = removal;
        }
    }
    @Override public Object onRetainNonConfigurationInstance() { return new Retained(app, job, removal); }
    @Override protected void onSaveInstanceState(Bundle state) {
        state.putBoolean("agreed", agreement.isChecked());
        state.putBoolean("permission", waitingForPermission);
        state.putBoolean("installer", waitingForInstaller);
        state.putString("file", pendingFile);
        state.putLong("version", pendingVersion);
        state.putInt("message", lastMessage);
        super.onSaveInstanceState(state);
    }
}
