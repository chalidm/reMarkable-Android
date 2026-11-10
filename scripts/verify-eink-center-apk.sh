#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

aapt2="${1:?aapt2 path required}"
apk="${2:?EinkCenter APK path required}"
workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
manifest="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/AndroidManifest.xml"
version="$(sed -n 's/.*android:versionCode="\([0-9][0-9]*\)".*/\1/p' "$manifest")"
[[ "$version" =~ ^[0-9]+$ ]]
badging="$("$aapt2" dump badging "$apk")"
tree="$("$aapt2" dump xmltree "$apk" --file AndroidManifest.xml)"

require_match() {
    local pattern="$1" value="$2" description="$3"
    grep -Eq "$pattern" <<< "$value" || {
        echo "INVALID  E-Ink Center $description" >&2
        exit 1
    }
}

require_match "package: name='com.remarkable.eink.center' versionCode='$version'" \
    "$badging" 'is not the current controller version'
require_match "uses-permission: name='android.permission.SYSTEM_APPLICATION_OVERLAY'" \
    "$badging" 'lacks its explicit system-overlay permission'
require_match 'android:persistent\([^)]*\)=true$' \
    "$tree" 'is not persistent'
require_match 'android:name\([^)]*\)="(com\.remarkable\.eink\.center)?\.EinkCenterApplication"' \
    "$tree" 'does not restart its watcher on process creation'
echo 'OK       E-Ink Center overlay permission and controller lifecycle'
python3 "$workspace_root/scripts/verify-refresh-help.py" "$apk"
