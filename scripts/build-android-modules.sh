#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# Focused builds mutate the same generated target selector as complete builds.
# Use the same lock across both entry points.
command -v flock >/dev/null 2>&1 || {
    echo 'Missing Android build dependency: flock' >&2
    exit 1
}
mkdir -p "$workspace_root/build"
exec 9>"$workspace_root/build/.android-target-build.lock"
flock -n 9 || {
    echo 'Another Android target build is already using the shared AOSP checkout.' >&2
    exit 1
}
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
product="$RM_ANDROID_PRODUCT"
variant="$RM_ANDROID_VARIANT"
jobs="${RM_ANDROID_BUILD_JOBS:-$(nproc)}"
scope="${RM_ANDROID_BUILD_SCOPE:-integration}"
# shellcheck disable=SC1091
source "$workspace_root/scripts/android-build-environment.sh"
product_output="$OUT_DIR/target/product/$product"
frame_client_target=libremarkable_frame_client
frame_client_library=libremarkable_frame_client.so
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    frame_client_target=libremarkable_frame_client_chiappa
    frame_client_library=libremarkable_frame_client_chiappa.so
fi
export PATH="$workspace_root/tools/host-bin:$aosp_root/prebuilts/build-tools/linux-x86/bin:$PATH"

if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    # Ferrari's private Mesa build uses host Meson/Ninja. Chiappa has no 3D
    # GPU and deliberately leaves the custom etnaviv stack out of its graph.
    RM_ANDROID_MESON_BIN="$(command -v meson || true)"
    RM_ANDROID_NINJA_BIN="$(command -v ninja || true)"
    [[ -n "$RM_ANDROID_MESON_BIN" && -n "$RM_ANDROID_NINJA_BIN" ]] || {
        echo "Missing Mesa build tools: meson and ninja" >&2
        exit 1
    }
    export RM_ANDROID_MESON_BIN RM_ANDROID_NINJA_BIN
fi

[[ -f "$pinned_manifest" ]] || {
    echo "Pinned source manifest is missing; complete scripts/sync-aosp.sh first." >&2
    exit 1
}
"$workspace_root/scripts/apply-redroid-patches.sh"
"$workspace_root/scripts/apply-local-android-patches.sh"
"$workspace_root/scripts/install-aosp-overlay.sh"
"$workspace_root/scripts/install-aosp-host-compat.sh"
if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    "$workspace_root/scripts/prepare-mesa-preserved.sh"
fi

cd "$aosp_root"
# AOSP's envsetup and its generated shell functions intentionally probe unset
# variables; keep errexit/pipefail, but do not impose nounset on that interface.
set +u
# shellcheck disable=SC1091
source build/envsetup.sh
lunch "$product-$variant"

targets=(
    surfaceflinger
    # Default-on app buffer-count policy lives in the app-side HWUI producer.
    # It is a shared library, not part of SystemUI/Launcher3 APK compilation.
    libhwui
    libhwc2on1adapter
    "hwcomposer.$RM_DEVICE_FAMILY"
    gralloc.redroid
    "$frame_client_target"
    # Product-copy files are not modules. Request their output paths
    # explicitly so even the focused display build refreshes the selector and
    # its pre-SurfaceFlinger init ordering. The system property file is also an
    # explicit output: otherwise a libhwui-only policy rebuild can leave the
    # prior product switches in a stale build.prop beside the new library.
    "$product_output/system/build.prop"
    "$product_output/vendor/bin/gpu_config.sh"
    "$product_output/vendor/etc/init/redroid.common.rc"
)
required=(
    "$product_output/system/bin/surfaceflinger"
    "$product_output/system/lib64/libhwui.so"
    "$product_output/vendor/lib64/libhwc2on1adapter.so"
    "$product_output/vendor/lib64/hw/hwcomposer.$RM_DEVICE_FAMILY.so"
    "$product_output/vendor/lib64/hw/gralloc.redroid.so"
    "$product_output/vendor/lib64/$frame_client_library"
    "$product_output/vendor/bin/gpu_config.sh"
    "$product_output/vendor/etc/init/redroid.common.rc"
)
if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    targets+=(
        libEGL_mesa_rm_preserved
        libgallium_dri_rm_preserved
        libglapi_rm_preserved
        libGLESv1_CM_mesa_rm_preserved
        libGLESv2_mesa_rm_preserved
        gralloc.ferrari_gbm
    )
    required+=(
        "$product_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so"
        "$product_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so"
        "$product_output/vendor/lib64/libglapi_rm_preserved.so"
        "$product_output/vendor/lib64/egl/libGLESv1_CM_mesa_rm_preserved.so"
        "$product_output/vendor/lib64/egl/libGLESv2_mesa_rm_preserved.so"
        "$product_output/vendor/lib64/hw/gralloc.ferrari_gbm.so"
    )
