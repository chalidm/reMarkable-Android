#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
reference_root="$workspace_root/$RM_ANDROID_REFERENCE_WORKTREE"
local_manifest_root="$workspace_root/$RM_ANDROID_LOCAL_MANIFEST_ROOT"
llvm_pin="$workspace_root/$RM_ANDROID_LLVM_PIN_MANIFEST"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
repo_tool="$workspace_root/tools/repo"
lfs_dir="$workspace_root/tools/git-lfs-3.7.1"
arm64_webview_root="$aosp_root/external/chromium-webview/prebuilt/arm64"
xdg_root="$workspace_root/.xdg"
repo_config_root="$workspace_root/.repo-config"

if [[ ! -x "$repo_tool" || ! -x "$lfs_dir/git-lfs" ]]; then
  echo "Local repo and Git LFS tools must be present first." >&2
  exit 1
fi

mkdir -p "$aosp_root" "$xdg_root/git" "$repo_config_root"
if [[ ! -f "$xdg_root/git/config" ]]; then
  echo "Missing isolated Git config at $xdg_root/git/config" >&2
  exit 1
fi

export XDG_CONFIG_HOME="$xdg_root"
export REPO_CONFIG_DIR="$repo_config_root"
export PATH="$lfs_dir:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

cd "$aosp_root"
if [[ ! -d .repo/repo ]]; then
  reference_args=()
  if [[ -d "$reference_root/.repo/project-objects" && "$reference_root" != "$aosp_root" ]]; then
    reference_args=(--reference="$reference_root")
  fi
  "$repo_tool" init \
    --partial-clone \
    --no-use-superproject \
    --git-lfs \
    --depth=1 \
    --repo-rev=stable \
    "${reference_args[@]}" \
    -u https://android.googlesource.com/platform/manifest \
    -b "$RM_ANDROID_AOSP_TAG"
fi

mkdir -p .repo/local_manifests
cp "$local_manifest_root/redroid.xml" .repo/local_manifests/redroid.xml
cp "$local_manifest_root/webview.xml" .repo/local_manifests/webview.xml
cp "$llvm_pin" .repo/local_manifests/llvm-pin.xml

# The first pass may report shallow checkout failures for signed tag objects.
# It still fetches those objects. Peel every fetched signed tag to the exact
# commit it names, install the generated local manifest, then perform a clean
# checkout pass. No source revision is changed by this workaround.
if ! "$repo_tool" sync -c -j"$RM_ANDROID_REPO_JOBS" --no-clone-bundle; then
  "$workspace_root/scripts/pin-aosp-tag-commits.py"
  cp "$llvm_pin" .repo/local_manifests/llvm-pin.xml
  "$repo_tool" sync -c -j"$RM_ANDROID_REPO_JOBS" --no-clone-bundle
fi
"$workspace_root/scripts/repair-aosp-checkouts.sh"

# repo's --git-lfs switch permits LFS filters but does not install them in each
# project. Hydrate only the ARM64 WebView binary used by this target; the other
# architecture prebuilts are not build inputs for redroid_arm64_only.
git -C "$arm64_webview_root" lfs install --local
git -C "$arm64_webview_root" lfs pull LineageOS --include=webview.apk
unzip -tqq "$arm64_webview_root/webview.apk"

"$repo_tool" manifest -r -o "$pinned_manifest"
# repo preserves whitespace-only nodes from merged manifests. Normalize those
# nodes so the generated lock manifest remains stable and passes diff checks.
sed -i 's/[[:space:]]\+$//' "$pinned_manifest"
