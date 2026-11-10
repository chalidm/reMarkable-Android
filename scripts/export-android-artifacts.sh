#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
frame_client_library=libremarkable_frame_client.so
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    frame_client_library=libremarkable_frame_client_chiappa.so
fi
product="$RM_ANDROID_PRODUCT"
android_out_root="$workspace_root/$RM_ANDROID_WORKTREE/$RM_ANDROID_OUT_DIR"
source_root="${1:-$android_out_root/target/product/$product}"
final_root="$workspace_root/$RM_ANDROID_ARTIFACT_DIR"
artifact_parent="$(dirname "$final_root")"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
soong_variables="$android_out_root/soong/soong.variables"
mkdir -p "$artifact_parent"
stage="$(mktemp -d "$artifact_parent/.android.XXXXXX")"
checksum_file="$(mktemp "$artifact_parent/.android-sha256.XXXXXX")"
trap 'rm -rf "$stage"; rm -f "$checksum_file"' EXIT

[[ -f "$soong_variables" ]] || {
    echo "Missing Soong build configuration: $soong_variables" >&2
    exit 1
}
expected_cpu_variant=cortex-a53
[[ "$RM_DEVICE_FAMILY" == chiappa ]] && expected_cpu_variant=cortex-a55
grep -q "\"DeviceCpuVariant\": \"$expected_cpu_variant\"" "$soong_variables" || {
    echo "Android product was not configured for the $RM_DEVICE_MARKETING_NAME $expected_cpu_variant CPU." >&2
    exit 1
}

copy_required() {
    local relative="$1" mode="${2:-0644}"
    [[ -f "$source_root/$relative" ]] || {
        echo "Missing completed Android artifact: $source_root/$relative" >&2
        exit 1
    }
    install -D -m "$mode" "$source_root/$relative" "$stage/$relative"
}

for image in system.img vendor.img; do
    [[ -f "$source_root/$image" ]] || {
        echo "Missing completed Android image: $source_root/$image" >&2
        exit 1
    }
    cp --reflink=auto --sparse=always "$source_root/$image" "$stage/$image"
done

copy_required system/build.prop
copy_required vendor/build.prop
copy_required system/bin/surfaceflinger 0755
# Chromium requires fixed-size memfds from Android's shared-memory allocator.
copy_required system/lib64/libcutils.so 0644
# Files delegates media-backed APK opening to Downloads UI.
copy_required system/priv-app/DownloadProviderUi/DownloadProviderUi.apk
# Exact Mesa 24.0.8 vendor EGL loader with GPU-backed preserved-window
# semantics, and the Gallium/etnaviv driver from the same Meson run. The two
# exchange private Mesa interfaces and reject a mismatched pair - this loader
# fails in eglInitialize against the base's prebuilt driver - so they are
# exported and shipped together. The reDroid GLES, GBM, and gralloc libraries
# remain untouched.
if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    copy_required vendor/lib64/egl/libEGL_mesa_rm_preserved.so 0755
    copy_required vendor/lib64/dri/libgallium_dri_rm_preserved.so 0755
    copy_required vendor/lib64/libglapi_rm_preserved.so 0755
    copy_required vendor/lib64/egl/libGLESv1_CM_mesa_rm_preserved.so 0755
    copy_required vendor/lib64/egl/libGLESv2_mesa_rm_preserved.so 0755
