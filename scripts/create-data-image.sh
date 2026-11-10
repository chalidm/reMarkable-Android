#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
output="${1:-$workspace_root/$RM_ANDROID_RUNTIME_DIR/android-data.ext4}"
output_dir="$(dirname "$output")"
output_name="$(basename "$output")"

mkdir -p "$output_dir"
if [[ -e "$output" || -e "$output.sha256" ]]; then
    echo "Refusing to replace existing data image or checksum: $output" >&2
    exit 1
fi
temporary="$(mktemp "$output_dir/.${output_name}.XXXXXX")"
temporary_sidecar="$temporary.sha256"
trap 'rm -f -- "$temporary" "$temporary_sidecar"' EXIT

dd if=/dev/zero of="$temporary" bs=1 count=0 seek="$RM_ANDROID_DATA_BYTES" status=none
mkfs.ext4 -F -L RM_ANDROID_DATA -m 0 -E lazy_itable_init=0,lazy_journal_init=0 "$temporary"
actual_size="$(stat -c '%s' "$temporary")"
if [[ "$actual_size" != "$RM_ANDROID_DATA_BYTES" ]]; then
    echo "Data image size verification failed" >&2
    exit 1
fi
printf '%s  %s\n' "$(sha256sum "$temporary" | cut -d' ' -f1)" "$output_name" > "$temporary_sidecar"
mv -T "$temporary" "$output"
mv -T "$temporary_sidecar" "$output.sha256"
trap - EXIT
echo "Created sparse 8 GiB Android data image: $output"
