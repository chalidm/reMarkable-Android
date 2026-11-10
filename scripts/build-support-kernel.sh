#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Isolated diagnostic kernel; never replaces normal port/payload artifacts.
set -euo pipefail
workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
target="${1:-ferrari}"
case "$target" in ferrari|chiappa) ;; *) echo 'target must be ferrari or chiappa' >&2; exit 2;; esac
# The model was validated above; this is its pinned configuration for the
# selected stock base (RM_STOCK_BASE, default the newest supported one).
export RM_TARGET="$target"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
reference_source="$workspace_root/$RM_KERNEL_SOURCE_DIR"
reference_build="$workspace_root/$RM_KERNEL_BUILD_DIR"
support_root="$workspace_root/build/stock-$RM_STOCK_BASE_OS/$target/support-kernel"
source_root="$support_root/source"
output_root="$support_root/kernel"
artifact_root="$support_root/artifacts"
archive="$workspace_root/$RM_KERNEL_SOURCE_ARCHIVE"
expected_archive="$(awk -v path="$RM_KERNEL_SOURCE_ARCHIVE" '$2 == path { print $1 }' \
    "$workspace_root/manifests/downloads.sha256")"
[[ "$expected_archive" =~ ^[0-9a-f]{64}$ ]]
test "$(sha256sum "$archive" | cut -d' ' -f1)" = "$expected_archive"
cmp "$reference_build/.config" "$workspace_root/$RM_KERNEL_ARTIFACT_DIR/kernel.config"
RM_TARGET="$target" bash "$workspace_root/scripts/apply-kernel-patches.sh" --check

if [[ ! -d "$source_root" ]]; then
    mkdir -p "$support_root"
    cp -a --reflink=auto "$reference_source" "$source_root"
    cp -a --reflink=auto "$reference_build" "$output_root"
    # A copied out-of-tree build's source symlink must not point at production.
    test -L "$output_root/source"
    ln -sfn "$source_root" "$output_root/source"
    patch --fuzz=0 --batch --forward -d "$source_root" -p1 < "$workspace_root/kernel/support/instrument.patch"
fi
patch --fuzz=0 --dry-run --silent --batch --reverse -d "$source_root" -p1 \
    < "$workspace_root/kernel/support/instrument.patch"
if ! patch --fuzz=0 --dry-run --silent --force --reverse -d "$source_root" -p1 < "$workspace_root/kernel/support/printk.patch"; then
    patch --fuzz=0 --batch --forward -d "$source_root" -p1 < "$workspace_root/kernel/support/printk.patch"
fi
install -m 0644 "$workspace_root/kernel/support/recorder.c" "$source_root/init/rm_support_recorder.c"
install -m 0644 "$workspace_root/kernel/support/format.h" "$source_root/init/rm_support_format.h"
mapfile -t environments < <(compgen -G "$workspace_root/$RM_TARGET_SDK_DIR/$RM_TARGET_SDK_PATTERN")
test "${#environments[@]}" = 1
environment_file="${environments[0]}"
# shellcheck disable=SC1090
source "$environment_file"
export PATH="$workspace_root/tools/host-bin:$PATH"
SOURCE_DATE_EPOCH="$(stat -c '%Y' "$reference_source/$RM_KERNEL_ITS")"
export SOURCE_DATE_EPOCH
export KBUILD_BUILD_TIMESTAMP="@$SOURCE_DATE_EPOCH"
export KBUILD_BUILD_USER=remarkable-android KBUILD_BUILD_HOST=host-build
# Hold verbose early initcall messages until the MMC recorder can drain them.
# This is the only diagnostic config delta; modules and all DTBs stay pinned.
"$source_root/scripts/config" --file "$output_root/.config" --set-val LOG_BUF_SHIFT 20
make -C "$source_root" O="$output_root" olddefconfig
make -C "$source_root" O="$output_root" -j"${RM_SUPPORT_BUILD_JOBS:-12}" Image dtbs
config_delta="$("$source_root/scripts/diffconfig" "$reference_build/.config" "$output_root/.config")"
[[ "$config_delta" == ' LOG_BUF_SHIFT 17 -> 20' ]] || {
    printf 'Unexpected diagnostic config changes:\n%s\n' "$config_delta" >&2
    exit 3
}
mkdir -p "$artifact_root"
(
    cd "$output_root"
    cp "$source_root/$RM_KERNEL_ITS" "$RM_KERNEL_ITS"
    if [[ "$RM_KERNEL_AHAB" == 1 ]]; then
        ahab_mkimage="$(command -v mkimage_imx8)"
        mkimage -f "$RM_KERNEL_ITS" "$artifact_root/fitImage.raw"
        "$ahab_mkimage" -soc IMX9 -c \
            -data "$artifact_root/fitImage.raw" a35 0x90000000 \
            -out "$artifact_root/$RM_KERNEL_FIT_OUTPUT" -images_hash sha256
    else
        mkimage -E -p 0x3000 -f "$RM_KERNEL_ITS" "$artifact_root/$RM_KERNEL_FIT_OUTPUT"
    fi
)
install -m 0644 "$output_root/.config" "$artifact_root/kernel.config"
${CC} -O2 -static -Wall -Wextra -Werror \
    -DRMK_DEVICE_FAMILY=\""$target"\" \
    -DRMK_ANDROID_KERNEL_RELEASE=\""$RM_ANDROID_KERNEL_RELEASE"\" \
    -o "$artifact_root/rm-support-capsulectl" "$workspace_root/kernel/support/capsulectl.c"
for dtb in $RM_KERNEL_DTB_NAMES; do
    cmp "$output_root/arch/arm64/boot/dts/freescale/$dtb" "$workspace_root/$RM_KERNEL_ARTIFACT_DIR/$dtb"
done
(cd "$artifact_root" && sha256sum "$RM_KERNEL_FIT_OUTPUT" kernel.config)
bash "$workspace_root/scripts/build-support-report.sh" "$target"
echo 'Only the diagnostic kernel was built; no tablet/payload/server changes.'