fi
copy_required vendor/bin/gpu_config.sh 0755
copy_required vendor/etc/init/redroid.common.rc
copy_required "vendor/lib64/hw/hwcomposer.$RM_DEVICE_FAMILY.so" 0755
if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    copy_required vendor/lib64/hw/gralloc.ferrari_gbm.so 0755
fi
# Native Wi-Fi: nl80211 supplicant with its AIDL service declaration.
copy_required vendor/bin/hw/wpa_supplicant 0755
copy_required vendor/lib64/libkeystore-wifi-hidl.so 0755
copy_required vendor/lib64/libkeystore-engine-wifi-hidl.so 0755
copy_required vendor/lib64/android.system.wifi.keystore@1.0.so 0755
copy_required vendor/lib64/android.system.keystore2-V1-ndk.so 0755
copy_required vendor/lib64/android.hardware.security.keymint-V1-ndk.so 0755
copy_required vendor/bin/wpa_cli 0755
copy_required vendor/etc/init/android.hardware.wifi.supplicant-service.rc
copy_required vendor/etc/vintf/manifest/android.hardware.wifi.supplicant.xml
# Native Bluetooth: the real HAL plus the Paper Pro vendor transport library.
copy_required vendor/lib64/libbt-vendor.so 0755
copy_required vendor/bin/hw/android.hardware.bluetooth@1.1-service 0755
copy_required vendor/lib64/hw/android.hardware.bluetooth@1.0-impl.so 0755
copy_required vendor/etc/init/android.hardware.bluetooth@1.1-service.rc
# Android 13 software A2DP.  Keep the provider, AudioFlinger-facing module,
# its host audio service, both in-process session libraries, their vendor HIDL
# dependencies, VINTF declaration, and policy XMLs in one exported set so a
# focused overlay build cannot ship half of the route.  The session AIDL shim
# still translates legacy HIDL codec structures and therefore cannot use the
# system copies across the vendor linker namespace.  The pinned base audio
# service lacks the dlopen hook for createIBluetoothAudioProviderFactory,
# despite coming from an Android 13 base.
copy_required vendor/bin/hw/android.hardware.audio.service 0755
copy_required vendor/etc/init/android.hardware.audio.service.rc
copy_required vendor/lib64/hw/audio.bluetooth.default.so
copy_required vendor/lib64/android.hardware.bluetooth.audio-impl.so
copy_required vendor/lib64/android.hardware.audio.common@5.0.so
copy_required vendor/lib64/android.hardware.bluetooth.audio@2.0.so
copy_required vendor/lib64/android.hardware.bluetooth.audio@2.1.so
copy_required vendor/lib64/libbluetooth_audio_session.so
copy_required vendor/lib64/libbluetooth_audio_session_aidl.so
copy_required vendor/etc/vintf/manifest/bluetooth_audio.xml
# reDroid owns the generic product-output target for this basename.  Stage the
# Ferrari policy directly into the exported overlay set so its source and the
# software-A2DP binaries are always updated as one transaction.
install -D -m 0644 \
    "$workspace_root/android/vendor/remarkable/ferrari/audio/audio_policy_configuration.xml" \
    "$stage/vendor/etc/audio_policy_configuration.xml"
