#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
export PATH="$workspace_root/tools/host-bin:$workspace_root/$RM_ANDROID_WORKTREE/prebuilts/build-tools/linux-x86/bin:$PATH"

required=(bash cmake gcc g++ make git patch sha256sum tar python3 rsync mksquashfs mkfs.ext4 strings modinfo ffmpeg ffprobe jar)
kernel=(flex bison bc openssl cpio zstd)
android=(meson ninja zip unzip xmllint xsltproc)
optional=(fakeroot mkimage jq clang qemu-system-aarch64 shellcheck)
missing_required=0

check_group() {
    local label="$1"
    shift
    local command
    printf '%s:\n' "$label"
    for command in "$@"; do
        if command -v "$command" >/dev/null 2>&1; then
            printf '  OK       %-24s %s\n' "$command" "$(command -v "$command")"
        else
            printf '  MISSING  %s\n' "$command"
            if [[ "$label" != "Optional" ]]; then
                missing_required=$((missing_required + 1))
            fi
        fi
    done
}

check_group "Core" "${required[@]}"
check_group "Kernel" "${kernel[@]}"
check_group "Android" "${android[@]}"
if /usr/bin/python3 -c 'import mako; assert tuple(map(int, mako.__version__.split(".")[:2])) >= (0, 8)' \
        >/dev/null 2>&1; then
    printf '  OK       %-24s %s\n' "python3-mako" "/usr/bin/python3"
else
    printf '  MISSING  %s\n' "python3-mako"
    missing_required=$((missing_required + 1))
fi
check_group "Optional" "${optional[@]}"

if (( missing_required != 0 )); then
    printf '\nInstall on Debian/Ubuntu:\n' >&2
    printf '  sudo apt-get install -y flex bison cpio zstd jq meson ninja-build python3-mako bc libssl-dev libelf-dev dwarves zip unzip libxml2-utils xsltproc lib32z1-dev libgl1-mesa-dev fakeroot u-boot-tools kmod\n' >&2
    exit 1
fi
