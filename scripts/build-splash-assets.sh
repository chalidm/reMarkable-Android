#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_image="$workspace_root/assets/splashes/remarkable-android-boot.jpg"
output="$workspace_root/android/vendor/remarkable/$RM_DEVICE_FAMILY/bootanimation/bootanimation.zip"
sidecar="$output.sha256"

for command in ffmpeg ffprobe jar sha256sum; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing splash build command: $command" >&2
        exit 1
    }
done
[[ -f "$source_image" ]] || { echo "Missing boot splash source: $source_image" >&2; exit 1; }

readarray -t source_geometry < <(
    ffprobe -v error -select_streams v:0 -show_entries stream=width,height \
        -of default=noprint_wrappers=1:nokey=1 "$source_image"
)
source_width="${source_geometry[0]:-}"
source_height="${source_geometry[1]:-}"
[[ "$source_width" =~ ^[0-9]+$ && "$source_height" =~ ^[0-9]+$ ]] || {
    echo "Boot splash source has no valid geometry" >&2
    exit 1
}

mkdir -p "$workspace_root/build"
mkdir -p "$(dirname "$output")"
temporary="$(mktemp -d "$workspace_root/build/.splash-assets.XXXXXX")"
trap 'rm -rf "$temporary"' EXIT
mkdir -p "$temporary/part0"
printf '%s %s 1\np 1 0 part0\n' "$RM_ANDROID_WIDTH" "$RM_ANDROID_HEIGHT" \
    > "$temporary/desc.txt"
ffmpeg -hide_banner -loglevel error -y -i "$source_image" -frames:v 1 \
    -vf "scale=${RM_ANDROID_WIDTH}:${RM_ANDROID_HEIGHT}:force_original_aspect_ratio=decrease:flags=lanczos,pad=${RM_ANDROID_WIDTH}:${RM_ANDROID_HEIGHT}:(ow-iw)/2:(oh-ih)/2:color=white,format=rgb24" \
    "$temporary/part0/0000.png"

# Stable mtimes plus a manifest-free jar make the ignored zip reproducible.
# The sole frame is stored, not deflated: bootanimation reads compressed PNG.
touch -d '1980-01-01 00:00:00 UTC' "$temporary/desc.txt" "$temporary/part0/0000.png"
(
    cd "$temporary"
    TZ=UTC jar c0Mf "$temporary/bootanimation.zip" desc.txt part0/0000.png
)
mv "$temporary/bootanimation.zip" "$output"
(
    cd "$(dirname "$output")"
    sha256sum "$(basename "$output")" > "$(basename "$sidecar")"
)
echo "Built static $RM_DEVICE_MARKETING_NAME Android boot splash: $output"
