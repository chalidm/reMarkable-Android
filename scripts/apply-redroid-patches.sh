#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
patch_root="$(realpath -e "$workspace_root/sources/redroid-patches/$RM_ANDROID_PATCH_TAG")"
state_root="$aosp_root/.repo/remarkable-android/redroid-patches"
progress_file="$state_root/progress.tsv"
hash_file="$state_root/patch-set.sha256"
complete_file="$state_root/complete"

[[ -f "$aosp_root/build/envsetup.sh" && -d "$patch_root" ]] || {
    echo "The Android $RM_ANDROID_VERSION checkout or pinned reDroid patch set is missing." >&2
    exit 1
}

patch_hash="$({
    cd "$patch_root"
    find . -type f -name '*.patch' -print0 | sort -z | xargs -0 sha256sum
} | sha256sum | cut -d' ' -f1)"

mkdir -p "$state_root"
if [[ -f "$hash_file" && "$(tr -d '\n' < "$hash_file")" != "$patch_hash" ]]; then
    echo "The reDroid patch set changed after patching began; refusing to mix revisions." >&2
    echo "Use a fresh AOSP worktree or deliberately restore every project recorded in $progress_file." >&2
    exit 1
fi
printf '%s\n' "$patch_hash" > "$hash_file"
touch "$progress_file"

if [[ -f "$complete_file" && "$(tr -d '\n' < "$complete_file")" == "$patch_hash" ]]; then
    while IFS=$'\t' read -r project _before after; do
        [[ -n "$project" ]] || continue
        [[ "$(git -C "$aosp_root/$project" rev-parse HEAD)" == "$after" ]] || {
            echo "Patched project moved after completion: $project" >&2
            exit 1
        }
    done < "$progress_file"
    echo "Pinned reDroid patches are already applied."
    exit 0
fi

mapfile -t projects < <(
    cd "$patch_root"
    find . -type f -name '*.patch' -printf '%h\n' | sed 's#^\./##' | sort -u
)
[[ "${#projects[@]}" -gt 0 ]] || { echo "No reDroid patches found." >&2; exit 1; }

for project in "${projects[@]}"; do
    source_dir="$aosp_root/$project"
    [[ -d "$source_dir" ]] || { echo "Missing AOSP project for patch set: $project" >&2; exit 1; }
    recorded="$(awk -F '\t' -v name="$project" '$1 == name { print $0 }' "$progress_file")"
    if [[ -n "$recorded" ]]; then
        recorded_after="$(printf '%s\n' "$recorded" | cut -f3)"
        [[ "$(git -C "$source_dir" rev-parse HEAD)" == "$recorded_after" ]] || {
            echo "Previously patched project no longer matches its recorded commit: $project" >&2
            exit 1
        }
        continue
    fi
    [[ -z "$(git -C "$source_dir" status --porcelain)" ]] || {
        echo "Refusing to patch a dirty AOSP project: $project" >&2
        exit 1
    }
    before="$(git -C "$source_dir" rev-parse HEAD)"
    mapfile -t patches < <(find "$patch_root/$project" -maxdepth 1 -type f -name '*.patch' | sort)
    echo "Applying ${#patches[@]} reDroid patch(es) to $project"
    if ! GIT_COMMITTER_NAME='reDroid patch import' \
         GIT_COMMITTER_EMAIL='redroid-patches@localhost' \
         git -C "$source_dir" am --3way --committer-date-is-author-date "${patches[@]}"; then
        git -C "$source_dir" am --abort || true
        echo "Patch application stopped cleanly at $project; completed projects are recorded." >&2
        exit 1
    fi
    after="$(git -C "$source_dir" rev-parse HEAD)"
    printf '%s\t%s\t%s\n' "$project" "$before" "$after" >> "$progress_file"
done

printf '%s\n' "$patch_hash" > "$complete_file"
echo "Applied the pinned Android $RM_ANDROID_VERSION reDroid patch set transactionally."
