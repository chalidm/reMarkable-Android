#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Small standalone hot-patch build; the product build also includes AppStarters.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
key_prefix="${1:?usage: build-app-starters.sh /external/apk/releasekey [output-directory]}"
out="${2:-$root/build/app-starters}"
aosp="$root/worktrees/aosp13"
sdk="$aosp/prebuilts/sdk"
app="$root/android/vendor/remarkable/ferrari/appstarter"
[[ "$key_prefix" = /* && -f "$key_prefix.pk8" && -f "$key_prefix.x509.pem" ]] || {
    echo 'An external release-key prefix is required.' >&2; exit 2;
}
for source in prebuilts/sdk prebuilts/jdk/jdk17 prebuilts/r8; do
    revision="$(sed -n "s|.*path=\"$source\" revision=\"\([^\"]*\)\".*|\1|p" "$root/manifests/aosp-redroid-13-pinned.xml")"
    [[ "$revision" =~ ^[a-f0-9]{40}$ && "$(git -C "$aosp/$source" rev-parse HEAD)" = "$revision" ]] || {
        echo "Local $source is not the pinned revision." >&2; exit 1;
    }
    git -C "$aosp/$source" diff --quiet HEAD --
done
export JAVA_HOME="$aosp/prebuilts/jdk/jdk17/linux-x86"
export PATH="$JAVA_HOME/bin:$PATH"
mkdir -p "$out"
stage="$(mktemp -d "$out/.compile.XXXXXXXX")"
mkdir -p "$stage/classes" "$stage/generated" "$stage/dex" "$stage/tests"
aapt="$sdk/tools/linux/bin/aapt2"
"$aapt" compile --dir "$app/res" -o "$stage/resources.zip"
"$aapt" link -I "$sdk/33/public/android.jar" --manifest "$app/AndroidManifest.xml" \
    --java "$stage/generated" --min-sdk-version 33 --target-sdk-version 33 \
    -o "$stage/base.apk" "$stage/resources.zip"
mapfile -t sources < <(rg --files "$app/src" "$stage/generated" -g '*.java' | sort)
javac -encoding UTF-8 --release 11 -classpath "$sdk/33/public/android.jar" -d "$stage/classes" "${sources[@]}"
javac -encoding UTF-8 --release 11 -d "$stage/tests" \
    "$app/src/com/remarkable/appstarter/AppSpec.java" "$app/tests/AppSpecTest.java"
java -cp "$stage/tests" com.remarkable.appstarter.AppSpecTest
jar --create --file "$stage/classes.jar" -C "$stage/classes" .
java -cp "$aosp/prebuilts/r8/r8.jar" com.android.tools.r8.D8 --release --min-api 33 \
    --lib "$sdk/33/public/android.jar" --output "$stage/dex" "$stage/classes.jar"
cp "$stage/base.apk" "$stage/with-dex.apk"
jar --update --file "$stage/with-dex.apk" -C "$stage/dex" classes.dex
"$sdk/tools/linux/bin/zipalign" -f 4 "$stage/with-dex.apk" "$stage/aligned.apk"
java -jar "$sdk/tools/linux/lib/apksigner.jar" sign --key "$key_prefix.pk8" --cert "$key_prefix.x509.pem" \
    --out "$out/AppStarters.apk" "$stage/aligned.apk"
java -jar "$sdk/tools/linux/lib/apksigner.jar" verify --print-certs "$out/AppStarters.apk"
"$sdk/tools/linux/bin/zipalign" -c 4 "$out/AppStarters.apk"
(cd "$out" && sha256sum AppStarters.apk > AppStarters.apk.sha256)
printf 'Built and verified: %s/AppStarters.apk\n' "$out"
