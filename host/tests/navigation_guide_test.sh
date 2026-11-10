#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
app="$root/android/vendor/remarkable/ferrari/einkcenter"
stage="$(mktemp -d)"
trap 'rm -f "$stage/com/remarkable/eink/center/NavigationGuidePolicy.class" "$stage/com/remarkable/eink/center/NavigationGuidePolicy\$Button.class" "$stage/com/remarkable/eink/center/NavigationGuidePolicy\$Store.class" "$stage/com/remarkable/eink/center/NavigationGuidePolicyTest.class"; rmdir "$stage/com/remarkable/eink/center" "$stage/com/remarkable/eink" "$stage/com/remarkable" "$stage/com" "$stage"' EXIT
javac -d "$stage" "$app/src/com/remarkable/eink/center/NavigationGuidePolicy.java" \
    "$app/tests/NavigationGuidePolicyTest.java"
overlay="$root/android/vendor/remarkable/ferrari/overlay/systemui/res"
java -cp "$stage" com.remarkable.eink.center.NavigationGuidePolicyTest \
    "$overlay/values-sw372dp/config.xml" "$overlay/values-sw600dp/config.xml" \
    "$overlay/values-sw900dp/config.xml" "$overlay/values/config.xml"