fi
case "$scope" in
    display)
        ;;
    integration)
        targets+=(
            "$product_output/system/etc/permissions/remarkable-host-control.xml"
            RemarkableAndroidCompanion
            EinkProvision
            InkLauncher
            AppStarters
            "$product_output/system/product/app/AppStarters/AppStarters.apk"
            EinkCenter
            EinkMetricsHud
            InkPad
            MarginNotes
            android.hardware.lights-service.ferrari
            android.hardware.power-service.ferrari
            android.hardware.usb.gadget@1.0-service.ferrari
            # The generic reDroid Health HAL normally wakes Android every ten
            # minutes on battery. Our patched build retains its polling and
            # uevents but uses a non-wakeup boottime timer because the host is
            # the sole suspend owner.
            android.hardware.health-service.example
            androidx.window.extensions
            androidx.window.sidecar
            android.system.suspend@1.0-service
            lmkd
            # The host bridge can briefly withdraw its Unix socket while it
            # re-proves the HCI lease. Rebuild the Ferrari vendor transport so
            # Android gets the bounded reconnect path instead of aborting the
            # Bluetooth process on that expected handoff gap.
            libbt-vendor
            # Bluetooth media is independent of the controller HAL: AudioFlinger
            # needs a libhardware output module, while the Bluetooth stack and
            # that module meet through the Android 13 AIDL provider/session pair.
            # The pinned reDroid base's audio service predates the external AIDL
            # provider loader, so rebuild and overlay the matching service too.
            android.hardware.audio.service
            audio.bluetooth.default
            android.hardware.bluetooth.audio-impl
            android.hardware.audio.common@5.0
            android.hardware.bluetooth.audio@2.0
            android.hardware.bluetooth.audio@2.1
            libbluetooth_audio_session
            libbluetooth_audio_session_aidl
            RemarkableEinkFrameworkOverlay
            RemarkableEinkSettingsProviderOverlay
            RemarkableEinkSystemUIOverlay
            RemarkableEinkLauncher3Overlay
            # The base Gallery package registers a BOOT_COMPLETED receiver
            # which synchronously probes the absent camera service. Our APK
            # keeps Gallery but disables that receiver for this camera-less
            # product, removing a deterministic 60-second first-boot ANR.
            Gallery2
            Settings
            services
            # services.jar is overlaid on the pinned reDroid framework. Build
            # the resource table beside it so the overlay gate can prove that
            # the compatibility patch reproduces the base ABI byte-for-byte.
            "$product_output/system/framework/framework-res.apk"
            # Product properties are emitted by their own build target. A
            # module-only build otherwise leaves the partition properties from
            # the last full image build. Keep both halves current: the system
            # model is MTP's user-visible device name, while vendor carries the
            # Ferrari hardware and broker properties.
            "$product_output/system/build.prop"
            "$product_output/vendor/build.prop"
            "$product_output/vendor/etc/bluetooth_audio_policy_configuration_7_0.xml"
            "$product_output/vendor/usr/idc/Elan_marker_input.idc"
            "$product_output/vendor/usr/idc/Elan_touch_input.idc"
            "$product_output/system/etc/permissions/privapp-permissions-com.remarkable.android.xml"
            # Ask for the pre-compiled code by path. A module name alone does
            # not pull its dexpreopt output in, so building modules never
            # refreshed these: the files sat here from whenever a full image
            # build last ran, older than the APKs beside them. Android checks
            # an odex against its APK and discards it on mismatch, so every
            # one of these apps was running from the APK with no compiled
            # code at all. Requesting each output path keeps the shipped APK,
            # ODEX and VDEX from different builds from being mixed.
            "$product_output/system/app/EinkProvision/oat/arm64/EinkProvision.odex"
            "$product_output/system/app/EinkProvision/oat/arm64/EinkProvision.vdex"
            "$product_output/system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.odex"
            "$product_output/system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.vdex"
            "$product_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.odex"
            "$product_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.vdex"
            "$product_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex"
            "$product_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex"
            "$product_output/system/priv-app/InkPad/oat/arm64/InkPad.odex"
            "$product_output/system/priv-app/InkPad/oat/arm64/InkPad.vdex"
            "$product_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex"
            "$product_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex"
            "$product_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.odex"
            "$product_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.vdex"
            # The two patched AOSP apps the overlay also carries. Request both
            # installed APK paths explicitly: naming the module (or only its
            # dexpreopt output) can rebuild intermediates without refreshing
            # the product-out APK, leaving a new odex beside a stale APK.
            "$product_output/system/system_ext/priv-app/SystemUI/SystemUI.apk"
            "$product_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.odex"
            "$product_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.vdex"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.odex"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.vdex"
            "$product_output/system/product/app/Gallery2/Gallery2.apk"
            # UsbBackend hides modes the host broker cannot implement. Keep
            # Settings precompiled just like every other APK in the overlay.
            "$product_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.odex"
            "$product_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex"
            "$product_output/system/system_ext/framework/androidx.window.extensions.jar"
            "$product_output/system/system_ext/framework/androidx.window.sidecar.jar"
            "$product_output/system/system_ext/etc/permissions/androidx.window.extensions.xml"
            "$product_output/system/system_ext/etc/permissions/androidx.window.sidecar.xml"
            # UsbDeviceManager owns the enumeration watchdog. services.jar and
            # its complete dexpreopt set must move together or Android rejects
            # the stale compiled image at boot.
            "$product_output/system/framework/services.jar"
            "$product_output/system/framework/oat/arm64/services.art"
            "$product_output/system/framework/oat/arm64/services.odex"
            "$product_output/system/framework/oat/arm64/services.vdex"
        )
        required+=(
            "$product_output/vendor/usr/idc/Elan_marker_input.idc"
            "$product_output/vendor/usr/idc/Elan_touch_input.idc"
            "$product_output/system/build.prop"
            "$product_output/vendor/build.prop"
            "$product_output/system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk"
            "$product_output/system/etc/permissions/privapp-permissions-com.remarkable.android.xml"
            # redroid builds without a product partition, so product-specific
            # modules install below system/product.
            "$product_output/system/app/EinkProvision/EinkProvision.apk"
            "$product_output/system/product/priv-app/InkLauncher/InkLauncher.apk"
            "$product_output/system/product/app/AppStarters/AppStarters.apk"
            "$product_output/system/system_ext/priv-app/Settings/Settings.apk"
            "$product_output/system/framework/framework-res.apk"
            "$product_output/system/framework/services.jar"
            "$product_output/system/framework/oat/arm64/services.art"
            "$product_output/system/framework/oat/arm64/services.odex"
            "$product_output/system/framework/oat/arm64/services.vdex"
            "$product_output/system/priv-app/EinkCenter/EinkCenter.apk"
            "$product_output/system/priv-app/EinkMetricsHud/EinkMetricsHud.apk"
            "$product_output/system/priv-app/InkPad/InkPad.apk"
            "$product_output/system/priv-app/MarginNotes/MarginNotes.apk"
            "$product_output/vendor/bin/hw/android.hardware.lights-service.ferrari"
            "$product_output/vendor/bin/hw/android.hardware.power-service.ferrari"
            "$product_output/vendor/etc/init/android.hardware.power-service.ferrari.rc"
            "$product_output/vendor/etc/vintf/manifest/android.hardware.power-service.ferrari.xml"
            "$product_output/vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari"
            "$product_output/vendor/lib64/android.hardware.usb.gadget@1.0.so"
            "$product_output/vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc"
            "$product_output/vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml"
            "$product_output/vendor/bin/hw/android.hardware.health-service.example"
            "$product_output/system/bin/hw/android.system.suspend@1.0-service"
            "$product_output/system/bin/lmkd"
            "$product_output/vendor/lib64/libbt-vendor.so"
            "$product_output/vendor/bin/hw/android.hardware.audio.service"
            "$product_output/vendor/etc/init/android.hardware.audio.service.rc"
            "$product_output/vendor/lib64/hw/audio.bluetooth.default.so"
            "$product_output/vendor/lib64/android.hardware.bluetooth.audio-impl.so"
            "$product_output/vendor/lib64/android.hardware.audio.common@5.0.so"
            "$product_output/vendor/lib64/android.hardware.bluetooth.audio@2.0.so"
            "$product_output/vendor/lib64/android.hardware.bluetooth.audio@2.1.so"
            "$product_output/vendor/lib64/libbluetooth_audio_session.so"
            "$product_output/vendor/lib64/libbluetooth_audio_session_aidl.so"
            "$product_output/vendor/etc/vintf/manifest/bluetooth_audio.xml"
            "$product_output/vendor/etc/bluetooth_audio_policy_configuration_7_0.xml"
            "$product_output/system/product/overlay/RemarkableEinkFrameworkOverlay.apk"
            "$product_output/system/product/overlay/RemarkableEinkSettingsProviderOverlay.apk"
            "$product_output/system/product/overlay/RemarkableEinkSystemUIOverlay.apk"
            "$product_output/system/product/overlay/RemarkableEinkLauncher3Overlay.apk"
            "$product_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.odex"
            "$product_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.vdex"
            "$product_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex"
            "$product_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex"
            "$product_output/system/priv-app/InkPad/oat/arm64/InkPad.odex"
            "$product_output/system/priv-app/InkPad/oat/arm64/InkPad.vdex"
            "$product_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex"
            "$product_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex"
            "$product_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.odex"
            "$product_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.vdex"
            "$product_output/system/system_ext/priv-app/SystemUI/SystemUI.apk"
            "$product_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.odex"
            "$product_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.vdex"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk"
            "$product_output/system/product/app/Gallery2/Gallery2.apk"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.odex"
            "$product_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.vdex"
            "$product_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.odex"
            "$product_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex"
            "$product_output/system/system_ext/framework/androidx.window.extensions.jar"
            "$product_output/system/system_ext/framework/androidx.window.sidecar.jar"
            "$product_output/system/system_ext/etc/permissions/androidx.window.extensions.xml"
            "$product_output/system/system_ext/etc/permissions/androidx.window.sidecar.xml"
        )
        ;;
    *)
        echo "Unknown RM_ANDROID_BUILD_SCOPE: $scope (expected display or integration)" >&2
        exit 2
        ;;
esac
m -j"$jobs" "${targets[@]}"

output="$product_output"
for artifact in "${required[@]}"; do
    [[ -f "$artifact" ]] || {
        echo "Module build omitted required artifact: $artifact" >&2
        exit 1
    }
done
echo "$RM_DEVICE_MARKETING_NAME Android $scope modules built at $output"
