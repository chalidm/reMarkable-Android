#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
source_vendor="$workspace_root/android/vendor/remarkable/ferrari"
target_vendor="$aosp_root/vendor/remarkable/ferrari"
redroid_product="$aosp_root/device/redroid/redroid.mk"

[[ -f "$aosp_root/build/envsetup.sh" && -f "$redroid_product" ]] || {
    echo "The pinned AOSP/reDroid checkout is incomplete; run scripts/sync-aosp.sh." >&2
    exit 1
}
mkdir -p "$(dirname "$target_vendor")"
# shellcheck disable=SC2016
inherit='$(call inherit-product, vendor/remarkable/ferrari/ferrari.mk)'
rsync -a --delete "$source_vendor/" "$target_vendor/"
printf '# Generated from config/targets/%s.env. Do not edit in AOSP.\nRM_ANDROID_TARGET_FAMILY := %s\n' \
    "$RM_DEVICE_FAMILY" "$RM_DEVICE_FAMILY" > "$target_vendor/selected-target.mk"
# Normalize checkouts prepared by the earlier single-device script.  Merely
# finding the inherit line is insufficient because publication verification
# compares the complete generated integration block.
sed -i 's/^# Paper Pro vendor integration\.$/# Shared reMarkable Android integration./' \
    "$redroid_product"
if ! grep -Fqx "$inherit" "$redroid_product"; then
    printf '\n# Shared reMarkable Android integration.\n%s\n' "$inherit" >> "$redroid_product"
fi
echo "Installed $RM_DEVICE_MARKETING_NAME vendor layer into the disposable AOSP worktree."
