#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
projects_root="$aosp_root/.repo/projects"
[[ -d "$projects_root" ]] || { echo "AOSP project metadata is missing" >&2; exit 1; }

# repo/stable can leave zero-byte index locks when its shallow signed-tag
# checkout path aborts. This helper is called only after repo sync has exited.
while IFS= read -r -d '' lock; do
    [[ ! -s "$lock" ]] || { echo "Refusing to remove non-empty Git index lock: $lock" >&2; exit 1; }
    echo "Removing stale zero-byte checkout lock: ${lock#"$aosp_root"/}"
    unlink "$lock"
done < <(find "$projects_root" -type f -name index.lock -print0 | sort -z)

repaired=0
while IFS= read -r -d '' git_dir; do
    [[ ! -e "$git_dir/index" ]] || continue
    relative="${git_dir#"$projects_root"/}"
    relative="${relative%.git}"
    [[ -d "$aosp_root/$relative" ]] || {
        echo "Missing worktree for AOSP project $relative" >&2
        exit 1
    }
    echo "Reconstructing incomplete checkout: $relative"
    git -C "$aosp_root/$relative" read-tree --reset -u HEAD
    repaired=$((repaired + 1))
done < <(find "$projects_root" -type d -name '*.git' -print0 | sort -z)

missing="$(find "$projects_root" -type d -name '*.git' ! -exec test -e '{}/index' ';' -print -quit)"
[[ -z "$missing" ]] || { echo "AOSP checkout still lacks an index: $missing" >&2; exit 1; }
echo "AOSP checkout index verification passed ($repaired reconstructed project(s))."
