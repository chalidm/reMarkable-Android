#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
cd "$workspace_root"

failure_count=0

echo "Verifying downloaded files..."
if ! sha256sum --check --quiet --strict manifests/downloads.sha256; then
  failure_count=$((failure_count + 1))
else
  echo "OK       upstream downloads and local tools"
fi

echo
echo "Verifying the read-only $RM_DEVICE_MARKETING_NAME snapshot..."
if ! sha256sum --check --quiet --strict "$RM_DEVICE_FILES_MANIFEST"; then
  failure_count=$((failure_count + 1))
else
  echo "OK       device-derived files"
fi

echo
echo "Verifying pinned Git checkouts..."
while IFS=$'\t' read -r relative_path remote_url expected_commit; do
  case "$relative_path" in
    ''|'#'*) continue ;;
  esac

  if [[ ! -d "$relative_path/.git" ]]; then
    echo "MISSING  $relative_path"
    failure_count=$((failure_count + 1))
    continue
  fi

  actual_commit="$(git -C "$relative_path" rev-parse HEAD)"
  actual_remote="$(git -C "$relative_path" remote get-url origin)"
  if [[ "$actual_commit" == "$expected_commit" && "$actual_remote" == "$remote_url" ]]; then
    echo "OK       $relative_path @ $expected_commit"
  else
    echo "MISMATCH $relative_path"
    echo "         expected $remote_url @ $expected_commit"
    echo "         actual   $actual_remote @ $actual_commit"
    failure_count=$((failure_count + 1))
  fi
done < manifests/repositories.tsv

echo
if [[ -f "$RM_ANDROID_PINNED_MANIFEST" ]]; then
  echo "OK       resolved, commit-pinned AOSP manifest"
else
  echo "MISSING  resolved AOSP manifest"
  failure_count=$((failure_count + 1))
fi

if sha256sum --check --quiet --strict "$RM_ANDROID_LFS_MANIFEST"; then
  echo "OK       hydrated ARM64 AOSP Git LFS inputs"
else
  failure_count=$((failure_count + 1))
fi

if [[ -f "$RM_ANDROID_OCI_ARCHIVE" ]]; then
  echo "OK       reDroid Android $RM_ANDROID_VERSION ARM64 OCI archive"
else
  echo "MISSING  reDroid Android $RM_ANDROID_VERSION ARM64 OCI archive"
  failure_count=$((failure_count + 1))
fi

if (( failure_count > 0 )); then
  echo
  echo "Verification failed with $failure_count problem(s)." >&2
  exit 1
fi

echo
echo "All prepared assets verified. This check made no network or device access."
