#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Build the RAM-only Ferrari boot diagnostic FIT.
#
# The result is identical to the deployed Android kernel except that it embeds
# a small initramfs whose /init records how far the boot got.  It is intended
# for `fastboot boot` only: it is never written to a root slot and it does not
# change the A/B selector.
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_root="$workspace_root/$RM_KERNEL_SOURCE_DIR"
reference_build="$workspace_root/$RM_KERNEL_BUILD_DIR"
output_root="$workspace_root/build/diag/kernel"
initramfs_root="$workspace_root/build/diag/initramfs"
artifact_root="$workspace_root/build/diag"
environment_file="$workspace_root/toolchains/ferrari-sdk/environment-setup-cortexa53-crypto-remarkable-linux"

[[ -f "$environment_file" ]] || { echo "Ferrari SDK is not installed." >&2; exit 1; }
[[ -f "$reference_build/.config" ]] || {
    echo "Run scripts/build-kernel.sh first; $reference_build/.config is required." >&2
    exit 1
}
"$workspace_root/scripts/apply-kernel-patches.sh"

# shellcheck disable=SC1090
source "$environment_file"
export PATH="$workspace_root/tools/host-bin:$PATH"
source_date_epoch="$(stat -c '%Y' "$source_root/ferrari.its")"
export SOURCE_DATE_EPOCH="$source_date_epoch"
export KBUILD_BUILD_TIMESTAMP="@$SOURCE_DATE_EPOCH"
export KBUILD_BUILD_USER=remarkable-android
export KBUILD_BUILD_HOST=host-build

echo "==> staging initramfs"
rm -rf "$initramfs_root"
mkdir -p "$initramfs_root"/{proc,sys,dev,mnt}
# The SDK's default flags target a shared userspace; the initramfs needs a
# fully static binary because no dynamic loader exists before switch_root.
${CC} -Os -static -Wall -Wextra -o "$initramfs_root/init" "$workspace_root/diag/init.c"
"${CROSS_COMPILE:-aarch64-remarkable-linux-}strip" "$initramfs_root/init"
chmod 0755 "$initramfs_root/init"
# RM_DIAG_HANDOFF=1 additionally switch_roots into the Android slot after the
# log is durable.  Still RAM-only: no slot is written and the selector is
# untouched, so an ordinary reboot returns to stock.
if [[ "${RM_DIAG_HANDOFF:-0}" == 1 ]]; then
    : > "$initramfs_root/switchroot"
    echo "    hand-off enabled: will switch_root into the Android slot"
fi
file "$initramfs_root/init" 2>/dev/null || true

echo "==> preparing kernel build tree (reusing $reference_build objects)"
if [[ ! -d "$output_root" ]]; then
    mkdir -p "$(dirname "$output_root")"
    cp -a "$reference_build" "$output_root"
fi

echo "==> applying diagnostic kernel configuration"
config="$output_root/.config"
python3 - "$config" "$initramfs_root" <<'PY'
import sys
config_path, initramfs = sys.argv[1], sys.argv[2]
wanted = {
    "CONFIG_BLK_DEV_INITRD": "y",
    "CONFIG_INITRAMFS_SOURCE": f'"{initramfs}"',
    "CONFIG_INITRAMFS_COMPRESSION_NONE": "y",
    "CONFIG_RD_GZIP": "y",
}
lines = open(config_path).read().splitlines()
out, seen = [], set()
for line in lines:
    key = line.split("=", 1)[0] if "=" in line else line.removeprefix("# ").removesuffix(" is not set")
    if key in wanted:
        out.append(f"{key}={wanted[key]}")
        seen.add(key)
    else:
        out.append(line)
for key, value in wanted.items():
    if key not in seen:
        out.append(f"{key}={value}")
open(config_path, "w").write("\n".join(out) + "\n")
PY

# The pinned tree already contains generated kconfig lexer/parser sources, so
# olddefconfig does not need flex/bison on this host.
make -C "$source_root" O="$output_root" olddefconfig
grep -E '^CONFIG_(BLK_DEV_INITRD|INITRAMFS_SOURCE)=' "$config"
"$workspace_root/scripts/check-kernel-config.sh" "$config"

echo "==> building diagnostic Image"
make -C "$source_root" O="$output_root" -j"$(nproc)" Image dtbs

echo "==> packaging diagnostic FIT"
mkdir -p "$artifact_root"
(
    cd "$output_root"
    cp -f "$source_root/ferrari.its" ferrari.its
    mkimage -E -p 0x3000 -f ferrari.its "$artifact_root/diag-fitImage"
)
sha256sum "$artifact_root/diag-fitImage" | tee "$artifact_root/diag-fitImage.sha256"
echo "Diagnostic FIT written to $artifact_root/diag-fitImage"
