// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

public final class AppSpecTest {
    private static int checks;
    private static void check(boolean value) {
        checks++;
        if (!value) throw new AssertionError("Policy check " + checks);
    }
    public static void main(String[] args) {
        for (AppSpec app : AppSpec.values()) {
            check(app.permits(app.downloadUrl));
            check(!app.permits(app.downloadUrl.replace("https:", "http:")));
            check(!app.permits(app.downloadUrl + "#fragment"));
            check(!app.permits(app.downloadUrl + "?url=https://evil.test/app.apk"));
            // Construct a credential-bearing negative fixture without storing
            // a credential-shaped URL in the published source tree.
            check(!app.permits(app.downloadUrl.replace("https://", "https://" + "user:pass" + '@')));
            check(!app.permits("file:///data/private.apk"));
            check(!app.permits("https://127.0.0.1/app.apk"));
            check(!app.permits("https://f-droid.org.evil.test/F-Droid.apk"));
            check(!app.permits("https://evil.test/https://f-droid.org/F-Droid.apk"));
            check(AppSpec.forAlias(app.alias) == app);
            check(app.requiredSpace(123) == 369 + (64L << 20));
            check(app.requiredSpace(-1) == app.maxBytes * 3 + (64L << 20));
            try { app.requiredSpace(app.maxBytes + 1); throw new AssertionError(); }
            catch (IllegalArgumentException expected) { checks++; }
        }
        check(AppSpec.forAlias(AppSpec.PACKAGE + ".InstallActivity") == null);
        check(AppSpec.forAlias("org.evil.InstallFdroid") == null);
        check(AppSpec.FDROID.permits("https://f-droid.org/repo/org.fdroid.fdroid_123.apk"));
        check(!AppSpec.FDROID.permits("https://f-droid.org:444/F-Droid.apk"));
        check(!AppSpec.FDROID.permits("https://f-droid.org/repo/another.app.apk"));
        check(!AppSpec.FDROID.permits("https://f-droid.org/repo/../F-Droid.apk"));
        check(!AppSpec.FDROID.permits("https://f-droid.org/%46-Droid.apk"));
        check(AppSpec.EINKBRO.permits("https://github.com/plateaukao/einkbro/releases/download/v16.7.1/app-arm64-v8a-release.apk"));
        check(AppSpec.EINKBRO.permits("https://release-assets.githubusercontent.com/github-production-release-asset/1/abcd-123?token=opaque"));
        check(!AppSpec.EINKBRO.permits("https://release-assets.githubusercontent.com/anything.apk"));
        check(!AppSpec.EINKBRO.permits("https://github.com/other/einkbro/releases/download/v1/app-arm64-v8a-release.apk"));
        check(!AppSpec.EINKBRO.permits("https://github.com/plateaukao/einkbro/releases/download/v1/app-universal-release.apk"));
        check(!AppSpec.EINKBRO.permits("https://github.com/plateaukao/einkbro/releases/download/snapshot/../v1/app-arm64-v8a-release.apk"));
        check(!AppSpec.EINKBRO.permits("https://github.com/uazo/cromite/releases/download/v1/arm64_ChromePublic.apk"));
        check(!AppSpec.EINKBRO.permits("https://release-assets.githubusercontent.com.evil.test/github-production-release-asset/1/a"));
        System.out.println("PASS: " + checks + " official-source, alias, ABI and storage policy checks");
    }
}
