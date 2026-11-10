#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
source_root="$workspace_root/tools/host-deps/lib/x86_64-linux-gnu"
mapfile -t clang_roots < <(
    find "$aosp_root/prebuilts/clang/host/linux-x86" -mindepth 1 -maxdepth 1 \
        -type d -name 'clang-*' -print 2>/dev/null | sort -V
)
[[ "${#clang_roots[@]}" -gt 0 ]] || {
    echo "Pinned AOSP Clang directory is missing below $aosp_root" >&2
    exit 1
}
android_out_root="$aosp_root/$RM_ANDROID_OUT_DIR"
host_library_root="$android_out_root/host/linux-x86/lib64"
soong_host_library_root="$android_out_root/soong/host/linux-x86/lib64"

# AOSP creates legacy RenderScript helpers in the selected OUT_DIR after this
# bootstrap runs. Install the pinned ABI-5 libraries there unconditionally;
# waiting for ldd to see a not-yet-created helper made target-specific output
# directories fail halfway through a full build.
need_compat=1
target_roots=("$host_library_root" "$soong_host_library_root")
for clang_root in "${clang_roots[@]}"; do
    clang_library_root="$clang_root/lib64"
    [[ -d "$clang_library_root" ]] || {
        echo "Pinned AOSP Clang library directory is missing: $clang_root" >&2
        exit 1
    }
    for tool in clang.real llvm-as; do
        [[ -x "$clang_root/bin/$tool" ]] || continue
        if [[ "$(ldd "$clang_root/bin/$tool" 2>/dev/null || true)" == *'not found'* ]]; then
            need_compat=1
            target_roots+=("$clang_library_root")
            break
        fi
    done
done
if (( need_compat )); then
    mkdir -p "${target_roots[@]}"
    for library in libncurses libtinfo; do
        source_link="$source_root/$library.so.5"
        [[ -L "$source_link" ]] || {
            echo "Missing project-local compatibility library: $source_link" >&2
            exit 1
        }
        source_file="$(readlink -f "$source_link")"
        for target_root in "${target_roots[@]}"; do
            target_file="$target_root/$(basename "$source_file")"
            install -m 0644 "$source_file" "$target_file"
            ln -sfn "$(basename "$source_file")" "$target_root/$library.so.5"
        done
    done
fi
for clang_root in "${clang_roots[@]}"; do
    for tool in clang.real llvm-as; do
        [[ -x "$clang_root/bin/$tool" ]] || continue
        if [[ "$(ldd "$clang_root/bin/$tool" 2>/dev/null || true)" == *'not found'* ]]; then
            echo "AOSP compiler remains unresolved: $clang_root/bin/$tool" >&2
            exit 1
        fi
    done
done
for generated_tool in \
    "$android_out_root/host/linux-x86/bin/bcc_strip_attr" \
    "$android_out_root/soong/host/linux-x86/bin/llvm-rs-cc"; do
    if [[ -x "$generated_tool" && "$(ldd "$generated_tool" 2>/dev/null || true)" == *'not found'* ]]; then
        echo "AOSP generated host tool remains unresolved: $generated_tool" >&2
        exit 1
    fi
done
if (( need_compat )); then
    echo 'Installed pinned ncurses ABI compatibility for AOSP host tools.'
else
    echo 'AOSP host compilers need no legacy ncurses compatibility layer.'
fi
