#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_root="$workspace_root/$RM_KERNEL_SOURCE_DIR"
output_root="$workspace_root/$RM_KERNEL_BUILD_DIR"
final_artifact_root="$workspace_root/$RM_KERNEL_ARTIFACT_DIR"
read -r -a fragment_paths <<< "$RM_KERNEL_ANDROID_FRAGMENTS"
fragments=()
for fragment_path in "${fragment_paths[@]}"; do
    fragments+=("$workspace_root/$fragment_path")
done
"$workspace_root/scripts/apply-kernel-patches.sh"
environment_file="$(find -H "$workspace_root/$RM_TARGET_SDK_DIR" -maxdepth 1 -type f -name "$RM_TARGET_SDK_PATTERN" -print -quit 2>/dev/null || true)"
if [[ -z "$environment_file" ]]; then
    echo "$RM_DEVICE_MARKETING_NAME SDK is not installed under $RM_TARGET_SDK_DIR." >&2
    exit 1
fi

# The vendor SDK intentionally defines the cross compiler and sysroot.
# shellcheck disable=SC1090
source "$environment_file"
export PATH="$workspace_root/tools/host-bin:$PATH"
# Anchor all embedded build/FIT timestamps to a timestamp stored in the pinned
# vendor source archive instead of the wall clock.
source_date_epoch="$(stat -c '%Y' "$source_root/$RM_KERNEL_ITS")"
export SOURCE_DATE_EPOCH="$source_date_epoch"
export KBUILD_BUILD_TIMESTAMP="@$SOURCE_DATE_EPOCH"
export KBUILD_BUILD_USER=remarkable-android
export KBUILD_BUILD_HOST=host-build
for command in flex bison bc make python3 openssl mkimage; do
    if ! command -v "$command" >/dev/null 2>&1; then
        echo "Missing kernel build dependency: $command" >&2
        exit 1
    fi
done
ahab_mkimage="${RM_AHAB_MKIMAGE:-$(command -v mkimage_imx8 || true)}"
if [[ "$RM_KERNEL_AHAB" == 1 && ! -x "$ahab_mkimage" ]]; then
    echo "Missing NXP AHAB image tool in the selected target SDK" >&2
    exit 1
fi
artifact_parent="$(dirname "$final_artifact_root")"
mkdir -p "$output_root" "$artifact_parent"
artifact_root="$(mktemp -d "$artifact_parent/.kernel.XXXXXX")"
trap 'rm -rf "$artifact_root"' EXIT
mkdir -p "$artifact_root/modules"
external_module_root="$output_root/external/rm_sync_fence"
rm -rf "$external_module_root"
mkdir -p "$external_module_root"
install -m 0644 "$workspace_root/kernel/modules/rm_sync_fence/Makefile" \
    "$workspace_root/kernel/modules/rm_sync_fence/rm_sync_fence.c" \
    "$external_module_root/"
sync_fence_include="$workspace_root/android/vendor/remarkable/ferrari/framebridge/include"

make -C "$source_root" O="$output_root" "$RM_KERNEL_DEFCONFIG"
"$source_root/scripts/kconfig/merge_config.sh" -m -O "$output_root" \
    "$output_root/.config" "${fragments[@]}"
make -C "$source_root" O="$output_root" olddefconfig
"$workspace_root/scripts/check-kernel-config.sh" "$output_root/.config" "${fragments[@]}"
make -C "$source_root" O="$output_root" -j"$(nproc)" Image dtbs modules
make -C "$source_root" O="$output_root" \
    M="$external_module_root" RM_SYNC_FENCE_INCLUDE="$sync_fence_include" \
    -j"$(nproc)" modules
make -C "$source_root" O="$output_root" modules_install \
    INSTALL_MOD_PATH="$artifact_root/modules"
make -C "$source_root" O="$output_root" \
    M="$external_module_root" RM_SYNC_FENCE_INCLUDE="$sync_fence_include" \
    modules_install \
    INSTALL_MOD_PATH="$artifact_root/modules" INSTALL_MOD_DIR=extra

(
    cd "$output_root"
    cp "$source_root/$RM_KERNEL_ITS" "$RM_KERNEL_ITS"
    if [[ "$RM_KERNEL_AHAB" == 1 ]]; then
        mkimage -f "$RM_KERNEL_ITS" "$artifact_root/fitImage.raw"
        "$ahab_mkimage" -soc IMX9 -c \
            -data "$artifact_root/fitImage.raw" a35 0x90000000 \
            -out "$artifact_root/$RM_KERNEL_FIT_OUTPUT" -images_hash sha256
        rm -f "$artifact_root/fitImage.raw"
    else
        # Ferrari's U-Boot expects the vendor FIT layout: the external
        # payloads start at the absolute 0x3000 boundary.
        mkimage -E -p 0x3000 -f "$RM_KERNEL_ITS" \
            "$artifact_root/$RM_KERNEL_FIT_OUTPUT"
    fi
)
cp "$output_root/.config" "$artifact_root/kernel.config"
read -r -a dtb_names <<< "$RM_KERNEL_DTB_NAMES"
for dtb_name in "${dtb_names[@]}"; do
    cp "$output_root/arch/arm64/boot/dts/freescale/$dtb_name" "$artifact_root/"
    if [[ -n "${RM_KERNEL_DTB_SHA256:-}" ]]; then
        actual_dtb_sha256="$(sha256sum "$artifact_root/$dtb_name" | cut -d' ' -f1)"
        [[ "$actual_dtb_sha256" == "$RM_KERNEL_DTB_SHA256" ]] || {
            echo "$RM_DEVICE_MARKETING_NAME $dtb_name does not match the pinned stock DTB." >&2
            exit 1
        }
    fi
done
(
    cd "$artifact_root"
    checksum_file="$(mktemp .SHA256SUMS.XXXXXX)"
    find . -type f ! -name 'SHA256SUMS' ! -name '.SHA256SUMS.*' -print0 |
        sort -z | xargs -0 sha256sum > "$checksum_file"
    mv -f "$checksum_file" SHA256SUMS
)
rm -rf "$final_artifact_root"
mv "$artifact_root" "$final_artifact_root"
trap - EXIT
echo "$RM_DEVICE_MARKETING_NAME kernel artifacts written to $final_artifact_root"
