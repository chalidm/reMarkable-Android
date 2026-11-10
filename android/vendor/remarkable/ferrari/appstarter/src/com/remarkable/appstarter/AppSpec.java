// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

import java.net.URI;
import java.net.URISyntaxException;

/** Fixed catalogue, not a general-purpose URL/package installer. */
enum AppSpec {
    FDROID("F-Droid", "InstallFdroid", "org.fdroid.fdroid", "https://f-droid.org/F-Droid.apk",
            "https://f-droid.org/en/packages/org.fdroid.fdroid/",
            "43238d512c1e5eb2d6569f4a3afbf5523418b82e0a3ed1552770abb9a9c9ccab", 64L << 20),
    // A WebView-based browser: it renders through the system WebView, which
    // works on both tablets. A Chromium-engine browser needs an OpenGL ES 3
    // context that the Paper Pro GPU does not provide.
    EINKBRO("EinkBro", "InstallEinkBro", "info.plateaukao.einkbro",
            "https://github.com/plateaukao/einkbro/releases/latest/download/app-arm64-v8a-release.apk",
            "https://github.com/plateaukao/einkbro",
            "85ca929ba5b709f910b7513fd5be1045f0cebf1ad091ab7123ede3380905ba65", 64L << 20);

    static final String PACKAGE = "com.remarkable.appstarter";
    final String label, alias, packageName, downloadUrl, sourceUrl, signer;
    final long maxBytes;

    AppSpec(String label, String alias, String packageName, String downloadUrl,
            String sourceUrl, String signer, long maxBytes) {
        this.label = label;
        this.alias = PACKAGE + "." + alias;
        this.packageName = packageName;
        this.downloadUrl = downloadUrl;
        this.sourceUrl = sourceUrl;
        this.signer = signer;
        this.maxBytes = maxBytes;
    }

    static AppSpec forAlias(String name) {
        for (AppSpec app : values()) if (app.alias.equals(name)) return app;
        return null;
    }

    boolean permits(String address) {
        try {
            URI uri = new URI(address);
            if (!"https".equals(uri.getScheme()) || uri.getRawUserInfo() != null
                    || uri.getRawFragment() != null || (uri.getPort() != -1 && uri.getPort() != 443)) return false;
            String host = uri.getHost();
            String path = uri.getRawPath();
            if (path == null || path.contains("%") || path.contains("..")) return false;
            if (this == FDROID) {
                return "f-droid.org".equals(host) && uri.getRawQuery() == null
                        && ("/F-Droid.apk".equals(path)
                        || path.matches("/repo/org\\.fdroid\\.fdroid_[0-9]+\\.apk"));
            }
            if ("github.com".equals(host) && uri.getRawQuery() == null) {
                return downloadUrl.equals(address)
                        || path.matches("/plateaukao/einkbro/releases/download/[A-Za-z0-9._-]+/app-arm64-v8a-release\\.apk");
            }
            // GitHub's official release-asset CDN. A matching package/signing
            // certificate is required afterwards; no arbitrary APK is trusted.
            return "release-assets.githubusercontent.com".equals(host)
                    && path.matches("/github-production-release-asset/[0-9]+/[A-Za-z0-9-]+");
        } catch (URISyntaxException invalid) {
            return false;
        }
    }

    long requiredSpace(long length) {
        long size = length > 0 ? length : maxBytes;
        if (size > maxBytes) throw new IllegalArgumentException("APK too large");
        return size * 3 + (64L << 20); // download, installer staging and extraction headroom
    }
}
