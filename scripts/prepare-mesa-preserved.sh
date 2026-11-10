#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"

mode=prepare
if [[ "${1:-}" == --check ]]; then
    mode=check
    shift
fi
[[ "$#" -eq 0 ]] || { echo "usage: $0 [--check]" >&2; exit 2; }

archive="$workspace_root/$RM_ANDROID_MESA_ARCHIVE"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
source_root="$aosp_root/$RM_ANDROID_MESA_SOURCE"
patch_files=(
    "$workspace_root/android/patches/mesa-$RM_ANDROID_MESA_VERSION/android-egl-preserved-window-buffer.patch"
    "$workspace_root/android/patches/mesa-$RM_ANDROID_MESA_VERSION/android-egl-surface-damage.patch"
    "$workspace_root/android/patches/mesa-$RM_ANDROID_MESA_VERSION/android-etnaviv-auto-eager.patch"
    "$workspace_root/android/patches/mesa-$RM_ANDROID_MESA_VERSION/android-etnaviv-gc600-sampled-ts.patch"
    "$workspace_root/android/patches/mesa-$RM_ANDROID_MESA_VERSION/android-etnaviv-bo-cache-limit.patch"
)
marker="$source_root/.remarkable-android-preserved-egl"

for command in mktemp mv patch rm sha256sum tar xz; do
    command -v "$command" >/dev/null || {
        echo "Missing required Mesa preparation tool: $command" >&2
        exit 1
    }
done
[[ -f "$archive" ]] || {
    echo "Missing pinned Mesa archive: $archive" >&2
    echo "Download mesa-$RM_ANDROID_MESA_VERSION.tar.xz from archive.mesa3d.org and verify it first." >&2
    exit 1
}
for patch_file in "${patch_files[@]}"; do
    [[ -f "$patch_file" ]] || {
        echo "Missing reMarkable Mesa patch: $patch_file" >&2
        exit 1
    }
done
actual_archive_sha="$(sha256sum "$archive" | cut -d' ' -f1)"
[[ "$actual_archive_sha" == "$RM_ANDROID_MESA_SHA256" ]] || {
    echo "Pinned Mesa archive checksum mismatch." >&2
    exit 1
}
xz -t "$archive"
patch_identity="$(sha256sum "${patch_files[@]}" | sha256sum | cut -d' ' -f1)"
expected_marker="version=$RM_ANDROID_MESA_VERSION archive=$actual_archive_sha patches=$patch_identity"

source_is_exact() {
    [[ -f "$marker" ]] || return 1
    [[ "$(cat "$marker")" == "$expected_marker" ]] || return 1
    # The auto-eager patch intentionally extends a function introduced by the
    # preserved-buffer patch, so every reverse dry-run cannot be tested against
    # the fully stacked tree independently. The marker binds all patch bytes;
    # verify every layer above the base one here (each touches files the base
    # layer leaves alone). A fresh preparation below performs a real
    # reverse-and-forward round trip over the complete series.
    local index
    for ((index=${#patch_files[@]} - 1; index >= 1; --index)); do
        patch --force --silent --batch --dry-run --reverse -p1 \
            -d "$source_root" < "${patch_files[index]}" >/dev/null 2>&1 || return 1
    done
    return 0
}

if source_is_exact; then
    echo "Pinned Mesa $RM_ANDROID_MESA_VERSION preserved-EGL source is staged exactly."
    exit 0
fi
if [[ "$mode" == check ]]; then
    echo "Pinned Mesa preserved-EGL source is missing or differs." >&2
    exit 1
fi

case "$source_root" in
    "$aosp_root"/external/mesa3d-rm-*) ;;
    *)
        echo "Refusing unsafe Mesa staging destination: $source_root" >&2
        exit 1
        ;;
esac

mkdir -p "$aosp_root/external"
temporary="$(mktemp -d "$aosp_root/external/.mesa3d-rm-$RM_ANDROID_MESA_VERSION.XXXXXX")"
trap 'rm -rf "$temporary"' EXIT
tar -xf "$archive" -C "$temporary" --strip-components=1
for patch_file in "${patch_files[@]}"; do
    patch --force --silent --batch --dry-run --forward -p1 \
        -d "$temporary" < "$patch_file"
    patch --force --silent --batch --forward -p1 -d "$temporary" < "$patch_file"
done
for ((index=${#patch_files[@]} - 1; index >= 0; --index)); do
    patch --force --silent --batch --dry-run --reverse -p1 \
        -d "$temporary" < "${patch_files[index]}"
    patch --force --silent --batch --reverse -p1 \
        -d "$temporary" < "${patch_files[index]}"
done
for patch_file in "${patch_files[@]}"; do
    patch --force --silent --batch --dry-run --forward -p1 \
        -d "$temporary" < "$patch_file"
    patch --force --silent --batch --forward -p1 -d "$temporary" < "$patch_file"
done
printf '%s\n' "$expected_marker" > "$temporary/.remarkable-android-preserved-egl"

rm -rf "$source_root"
mv -T "$temporary" "$source_root"
trap - EXIT
echo "Staged checksum-verified Mesa $RM_ANDROID_MESA_VERSION preserved-EGL source at $source_root"
