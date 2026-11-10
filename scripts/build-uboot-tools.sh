#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source_root="$workspace_root/worktrees/uboot/uboot-imx-rel-5.7-wd-3.27.2.1-c153308bb32c"
output_root="$workspace_root/build/uboot-tools"
install_root="$workspace_root/tools/host-bin"
sdk_native_bin="$workspace_root/toolchains/ferrari-sdk/sysroots/x86_64-codexsdk-linux/usr/bin"

mkdir -p "$output_root" "$install_root"
export PATH="$sdk_native_bin:$PATH"
command -v bison >/dev/null 2>&1 || { echo "Bison is unavailable; install the SDK first." >&2; exit 1; }
command -v flex >/dev/null 2>&1 || { echo "Flex is unavailable; install the SDK first." >&2; exit 1; }
make -C "$source_root" O="$output_root" HOSTCC=gcc tools-only_defconfig
"$source_root/scripts/config" --file "$output_root/.config" --disable TOOLS_MKEFICAPSULE
make -C "$source_root" O="$output_root" HOSTCC=gcc olddefconfig
make -C "$source_root" O="$output_root" HOSTCC=gcc -j"$(nproc)" tools-only
for tool in mkimage dumpimage; do
    [[ -x "$output_root/tools/$tool" ]] || { echo "U-Boot did not produce $tool" >&2; exit 1; }
    cp "$output_root/tools/$tool" "$install_root/$tool"
done
echo "Host FIT tools written to $install_root"
