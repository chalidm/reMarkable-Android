// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;
import javax.net.ssl.HttpsURLConnection;

/** No service, boot receiver, telemetry, persistent worker or public storage. */
final class DownloadJob {
    interface Listener { void changed(DownloadJob job); }
    private static final AtomicBoolean ACTIVE = new AtomicBoolean();
    private static final long DEADLINE_MS = 30 * 60 * 1000;
    private final Context context;
    private final Handler main = new Handler(Looper.getMainLooper());
    final AppSpec app;
    volatile Listener listener;
    volatile boolean running, cancelled;
    volatile int message = R.string.connecting;
    volatile long received, total, requiredBytes, version;
    volatile File verified;
    private volatile HttpsURLConnection connection;

    DownloadJob(Context context, AppSpec app) {
        this.context = context.getApplicationContext();
        this.app = app;
    }

    boolean start() {
        if (!ACTIVE.compareAndSet(false, true)) return false;
        running = true;
        new Thread(this::run, "official-app-download").start();
        return true;
    }

    void cancel() {
        cancelled = true;
        // Cancellation never blocks the UI behind a socket read. The read
        // timeout remains a bound if a platform disconnect cannot interrupt it.
        HttpsURLConnection active = connection;
        if (active != null) new Thread(active::disconnect, "cancel-app-download").start();
        discard();
    }

    synchronized void discard() {
        if (verified != null) {
            verified.delete();
            verified = null;
        }
    }

    private void changed() {
        main.post(() -> { if (listener != null) listener.changed(this); });
    }

    private void checkCancelled(long started) throws Failure {
        if (cancelled) throw new Failure(R.string.cancelled);
        if (SystemClock.elapsedRealtime() - started > DEADLINE_MS) {
            throw new Failure(R.string.download_failed);
        }
    }

    private void run() {
        File pending = null;
        final long started = SystemClock.elapsedRealtime();
        try {
            File directory = new File(context.getCacheDir(), "pending");
            if (!directory.isDirectory() && !directory.mkdirs()) throw new IOException();
            // Only one worker exists. Leftovers from a killed earlier process
            // belong exclusively to this app's dedicated download directory.
            File[] old = directory.listFiles();
            if (old != null) for (File file : old) {
                if (file.getName().matches("download-[A-Za-z0-9-]+\\.apk")) file.delete();
            }
            String address = app.downloadUrl;
            for (int redirects = 0; ; redirects++) {
                checkCancelled(started);
                if (!app.permits(address) || redirects > 5) throw new Failure(R.string.source_changed);
                connection = (HttpsURLConnection) new URL(address).openConnection();
                connection.setInstanceFollowRedirects(false);
                connection.setConnectTimeout(15000);
                connection.setReadTimeout(20000);
                connection.setRequestProperty("User-Agent", "reMarkable-App-Starters/1");
                connection.setRequestProperty("Accept-Encoding", "identity");
                int status = connection.getResponseCode();
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    String location = connection.getHeaderField("Location");
                    if (location == null) throw new Failure(R.string.source_changed);
                    address = new URL(new URL(address), location).toString();
                    connection.disconnect();
                    connection = null;
                    continue;
                }
                if (status != 200) throw new IOException();
                total = connection.getContentLengthLong();
                if (total > app.maxBytes || total == 0) throw new Failure(R.string.too_large);
                requiredBytes = app.requiredSpace(total);
                if (directory.getUsableSpace() < requiredBytes) throw new Failure(R.string.space_needed);
                pending = File.createTempFile("download-", ".apk", directory);
                message = total > 0 ? R.string.downloading : R.string.downloading_unknown;
                changed();
                long lastUpdate = started;
                try (InputStream input = connection.getInputStream();
                        FileOutputStream output = new FileOutputStream(pending)) {
                    byte[] buffer = new byte[65536];
                    int count;
                    while ((count = input.read(buffer)) != -1) {
                        checkCancelled(started);
                        received += count;
                        if (received > app.maxBytes || (total > 0 && received > total)) {
                            throw new Failure(R.string.too_large);
                        }
                        output.write(buffer, 0, count);
                        if (SystemClock.elapsedRealtime() - lastUpdate >= 1000) {
                            lastUpdate = SystemClock.elapsedRealtime();
                            changed();
                        }
                    }
                    output.getFD().sync();
                }
                break;
            }
            checkCancelled(started);
            if (received < 10240 || (total > 0 && received != total)) throw new Failure(R.string.too_large);
            message = R.string.verifying;
            changed();
            PackageInfo info = context.getPackageManager().getPackageArchiveInfo(
                    pending.getAbsolutePath(), PackageManager.GET_SIGNING_CERTIFICATES);
            if (!matches(info, app) || info.applicationInfo == null
                    || info.applicationInfo.minSdkVersion > Build.VERSION.SDK_INT
                    || (info.splitNames != null && info.splitNames.length != 0)) {
                throw new Failure(R.string.untrusted);
            }
            checkCancelled(started);
            File ready = new File(context.getCacheDir(), "verified");
            if (!ready.isDirectory() && !ready.mkdirs()) throw new IOException();
            synchronized (this) {
                checkCancelled(started);
                verified = new File(ready, UUID.randomUUID() + ".apk");
                Files.move(pending.toPath(), verified.toPath(), StandardCopyOption.ATOMIC_MOVE);
                version = info.getLongVersionCode();
                message = R.string.confirm_install;
            }
        } catch (Failure failure) {
            message = failure.message;
        } catch (Exception failure) {
            // Never surface signed CDN query tokens, device paths or a raw
            // server response in user-facing/logged errors.
            message = R.string.download_failed;
        } finally {
            HttpsURLConnection active = connection;
            if (active != null) active.disconnect();
            connection = null;
            if (pending != null) pending.delete();
            if (message != R.string.confirm_install) discard();
            if (cancelled) {
                discard();
                message = R.string.cancelled;
            }
            running = false;
            ACTIVE.set(false);
            changed();
        }
    }

    static boolean matches(PackageInfo info, AppSpec app) {
        if (info == null || !app.packageName.equals(info.packageName) || info.signingInfo == null
                || info.signingInfo.hasMultipleSigners()) return false;
        // Android's installer cryptographically verifies the APK and any
        // rotation lineage. This pre-check pins the original official signer;
        // it does not replace the platform verifier or installation consent.
        Signature[] certificates = info.signingInfo.getSigningCertificateHistory();
        if (certificates == null) return false;
        for (Signature certificate : certificates) {
            try {
                byte[] hash = MessageDigest.getInstance("SHA-256").digest(certificate.toByteArray());
                StringBuilder hex = new StringBuilder();
                for (byte value : hash) hex.append(String.format(java.util.Locale.ROOT, "%02x", value & 255));
                if (app.signer.equals(hex.toString())) return true;
            } catch (java.security.NoSuchAlgorithmException impossible) {
                return false;
            }
        }
        return false;
    }

    private static final class Failure extends IOException {
        final int message;
        Failure(int message) { this.message = message; }
    }
}
