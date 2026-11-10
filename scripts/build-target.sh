#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
environment_file="$(find -H "$workspace_root/$RM_TARGET_SDK_DIR" -maxdepth 1 -type f -name "$RM_TARGET_SDK_PATTERN" -print -quit 2>/dev/null || true)"
build_root="$workspace_root/$RM_HOST_TARGET_BUILD_DIR"
stage_root="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"
quill_root="$workspace_root/sources/quill"
vendor_library="$workspace_root/$RM_DEVICE_SNAPSHOT_DIR/$RM_QUILL_LIBRARY_PATH"

[[ -n "$environment_file" ]] || { echo "$RM_DEVICE_MARKETING_NAME SDK is not installed." >&2; exit 1; }
[[ -f "$vendor_library" ]] || { echo "$RM_DEVICE_MARKETING_NAME libqsgepaper snapshot is missing." >&2; exit 1; }
[[ "$(sha256sum "$vendor_library" | cut -d' ' -f1)" == "$RM_STOCK_QUILL_SHA256" ]] || {
    echo "$RM_DEVICE_MARKETING_NAME libqsgepaper snapshot does not match the pinned stock ABI." >&2
    exit 1
}
for layout_value in "${RM_QUILL_PMODE_INVOKER_OFFSET:-}" "${RM_QUILL_PMODE_TIMER_OFFSET:-}"; do
    [[ "$layout_value" =~ ^0x[0-9a-f]+$ ]] || {
        echo "Stock base $RM_STOCK_BASE_OS has no reviewed panel-library PMode layout." >&2
        exit 1
    }
done
unset LD_LIBRARY_PATH
# shellcheck disable=SC1090
source "$environment_file"

rm -rf "$build_root" "$stage_root"
cmake -S "$workspace_root" -B "$build_root" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DRM_ANDROID_BUILD_TESTS=OFF \
    -DRM_ANDROID_DISPLAY_WIDTH="$RM_ANDROID_WIDTH" \
    -DRM_ANDROID_DISPLAY_HEIGHT="$RM_ANDROID_HEIGHT" \
    -DRM_ANDROID_DISPLAY_DPI="$RM_ANDROID_DPI" \
    -DRM_ANDROID_PANEL_BUFFER_WIDTH="$RM_PANEL_BUFFER_WIDTH" \
    -DRM_ANDROID_DEFAULT_SCAN_LANES="$RM_ANDROID_CPU_RENDER_LANES" \
    -DRM_ANDROID_DEVICE_FAMILY="$RM_DEVICE_FAMILY" \
    -DCMAKE_INSTALL_PREFIX=/usr
cmake --build "$build_root" --parallel
DESTDIR="$stage_root" cmake --install "$build_root"

# The shim tracks the vendor Quill ABI, which moves with the stock OS. Keep that
# delta as a workspace patch over the pinned checkout rather than as an untracked
# edit, so the pin still describes what gets built.
"$workspace_root/scripts/apply-quill-patches.sh"

mkdir -p "$build_root/quill" "$stage_root/usr/lib"
qt_include="$SDKTARGETSYSROOT/usr/include"
read -r -a cxx_command <<< "$CXX"
"${cxx_command[@]}" -fPIC -shared -O2 -std=c++17 \
    -fstack-protector-strong -fno-omit-frame-pointer -D_FORTIFY_SOURCE=3 \
    -DQUILL_ACEP2_PMODE_INVOKER_OFFSET="$RM_QUILL_PMODE_INVOKER_OFFSET" \
    -DQUILL_ACEP2_PMODE_TIMER_OFFSET="$RM_QUILL_PMODE_TIMER_OFFSET" \
    -I "$qt_include" -I "$qt_include/QtCore" -I "$qt_include/QtGui" \
"$quill_root/src/vendor_probe.cpp" \
"$quill_root/src/quill_c.cpp" \
    -L "$(dirname "$vendor_library")" -lqsgepaper -lQt6Gui -lQt6Core -ldl \
    -Wl,-rpath,/usr/lib/plugins/scenegraph \
    -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack \
    -o "$stage_root/usr/lib/libquill.so"

# The shim must carry the private layout of exactly this stock base's library.
grep -aFq "quill-acep2-pmode-layout invoker=$RM_QUILL_PMODE_INVOKER_OFFSET timer=$RM_QUILL_PMODE_TIMER_OFFSET" \
        "$stage_root/usr/lib/libquill.so" || {
    echo "libquill.so was not built for the stock $RM_STOCK_BASE_OS panel-library layout." >&2
    exit 1
}

"$workspace_root/scripts/build-iptables.sh" "$stage_root"
"$workspace_root/scripts/build-iproute2.sh" "$stage_root"

(
    cd "$stage_root/usr/sbin"
    for binary in rm-slotctl rm-sync-fence-test rm-androidd \
                  rm-android-displayd rm-android-startup-gate rm-android-home-unlock rm-inkd \
                  rm-frame-demo rm-android-powerd rm-android-sessiond \
                  rm-android-sleepd rm-android-usbd rm-session-splash \
                  rm-android-btd; do
        sha256sum "$binary" > "$binary.sha256"
    done
)
(
    cd "$stage_root/usr/lib"
    sha256sum libquill.so > libquill.so.sha256
)

find "$stage_root" -type f -exec file {} +
if find "$stage_root" -type f -exec file {} + | grep -vE 'ARM aarch64|script|text|JSON|empty' | grep -q 'ELF'; then
    echo "Target staging area contains a non-AArch64 ELF file" >&2
    exit 1
fi
echo "$RM_DEVICE_MARKETING_NAME target binaries staged at $stage_root"
