#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_root="$workspace_root/$RM_KERNEL_SOURCE_DIR"
patch_root="$workspace_root/kernel/patches"
mode="apply"

if [[ "${1:-}" == "--check" ]]; then
    mode="check"
    shift
fi
[[ "$#" -eq 0 ]] || {
    echo "Usage: $0 [--check]" >&2
    exit 2
}

[[ -f "$source_root/drivers/input/touchscreen/elants_spi.c" ]] || {
    echo "Pinned Ferrari kernel source is missing: $source_root" >&2
    exit 1
}
command -v patch >/dev/null 2>&1 || {
    echo "GNU patch is required to prepare the Ferrari kernel source." >&2
    exit 1
}

mapfile -d '' -t patches < <(find "$patch_root" -maxdepth 1 -type f -name '*.patch' -print0 | sort -z)
[[ "${#patches[@]}" -gt 0 ]] || {
    echo "No target kernel patches found under $patch_root" >&2
    exit 1
}

for patch_file in "${patches[@]}"; do
    patch_name="$(basename "$patch_file")"
    if patch --dry-run --silent --batch --forward -d "$source_root" -p1 \
        < "$patch_file" >/dev/null 2>&1; then
        if [[ "$mode" == "check" ]]; then
            echo "Kernel patch is not applied: $patch_name" >&2
            exit 1
        fi
        patch --silent --batch --forward -d "$source_root" -p1 < "$patch_file"
        echo "Applied target kernel patch: $patch_name"
    elif patch --dry-run --silent --batch --reverse -d "$source_root" -p1 \
        < "$patch_file" >/dev/null 2>&1; then
        echo "Target kernel patch already applied: $patch_name"
    else
        echo "Target kernel source does not match patch: $patch_name" >&2
        exit 1
    fi
done