copy_required vendor/etc/bluetooth_audio_policy_configuration_7_0.xml
copy_required vendor/lib64/hw/gralloc.redroid.so 0755
copy_required vendor/lib64/libhwc2on1adapter.so 0755
copy_required "vendor/lib64/$frame_client_library" 0755
copy_required system/lib64/libhwui.so 0755
copy_required vendor/usr/idc/Elan_marker_input.idc
copy_required vendor/usr/idc/Elan_touch_input.idc
copy_required system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk
copy_required system/etc/permissions/privapp-permissions-com.remarkable.android.xml
copy_required system/app/EinkProvision/EinkProvision.apk
copy_required system/product/priv-app/InkLauncher/InkLauncher.apk
copy_required system/product/app/Gallery2/Gallery2.apk
copy_required system/priv-app/EinkCenter/EinkCenter.apk
copy_required system/priv-app/EinkMetricsHud/EinkMetricsHud.apk
copy_required system/priv-app/InkPad/InkPad.apk
copy_required system/priv-app/MarginNotes/MarginNotes.apk
copy_required system/etc/permissions/privapp-permissions-com.remarkable.eink.center.xml
copy_required system/etc/permissions/remarkable-host-control.xml
copy_required vendor/bin/hw/android.hardware.lights-service.ferrari 0755
copy_required vendor/etc/init/android.hardware.lights-service.ferrari.rc
copy_required vendor/etc/vintf/manifest/android.hardware.light-service.ferrari.xml
copy_required vendor/bin/hw/android.hardware.power-service.ferrari 0755
copy_required vendor/etc/init/android.hardware.power-service.ferrari.rc
copy_required vendor/etc/vintf/manifest/android.hardware.power-service.ferrari.xml
# USB gadget HAL: guest side of the host-brokered MTP function (docs/USB.md).
copy_required vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari 0755
copy_required vendor/lib64/android.hardware.usb.gadget@1.0.so 0755
copy_required vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc
copy_required vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml
# The host owns physical suspend. This rebuilt Health HAL keeps battery polling
# and power-supply uevents, but its periodic timer cannot wake the host merely
# to refresh the gauge. It also stabilizes the MAX1726x charge-termination
# oscillation against the MAX77963 Full state so SystemUI does not redraw the
# battery glyph every poll (docs/ANDROID_SLEEP.md, docs/PERFORMANCE.md).
copy_required vendor/bin/hw/android.hardware.health-service.example 0755
# Replaces redroid's private-/sys autosuspend loop with the host blocker
# bridge. The host remains fail-closed if its datagram lease disappears.
copy_required system/bin/hw/android.system.suspend@1.0-service 0755
# Rebuilt lmkd with the container cgroup memsw guard (docs/PERFORMANCE.md). Native
# binary, no resource-ID coupling, so unlike services.jar it is safe over the base.
copy_required system/bin/lmkd 0755
# Patched SystemUI: the shade's scrim colour is a Java constant in AOSP, so it
# has to come from our build rather than the reDroid base.
copy_required system/system_ext/priv-app/SystemUI/SystemUI.apk
# Guest USB/MTP policy. framework-res.apk is exported only as a compatibility
# witness: build-android-overlay proves it is byte-identical to the pinned base
# before it overlays the matching services.jar and Settings package.
copy_required system/framework/framework-res.apk
copy_required system/framework/services.jar
copy_required system/framework/oat/arm64/services.art
copy_required system/framework/oat/arm64/services.odex
copy_required system/framework/oat/arm64/services.vdex
copy_required system/system_ext/priv-app/Settings/Settings.apk
copy_required system/system_ext/priv-app/Settings/oat/arm64/Settings.odex
copy_required system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex
copy_required system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk
copy_required system/system_ext/framework/androidx.window.extensions.jar
copy_required system/system_ext/framework/androidx.window.sidecar.jar
copy_required system/system_ext/etc/permissions/androidx.window.extensions.xml
copy_required system/system_ext/etc/permissions/androidx.window.sidecar.xml

# Soong's dexpreopt files target the locally built boot image, while the
# deployed runtime deliberately retains the pinned reDroid boot image. Re-run
# dex2oat against that exact base before checksumming/exporting; otherwise ART
# rejects services, Settings, and every replaced APK and compiles them under
# severe boot-time memory pressure on the 2 GiB tablet.
"$workspace_root/scripts/preopt-usb-framework-against-base.sh" "$stage"

# The base-compatible script emitted the complete APK/ODEX/VDEX sets directly
# into the stage. Never overwrite those outputs with Soong's locally-bound
# preopts after this point.
copy_required system/product/overlay/RemarkableEinkFrameworkOverlay.apk
copy_required system/product/overlay/RemarkableEinkSettingsProviderOverlay.apk
copy_required system/product/overlay/RemarkableEinkSystemUIOverlay.apk
copy_required system/product/overlay/RemarkableEinkLauncher3Overlay.apk
for metadata in build_fingerprint.txt installed-files.txt installed-files-vendor.txt misc_info.txt; do
    copy_required "$metadata"
done

printf 'schema=1\ntarget=%s\nandroid=%s\naosp_tag=%s\nproduct=%s\nvariant=%s\ncpu_variant=%s\nresolution=%sx%s\ndpi=%s\naosp_manifest_sha256=%s\n' \
    "$RM_DEVICE_FAMILY" \
    "$RM_ANDROID_VERSION" "$RM_ANDROID_AOSP_TAG" "$product" "$RM_ANDROID_VARIANT" \
    "$expected_cpu_variant" \
    "$RM_ANDROID_WIDTH" "$RM_ANDROID_HEIGHT" "$RM_ANDROID_DPI" \
    "$(sha256sum "$pinned_manifest" | cut -d' ' -f1)" \
    > "$stage/BUILD-METADATA"
(
    cd "$stage"
    find . -type f ! -name SHA256SUMS -print0 | LC_ALL=C sort -z |
        xargs -0 sha256sum > "$checksum_file"
)
mv "$checksum_file" "$stage/SHA256SUMS"

rm -rf "$final_root"
mv -T "$stage" "$final_root"
trap - EXIT
echo "Exported checksummed Android product artifacts to $final_root"
