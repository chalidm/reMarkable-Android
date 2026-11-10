#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Regenerates the ignored resources.rcc for the AppLoad "Switch to Android"
# frontend. AppLoad registers each application bundle under /<manifest id>, so
# the qrc carries plain relative paths and the manifest entry addresses them as
# /ui/switch.qml. The rcc binary format is Qt-version-stable for plain files;
# the Ferrari SDK supplies the matching Qt resource compiler.
set -euo pipefail

source_root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
workspace_root="$(cd "$source_root/../../.." && pwd)"
rcc="$workspace_root/toolchains/ferrari-sdk/sysroots/x86_64-codexsdk-linux/usr/libexec/rcc"
output="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/appload/switch-to-android/resources.rcc"

[[ -x "$rcc" ]] || {
    echo "Ferrari SDK rcc is missing: $rcc" >&2
    exit 1
}
mkdir -p "$(dirname "$output")"
cd "$source_root"
"$rcc" --binary -o "$output" application.qrc
echo "Wrote $output"
