#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
product="$RM_ANDROID_PRODUCT"
android_output="${RM_ANDROID_PRODUCT_OUT:-$workspace_root/$RM_ANDROID_ARTIFACT_DIR}"
build_root="${RM_RUNTIME_BUILD_DIR:-$workspace_root/$RM_ANDROID_RUNTIME_DIR}"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
output="$build_root/remarkable-android-overlay.squashfs"
base_rootfs="${RM_REDROID_ROOTFS:-$build_root/redroid-rootfs.squashfs}"
mkdir -p "$build_root"
temporary="$(mktemp -d "$build_root/.android-overlay.XXXXXX")"
stage="$temporary/root"
temporary_output="$temporary/remarkable-android-overlay.squashfs"
mkdir -p "$stage"
trap 'rm -rf "$temporary"' EXIT

for command in mksquashfs unsquashfs sha256sum git; do
  command -v "$command" >/dev/null 2>&1 || {
    echo "Missing Android overlay build command: $command" >&2
    exit 1
  }
done

# The repository carries the editable splash artwork, not a generated ZIP.
# Rebuild it for every overlay so a stale local package cannot survive a
# source change.
"$workspace_root/scripts/build-splash-assets.sh"

[[ -f "$base_rootfs" && -f "$base_rootfs.sha256" ]] || {
  echo "Build the pinned reDroid root filesystem before its device overlay." >&2
  exit 1
}
read -r base_rootfs_sha base_rootfs_name base_rootfs_extra < "$base_rootfs.sha256"
[[ -z "${base_rootfs_extra:-}" && "$base_rootfs_name" == "$(basename "$base_rootfs")" &&
   "$base_rootfs_sha" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$base_rootfs" | cut -d' ' -f1)" == "$base_rootfs_sha" ]] || {
  echo "Pinned reDroid root filesystem checksum is invalid." >&2
  exit 1
}
unsquashfs -ll "$base_rootfs" | grep -E \
  '/vendor/lib64/hw/gralloc\.redroid\.so$' >/dev/null || {
  echo 'Pinned reDroid root filesystem does not provide gralloc.redroid.' >&2
  exit 1
}
unsquashfs -ll "$base_rootfs" | grep -E \
  '/vendor/lib64/hw/gralloc\.gbm\.so$' >/dev/null || {
  echo 'Pinned reDroid root filesystem does not provide the delegated GBM allocator.' >&2
  exit 1
}

copy_required() {
  local source="$1" destination="$2" mode="${3:-0644}"
  [[ -f "$source" ]] || { echo "Missing Android build artifact: $source" >&2; exit 1; }
  install -D -m "$mode" "$source" "$stage/$destination"
}

hwcomposer_name="hwcomposer.$RM_DEVICE_FAMILY.so"
copy_required "$android_output/vendor/lib64/hw/$hwcomposer_name" \
  "vendor/lib64/hw/$hwcomposer_name" 0755
# SurfaceFlinger must forward BufferQueue's accumulated client-target damage;
# the matching HWC2-on-HWC1 adapter below carries it into the target HWC 1.5.
copy_required "$android_output/system/bin/surfaceflinger" \
  system/bin/surfaceflinger 0755
# The old base allocator leaves memfds resizable. Current WebView rejects
# those descriptors; ship the size-sealing backport in focused overlays too.
copy_required "$android_output/system/lib64/libcutils.so" \
  system/lib64/libcutils.so 0644
# Media-backed APK opening lives in Downloads UI, not the provider APK.
copy_required "$android_output/system/priv-app/DownloadProviderUi/DownloadProviderUi.apk" \
  system/priv-app/DownloadProviderUi/DownloadProviderUi.apk 0644
# Some applications explicitly request EGL_BUFFER_PRESERVED and incrementally
# repaint native-window tiles. Install the rebuilt exact-version Mesa EGL
# loader as the normal vendor module; it GPU-blits the latest complete image
# into a rotated BufferQueue slot before returning from eglSwapBuffers. The
# base's coherent Gallium/etnaviv, GLES, GBM, gralloc, and system framework
# libraries stay untouched.
if [[ "$RM_DEVICE_FAMILY" == ferrari ]]; then
  copy_required "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so" \
    vendor/lib64/egl/libEGL_mesa.so.1.0.0 0755
  ln -s libEGL_mesa.so.1.0.0 "$stage/vendor/lib64/egl/libEGL_mesa.so.1"
  ln -s libEGL_mesa.so.1.0.0 "$stage/vendor/lib64/egl/libEGL_mesa.so"
# The matching Gallium/etnaviv driver from the same Meson run. The base's
# per-driver names (etnaviv_dri.so and friends) are symlinks to this filename,
# so replacing it re-points them all at the pair that belongs together.
  copy_required "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so" \
    vendor/lib64/dri/libgallium_dri.so 0644
# libglapi and the GLES client libraries complete the set. The megadriver
# resolves its _glapi symbols against libglapi at dlopen and the GLES
# libraries dispatch through the same one, so shipping only the loader and
# the driver leaves the driver unable to load: Mesa reports "Failed to open
# any DRM device", eglInitialize fails and SurfaceFlinger aborts during boot.
  copy_required "$android_output/vendor/lib64/libglapi_rm_preserved.so" \
    vendor/lib64/libglapi.so.0 0644
  copy_required "$android_output/vendor/lib64/egl/libGLESv1_CM_mesa_rm_preserved.so" \
    vendor/lib64/egl/libGLESv1_CM_mesa.so 0644
  copy_required "$android_output/vendor/lib64/egl/libGLESv2_mesa_rm_preserved.so" \
    vendor/lib64/egl/libGLESv2_mesa.so 0644
# Hardware mode uses a narrow wrapper around the pinned base's GBM allocator.
# It changes only native SurfaceFlinger targets to cacheable linear etnaviv GEM
# objects and delegates every other operation to gralloc.gbm.so. Software mode
# still selects the untouched pinned gralloc.redroid module.
  copy_required "$android_output/vendor/lib64/hw/gralloc.ferrari_gbm.so" \
    vendor/lib64/hw/gralloc.ferrari_gbm.so 0755
fi
copy_required "$android_output/vendor/lib64/libhwc2on1adapter.so" \
  vendor/lib64/libhwc2on1adapter.so 0755
# Native Wi-Fi. The host hands the radio's phy into the container's network
# namespace; in the guest, wificond and this nl80211 wpa_supplicant (AIDL
# service) drive it. The base image's IWifi HAL is the inert fallback build,
# so its service is shadowed with a disabled stub and its vintf fragment with
# an empty manifest - with the vendor HAL undeclared, WifiNative manages the
# interface directly, which is the intended path for a plain STA radio.
copy_required "$android_output/vendor/bin/hw/wpa_supplicant" \
  vendor/bin/hw/wpa_supplicant 0755
copy_required "$android_output/vendor/lib64/libkeystore-wifi-hidl.so" \
  vendor/lib64/libkeystore-wifi-hidl.so 0755
copy_required "$android_output/vendor/lib64/libkeystore-engine-wifi-hidl.so" \
  vendor/lib64/libkeystore-engine-wifi-hidl.so 0755
copy_required "$android_output/vendor/lib64/android.system.wifi.keystore@1.0.so" \
  vendor/lib64/android.system.wifi.keystore@1.0.so 0755
copy_required "$android_output/vendor/lib64/android.system.keystore2-V1-ndk.so" \
  vendor/lib64/android.system.keystore2-V1-ndk.so 0755
copy_required "$android_output/vendor/lib64/android.hardware.security.keymint-V1-ndk.so" \
  vendor/lib64/android.hardware.security.keymint-V1-ndk.so 0755
copy_required "$android_output/vendor/bin/wpa_cli" \
  vendor/bin/wpa_cli 0755
copy_required "$android_output/vendor/etc/init/android.hardware.wifi.supplicant-service.rc" \
  vendor/etc/init/android.hardware.wifi.supplicant-service.rc
copy_required "$android_output/vendor/etc/vintf/manifest/android.hardware.wifi.supplicant.xml" \
  vendor/etc/vintf/manifest/android.hardware.wifi.supplicant.xml
# Native Bluetooth. The target's NXP controller is driven by the host
# kernel's btnxpuart; net/bluetooth refuses sockets outside the initial
# network namespace, so a host bridge forwards its HCI user channel and
# libbt-vendor.so hands that descriptor to the stock HAL. The base image ships
# only the rootcanal simulator, whose service and vintf declaration are
# shadowed out here so the real HAL is the one that registers.
copy_required "$android_output/vendor/lib64/libbt-vendor.so" \
  vendor/lib64/libbt-vendor.so 0755
copy_required "$android_output/vendor/bin/hw/android.hardware.bluetooth@1.1-service" \
  vendor/bin/hw/android.hardware.bluetooth@1.1-service 0755
copy_required "$android_output/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl.so" \
  vendor/lib64/hw/android.hardware.bluetooth@1.0-impl.so 0755
copy_required "$android_output/vendor/etc/init/android.hardware.bluetooth@1.1-service.rc" \
  vendor/etc/init/android.hardware.bluetooth@1.1-service.rc
# Pairing uses the HCI HAL above, but media playback additionally needs the
# software A2DP module, AIDL provider, and their shared session state.  These
# files must move together: AudioPolicy cannot open the module without the
# provider, and the Bluetooth stack disables its audio HAL when no provider is
# registered.  Overlay the matching audio service as well: the pinned base
# binary predates the external AIDL-provider loader and silently ignores the
# implementation library.
copy_required "$android_output/vendor/bin/hw/android.hardware.audio.service" \
  vendor/bin/hw/android.hardware.audio.service 0755
copy_required "$android_output/vendor/etc/init/android.hardware.audio.service.rc" \
  vendor/etc/init/android.hardware.audio.service.rc
copy_required "$android_output/vendor/lib64/hw/audio.bluetooth.default.so" \
  vendor/lib64/hw/audio.bluetooth.default.so
copy_required "$android_output/vendor/lib64/android.hardware.bluetooth.audio-impl.so" \
  vendor/lib64/android.hardware.bluetooth.audio-impl.so
copy_required "$android_output/vendor/lib64/android.hardware.audio.common@5.0.so" \
  vendor/lib64/android.hardware.audio.common@5.0.so
copy_required "$android_output/vendor/lib64/android.hardware.bluetooth.audio@2.0.so" \
  vendor/lib64/android.hardware.bluetooth.audio@2.0.so
copy_required "$android_output/vendor/lib64/android.hardware.bluetooth.audio@2.1.so" \
  vendor/lib64/android.hardware.bluetooth.audio@2.1.so
copy_required "$android_output/vendor/lib64/libbluetooth_audio_session.so" \
  vendor/lib64/libbluetooth_audio_session.so
copy_required "$android_output/vendor/lib64/libbluetooth_audio_session_aidl.so" \
  vendor/lib64/libbluetooth_audio_session_aidl.so
copy_required "$android_output/vendor/etc/vintf/manifest/bluetooth_audio.xml" \
  vendor/etc/vintf/manifest/bluetooth_audio.xml
copy_required "$android_output/vendor/etc/audio_policy_configuration.xml" \
  vendor/etc/audio_policy_configuration.xml
copy_required "$android_output/vendor/etc/bluetooth_audio_policy_configuration_7_0.xml" \
  vendor/etc/bluetooth_audio_policy_configuration_7_0.xml
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/bluetooth/android.hardware.bluetooth@1.1-service.sim.disabled.rc" \
  "$stage/vendor/etc/init/android.hardware.bluetooth@1.1-service.sim.rc"
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/wifi/init.ferrari.wifi.rc" \
  "$stage/vendor/etc/init/init.ferrari.wifi.rc"
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/wifi/wpa_supplicant.conf" \
  "$stage/vendor/etc/wifi/wpa_supplicant.conf"
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/wifi/android.hardware.wifi@1.0-service.disabled.rc" \
  "$stage/vendor/etc/init/android.hardware.wifi@1.0-service.rc"
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/wifi/android.hardware.wifi@1.0-service.empty.xml" \
  "$stage/vendor/etc/vintf/manifest/android.hardware.wifi@1.0-service.xml" 
grep -aF '/dev/remarkable/frame.sock' \
  "$android_output/vendor/lib64/hw/$hwcomposer_name" >/dev/null || {
  echo "$RM_DEVICE_MARKETING_NAME HWC was built with the wrong frame socket path." >&2
  exit 1
}
if grep -aF '/mnt/vendor/remarkable/frame.sock' \
    "$android_output/vendor/lib64/hw/$hwcomposer_name" >/dev/null; then
  echo "$RM_DEVICE_MARKETING_NAME HWC still contains the obsolete first-stage socket path." >&2
  exit 1
fi
frame_client_library=libremarkable_frame_client.so
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
  frame_client_library=libremarkable_frame_client_chiappa.so
fi
copy_required "$android_output/vendor/lib64/$frame_client_library" \
  "vendor/lib64/$frame_client_library" 0755
copy_required "$android_output/system/lib64/libhwui.so" \
  system/lib64/libhwui.so 0755
copy_required "$android_output/vendor/usr/idc/Elan_marker_input.idc" \
  vendor/usr/idc/Elan_marker_input.idc
copy_required "$android_output/vendor/usr/idc/Elan_touch_input.idc" \
  vendor/usr/idc/Elan_touch_input.idc
copy_required "$android_output/system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk" \
  system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk
copy_required "$android_output/system/etc/permissions/privapp-permissions-com.remarkable.android.xml" \
  system/etc/permissions/privapp-permissions-com.remarkable.android.xml

# E-ink-first UI layer: the monochrome/motion-free overlays, the
# paged home screen, and the product overlay configuration that enables the
# overlays immutably (docs/EINK_UI.md).
copy_required "$android_output/system/app/EinkProvision/EinkProvision.apk" \
  system/app/EinkProvision/EinkProvision.apk
copy_required "$android_output/system/product/priv-app/InkLauncher/InkLauncher.apk" \
  system/product/priv-app/InkLauncher/InkLauncher.apk
copy_required "$android_output/system/product/app/AppStarters/AppStarters.apk" \
  system/product/app/AppStarters/AppStarters.apk
copy_required "$android_output/system/product/app/Gallery2/Gallery2.apk" \
  system/product/app/Gallery2/Gallery2.apk
copy_required "$android_output/system/priv-app/EinkCenter/EinkCenter.apk" \
  system/priv-app/EinkCenter/EinkCenter.apk
# E-Ink Metrics: full dashboard plus opt-in compact live HUD.
copy_required "$android_output/system/priv-app/EinkMetricsHud/EinkMetricsHud.apk" \
  system/priv-app/EinkMetricsHud/EinkMetricsHud.apk
# InkPad and Margin Notes: editable vector pages with explicit predictive-ink
# frame commits. Margin Notes keeps one filesystem subdirectory per app.
copy_required "$android_output/system/priv-app/InkPad/InkPad.apk" \
  system/priv-app/InkPad/InkPad.apk
copy_required "$android_output/system/priv-app/MarginNotes/MarginNotes.apk" \
  system/priv-app/MarginNotes/MarginNotes.apk
copy_required "$android_output/system/etc/permissions/privapp-permissions-com.remarkable.eink.center.xml" \
  system/etc/permissions/privapp-permissions-com.remarkable.eink.center.xml
copy_required "$android_output/system/etc/permissions/remarkable-host-control.xml" \
  system/etc/permissions/remarkable-host-control.xml
# Frontlight HAL (docs/BRIGHTNESS.md): binary, init service, and VINTF
# fragment on the vendor partition, which shadows the pinned base image's.
copy_required "$android_output/vendor/bin/hw/android.hardware.lights-service.ferrari" \
  vendor/bin/hw/android.hardware.lights-service.ferrari 0755
copy_required "$android_output/vendor/etc/init/android.hardware.lights-service.ferrari.rc" \
  vendor/etc/init/android.hardware.lights-service.ferrari.rc
copy_required "$android_output/vendor/etc/vintf/manifest/android.hardware.light-service.ferrari.xml" \
  vendor/etc/vintf/manifest/android.hardware.light-service.ferrari.xml
# Functional power HAL: forwards bounded framework hints to the host's
# thermal-aware cpufreq controller instead of retaining reDroid's no-op HAL.
copy_required "$android_output/vendor/bin/hw/android.hardware.power-service.ferrari" \
  vendor/bin/hw/android.hardware.power-service.ferrari 0755
copy_required "$android_output/vendor/etc/init/android.hardware.power-service.ferrari.rc" \
  vendor/etc/init/android.hardware.power-service.ferrari.rc
copy_required "$android_output/vendor/etc/vintf/manifest/android.hardware.power-service.ferrari.xml" \
  vendor/etc/vintf/manifest/android.hardware.power-service.ferrari.xml
# USB gadget HAL: lets the framework's File-transfer switch reach the host
# broker; the guest never touches the real gadget (docs/USB.md).
copy_required "$android_output/vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari" \
  vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari 0755
# The HAL runs in the vendor linker namespace. The pinned base carries only
# the system variant of this HIDL interface, which is not visible here; ship
# the matching vendor variant beside the service or init crash-loops it.
copy_required "$android_output/vendor/lib64/android.hardware.usb.gadget@1.0.so" \
  vendor/lib64/android.hardware.usb.gadget@1.0.so 0755
copy_required "$android_output/vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc" \
  vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc
copy_required "$android_output/vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml" \
  vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml
# Replace the reDroid example Health HAL with the matching build whose boottime
# poll expires after a real resume but is not itself a host wakeup source, and
# whose charge-terminated state is stable instead of repainting the battery
# glyph as gauge current crosses zero.
copy_required "$android_output/vendor/bin/hw/android.hardware.health-service.example" \
  vendor/bin/hw/android.hardware.health-service.example 0755
# SystemSuspend publishes Android's aggregate suspend-blocker count to sleepd.
# Shipping the binary in the overlay replaces the unchanged redroid base copy.
copy_required "$android_output/system/bin/hw/android.system.suspend@1.0-service" \
  system/bin/hw/android.system.suspend@1.0-service 0755
# Rebuilt lmkd carrying the container cgroup memsw guard (docs/PERFORMANCE.md):
# stock lmkd reads host-global memory/PSI and cannot see the guest's own 2 GiB
# memsw cgroup cap, so it kills the foreground far too late. Native binary with no
# resource-ID coupling to the base framework, so unlike services.jar it is safe to
# ship over the pinned reDroid base.
copy_required "$android_output/system/bin/lmkd" \
  system/bin/lmkd 0755
# reDroid's selector must move with the host's curated render-node policy. The
# matching init file deliberately leaves ro.opengles.version unset until this
# script has selected etnaviv or an explicitly configured software mode.
copy_required "$android_output/vendor/bin/gpu_config.sh" \
  vendor/bin/gpu_config.sh 0755
copy_required "$android_output/vendor/etc/init/redroid.common.rc" \
  vendor/etc/init/redroid.common.rc
# SystemUI is shipped from our own build, not taken from the reDroid base, for
# one reason: ScrimState hardcodes Color.BLACK for the scrim that doubles as the
# notification/quick-settings surface, so no runtime resource overlay can make
# the shade paper-coloured (see the frameworks/base patch of the same name).
# Everything else about it is stock AOSP at the pinned tag.
copy_required "$android_output/system/system_ext/priv-app/SystemUI/SystemUI.apk" \
  system/system_ext/priv-app/SystemUI/SystemUI.apk
# UsbDeviceManager and Settings are the guest half of host-brokered MTP.  A
# previous overlay crash-looped because one newer bool shifted every following
# framework resource ID in services.jar.  The compatibility patch removes that
# sole delta; refuse to ship the framework code unless its independently built
# resource table is byte-identical to the pinned base.
built_framework_res="$android_output/system/framework/framework-res.apk"
[[ -f "$built_framework_res" ]] || {
  echo 'Missing framework-res compatibility witness.' >&2
  exit 1
}
base_framework_res_sha="$(unsquashfs -cat "$base_rootfs" \
  system/framework/framework-res.apk | sha256sum | cut -d' ' -f1)"
built_framework_res_sha="$(sha256sum "$built_framework_res" | cut -d' ' -f1)"
[[ "$built_framework_res_sha" == "$base_framework_res_sha" ]] || {
  echo 'Refusing incompatible services.jar: framework-res differs from pinned base.' >&2
  exit 1
}
copy_required "$android_output/system/framework/services.jar" \
  system/framework/services.jar
copy_required "$android_output/system/framework/oat/arm64/services.art" \
  system/framework/oat/arm64/services.art
copy_required "$android_output/system/framework/oat/arm64/services.odex" \
  system/framework/oat/arm64/services.odex
copy_required "$android_output/system/framework/oat/arm64/services.vdex" \
  system/framework/oat/arm64/services.vdex
copy_required "$android_output/system/system_ext/priv-app/Settings/Settings.apk" \
  system/system_ext/priv-app/Settings/Settings.apk
copy_required "$android_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.odex" \
  system/system_ext/priv-app/Settings/oat/arm64/Settings.odex
copy_required "$android_output/system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex" \
  system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex
copy_required "$android_output/system/system_ext/framework/androidx.window.extensions.jar" \
  system/system_ext/framework/androidx.window.extensions.jar
copy_required "$android_output/system/system_ext/framework/androidx.window.sidecar.jar" \
  system/system_ext/framework/androidx.window.sidecar.jar
copy_required "$android_output/system/system_ext/etc/permissions/androidx.window.extensions.xml" \
  system/system_ext/etc/permissions/androidx.window.extensions.xml
copy_required "$android_output/system/system_ext/etc/permissions/androidx.window.sidecar.xml" \
  system/system_ext/etc/permissions/androidx.window.sidecar.xml
"$workspace_root/scripts/preopt-usb-framework-against-base.sh" --check "$android_output"

# Pre-compiled code for the apps this overlay ships. Without it Android has to
# run dex2oat over every one of them on first boot - SystemUI alone is 34 MB -
# and on a 2 GiB device that storm drives the kernel into continuous memory
# reclaim: boot crawls, the display service blocks for ten seconds at a time,
# and the resulting ANRs take the UI down with them. The build already emits
# these next to each APK; they only ever needed shipping.
copy_required "$android_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.odex" \
  system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.odex
copy_required "$android_output/system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.vdex" \
  system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.vdex
copy_required "$android_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.odex" \
  system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.odex
copy_required "$android_output/system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.vdex" \
  system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.vdex
copy_required "$android_output/system/app/EinkProvision/oat/arm64/EinkProvision.odex" \
  system/app/EinkProvision/oat/arm64/EinkProvision.odex
copy_required "$android_output/system/app/EinkProvision/oat/arm64/EinkProvision.vdex" \
  system/app/EinkProvision/oat/arm64/EinkProvision.vdex
copy_required "$android_output/system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.odex" \
  system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.odex
copy_required "$android_output/system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.vdex" \
  system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.vdex
copy_required "$android_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.odex" \
  system/priv-app/EinkCenter/oat/arm64/EinkCenter.odex
copy_required "$android_output/system/priv-app/EinkCenter/oat/arm64/EinkCenter.vdex" \
  system/priv-app/EinkCenter/oat/arm64/EinkCenter.vdex
copy_required "$android_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex" \
  system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex
copy_required "$android_output/system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex" \
  system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex
copy_required "$android_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.odex" \
  system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.odex
copy_required "$android_output/system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.vdex" \
  system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.vdex
copy_required "$android_output/system/product/app/Gallery2/oat/arm64/Gallery2.odex" \
  system/product/app/Gallery2/oat/arm64/Gallery2.odex
copy_required "$android_output/system/product/app/Gallery2/oat/arm64/Gallery2.vdex" \
  system/product/app/Gallery2/oat/arm64/Gallery2.vdex
copy_required "$android_output/system/priv-app/InkPad/oat/arm64/InkPad.odex" \
  system/priv-app/InkPad/oat/arm64/InkPad.odex
copy_required "$android_output/system/priv-app/InkPad/oat/arm64/InkPad.vdex" \
  system/priv-app/InkPad/oat/arm64/InkPad.vdex
copy_required "$android_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex" \
  system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex
copy_required "$android_output/system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex" \
  system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex
# Patched Launcher3: its taskbar is this device's navigation bar and carries
# the panel and annotation controls beside back, home and recents.
copy_required "$android_output/system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk" \
  system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk
for overlay_package in RemarkableEinkFrameworkOverlay \
                       RemarkableEinkSettingsProviderOverlay \
                       RemarkableEinkSystemUIOverlay \
                       RemarkableEinkLauncher3Overlay; do
  copy_required "$android_output/system/product/overlay/$overlay_package.apk" \
    "system/product/overlay/$overlay_package.apk"
done
# Keep the authored archive as a release/source asset, but production disables
# Android's bootanimation process below. The host display daemon paints this
# same image once and holds it until the exact Home-readiness handshake; the
# duplicate guest surface was invisible and needlessly expensive on Chiappa's
# CPU renderer.
boot_animation="$workspace_root/android/vendor/remarkable/$RM_DEVICE_FAMILY/bootanimation/bootanimation.zip"
[[ -f "$boot_animation" && -f "$boot_animation.sha256" ]] || {
  echo 'Android boot splash is missing; run make splash-assets.' >&2
  exit 1
}
read -r boot_animation_sha boot_animation_name boot_animation_extra \
  < "$boot_animation.sha256"
[[ -z "${boot_animation_extra:-}" &&
   "$boot_animation_name" == "$(basename "$boot_animation")" &&
   "$boot_animation_sha" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$boot_animation" | cut -d' ' -f1)" == "$boot_animation_sha" ]] || {
  echo 'Android boot splash checksum is invalid; run make splash-assets.' >&2
  exit 1
}
install -D -m 0644 \
  "$boot_animation" \
  "$stage/system/product/media/bootanimation.zip"
# Neuters AOSP's extra_free_kbytes.sh. It adds to whatever watermark it finds
# rather than setting one, and because Android's init remounts /proc the write
# reaches the host kernel, which never resets between container restarts - so
# the value ratcheted up until the device spent its time reclaiming memory it
# was not short of. The host sets this watermark itself in runtime-prepare.
install -D -m 0755 \
  "$workspace_root/android/vendor/remarkable/ferrari/init/extra_free_kbytes.sh" \
  "$stage/system/bin/extra_free_kbytes.sh"
# State the production policy from init, before SurfaceFlinger reads it. This
# also repairs an older overlay which explicitly enabled the redundant guest
# animation without rewriting the pinned build.prop or its metadata.
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/bootanimation/init.ferrari.boot.rc" \
  "$stage/vendor/etc/init/init.ferrari.boot.rc"

# The enable/immutability configuration is authored source, not a build
# product, so module-scope rebuilds and full product builds stage the same
# file.
install -D -m 0644 \
  "$workspace_root/android/vendor/remarkable/ferrari/overlay/product-config/config.xml" \
  "$stage/system/product/overlay/config/config.xml"

# Keep every property from the pinned runtime image, then add only the
# hardware-specific values that cause Android to load the target composer.
# Replacing this file with a locally generated one would mix fingerprints and
# other build metadata from two different Android builds.
mkdir -p "$stage/vendor"
unsquashfs -cat "$base_rootfs" vendor/build.prop > "$stage/vendor/build.prop"

# Every partition's build.prop repeats the product identity as
# ro.product.<partition>.model, and the pinned runtime spells that
# redroid13_arm64_only. Read-only properties keep the first value init reads,
# so appending an override cannot change them - the line has to be rewritten
# in place, in each file that defines one. Only the model is touched: the
# fingerprint, build id and the name/device identifiers stay exactly as the
# pinned runtime shipped them, because apps and dexopt key off those.
rewrite_partition_model() {
  local prop_path="$1" staged="$stage/$1"

  unsquashfs -cat "$base_rootfs" "$prop_path" > "$staged" 2>/dev/null || return 0
  grep -q '^ro\.product\.[a-z_]*\.model=' "$staged" || {
    rm -f "$staged"
    return 0
  }
  sed -i \
    -e "s|^\(ro\.product\.[a-z_]*\.model=\).*|\1$RM_ANDROID_DEVICE_NAME|" \
    -e "s|^\(ro\.product\.[a-z_]*\.brand=\).*|\1$RM_ANDROID_DEVICE_VENDOR|" \
    -e "s|^\(ro\.product\.[a-z_]*\.manufacturer=\).*|\1$RM_ANDROID_DEVICE_VENDOR|" \
    "$staged"
}
for prop_path in system/build.prop \
                 system/product/etc/build.prop \
                 system/system_dlkm/etc/build.prop \
                 system/system_ext/etc/build.prop \
                 vendor/odm/etc/build.prop \
                 vendor/odm_dlkm/etc/build.prop \
                 vendor/vendor_dlkm/etc/build.prop; do
  mkdir -p "$stage/$(dirname "$prop_path")"
  rewrite_partition_model "$prop_path"
done
# These framework/app switches must live in the system property namespace so
# HWUI app processes, SystemUI, and Launcher3 can all read them under SELinux.
# The deploy overlay starts from the pinned base build.prop rather than the
# locally built system image, so stage the product values explicitly here.
for property in \
  "ro.remarkable.device_family=$RM_DEVICE_FAMILY" \
  'ro.remarkable.hwui_double_buffer_default=true' \
  'ro.remarkable.hwui_double_buffer_apps=com.amazon.kindle' \
  'ro.remarkable.hwui_triple_buffer_apps=com.android.systemui,com.android.launcher3,com.android.inputmethod.latin,com.google.android.inputmethod.latin,com.remarkable.inklauncher,com.remarkable.eink.center,com.remarkable.marginnotes,com.remarkable.inkpad,com.remarkable.android' \
  'ro.remarkable.hwui_gpu_cache_foreground_mb=64' \
  'ro.remarkable.hwui_gpu_cache_background_mb=16' \
  'ro.remarkable.task_snapshot_cache_entries=3' \
  'ro.remarkable.minimal_wallpaper=true' \
  'ro.remarkable.launcher3_taskbar_only=true'; do
  key="${property%%=*}"
  sed -i "/^${key//./\\.}=/d" "$stage/system/build.prop"
  printf '%s\n' "$property" >> "$stage/system/build.prop"
done
sed -i \
  -e "s|^\(ro\.product\.[a-z_]*\.model=\).*|\1$RM_ANDROID_DEVICE_NAME|" \
  -e "s|^\(ro\.product\.[a-z_]*\.brand=\).*|\1$RM_ANDROID_DEVICE_VENDOR|" \
  -e "s|^\(ro\.product\.[a-z_]*\.manufacturer=\).*|\1$RM_ANDROID_DEVICE_VENDOR|" \
  "$stage/vendor/build.prop"
for property in ro.product.model \
                ro.hardware.hwcomposer ro.hardware.gralloc ro.hardware.egl \
                ro.vendor.remarkable.usb_broker \
                ro.bt.bdaddr_path \
                bluetooth.profile.hid.host.enabled \
                bluetooth.profile.gatt.enabled \
                bluetooth.profile.a2dp.source.enabled \
                bluetooth.profile.avrcp.target.enabled \
                ro.bluetooth.a2dp_offload.supported \
                persist.bluetooth.a2dp_offload.disabled \
                ro.hardware.vulkan ro.opengles.version ro.sf.lcd_density \
                ro.surface_flinger.default_composition_pixel_format \
                ro.surface_flinger.max_frame_buffer_acquired_buffers \
                ro.surface_flinger.supports_background_blur \
                ro.surface_flinger.set_touch_timer_ms \
                ro.surface_flinger.set_idle_timer_ms \
                persist.sys.autorotation; do
  if grep -q "^${property}=" "$stage/vendor/build.prop"; then
    echo "Pinned runtime already defines $property; review before overriding it." >&2
    exit 1
  fi
done
if grep -q '^dalvik.vm.dex2oat64.enabled=' "$stage/vendor/build.prop"; then
  grep -qx 'dalvik.vm.dex2oat64.enabled=true' "$stage/vendor/build.prop" || {
    echo 'Pinned runtime has an incompatible dalvik.vm.dex2oat64.enabled value.' >&2
    exit 1
  }
  append_dex2oat_property=0
else
  append_dex2oat_property=1
fi
if grep -q '^ro.config.low_ram=' "$stage/vendor/build.prop"; then
  echo 'Pinned runtime already defines ro.config.low_ram; review before overriding it.' >&2
  exit 1
fi
# ro.hardware.egl/gralloc/vulkan and ro.opengles.version intentionally do not
# appear here. redroid.common.rc runs the shipped gpu_config.sh before the
# graphics services: a validated etnaviv render node selects Mesa/GBM/GLES 2.
# An empty curated directory selects ANGLE/redroid/GLES 3.2 only for an
# explicitly configured diagnostic software boot; the shipped host hardware
# gate refuses to start runc with that directory empty.
# Baking a ro.* graphics choice into build.prop would make that runtime choice
# impossible because read-only properties cannot be changed later.
built_vendor_prop="$android_output/vendor/build.prop"
[[ -f "$built_vendor_prop" ]] || {
  echo "Missing Android build artifact: $built_vendor_prop" >&2
  exit 1
}
composition_pixel_format="$(sed -n \
  's/^ro\.surface_flinger\.default_composition_pixel_format=//p' \
  "$built_vendor_prop")"
[[ "$(grep -c '^ro\.surface_flinger\.default_composition_pixel_format=' \
     "$built_vendor_prop")" -eq 1 ]] || {
  echo 'Built vendor build.prop must define one composition pixel format.' >&2
  exit 1
}
case "$composition_pixel_format" in
  4|5) ;;
  *)
    echo "Unsupported built composition pixel format: $composition_pixel_format" >&2
    exit 1
    ;;
esac
printf '\n# %s runtime properties\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n' \
  "$RM_DEVICE_MARKETING_NAME" \
  "ro.product.model=$RM_ANDROID_DEVICE_NAME" \
  "ro.hardware.hwcomposer=$RM_DEVICE_FAMILY" \
  'ro.vendor.remarkable.usb_broker=true' \
  'ro.bt.bdaddr_path=/dev/remarkable/bt-bdaddr' \
  'bluetooth.profile.hid.host.enabled=true' \
  'bluetooth.profile.gatt.enabled=true' \
  'bluetooth.profile.a2dp.source.enabled=true' \
  'bluetooth.profile.avrcp.target.enabled=true' \
  'ro.bluetooth.a2dp_offload.supported=false' \
  'persist.bluetooth.a2dp_offload.disabled=true' \
  "ro.sf.lcd_density=$RM_ANDROID_DPI" \
  "ro.surface_flinger.default_composition_pixel_format=$composition_pixel_format" \
  'ro.surface_flinger.max_frame_buffer_acquired_buffers=2' \
  'ro.surface_flinger.supports_background_blur=0' \
  'ro.surface_flinger.set_touch_timer_ms=500' \
  'ro.surface_flinger.set_idle_timer_ms=500' \
  'persist.sys.autorotation=0' >> "$stage/vendor/build.prop"
# Low-memory killer tuning for the 2 GiB target. Select the largest process
# instead of only the oom_score_adj tie-break (so a ballooning foreground app
# like a comic reader is what gets trimmed, not a small helper), and keep the
# PSI monitors. lmkd is separately taught to read the container's cgroup memsw
# limit, because its stock free-memory/PSI view is the host's, not the cgroup's,
# and the cgroup cap is the real ceiling (see the lmkd cgroup-awareness patch).
# The guard samples at most ten times per second, enters at 90%, recovers at
# 85%, attempts at most one kill per second, and exponentially backs off when
# no eligible background process remains. This keeps pressure handling from
# becoming the CPU/log/socket storm it is meant to prevent.
printf '%s\n%s\n%s\n%s\n%s\n%s\n%s\n' \
  'ro.lmk.kill_heaviest_task=true' \
  'ro.lmk.use_psi=true' \
  'ro.lmk.cgroup_memsw_kill_percentage=90' \
  'ro.lmk.cgroup_memsw_recovery_percentage=85' \
  'ro.lmk.cgroup_memsw_kill_interval_ms=1000' \
  'ro.lmk.cgroup_memsw_kill_backoff_max_ms=8000' \
  'ro.lmk.cgroup_memsw_sample_interval_ms=100' >> "$stage/vendor/build.prop"
# Performance profile (docs/PERFORMANCE.md): enable the low_ram device
# profile and retighten the base image's desktop-class dalvik heap values to
# the phone-class profile. These keys already exist in the base file, so
# replace them in place (a duplicate append is fragile) and append low_ram.
declare -A perf_heap=(
  [dalvik.vm.heapstartsize]=8m
  [dalvik.vm.heapgrowthlimit]=192m
  [dalvik.vm.heapsize]=512m
  [dalvik.vm.heaptargetutilization]=0.75
  [dalvik.vm.heapminfree]=512k
  [dalvik.vm.heapmaxfree]=8m
)
for key in "${!perf_heap[@]}"; do
  value="${perf_heap[$key]}"
  if grep -q "^${key}=" "$stage/vendor/build.prop"; then
    sed -i "s|^${key}=.*|${key}=${value}|" "$stage/vendor/build.prop"
  else
    printf '%s=%s\n' "$key" "$value" >> "$stage/vendor/build.prop"
  fi
done
printf '# %s performance profile\n%s\n' "$RM_DEVICE_MARKETING_NAME" \
  'ro.config.low_ram=true' >> "$stage/vendor/build.prop"
# ActivityManager and InputDispatcher multiply their "not responding" deadlines
# by this value (config/targets/<target>.env explains each choice).
[[ "$RM_ANDROID_HW_TIMEOUT_MULTIPLIER" =~ ^([1-9]|10)$ ]] || {
  echo 'Unsupported hardware timeout multiplier in the target configuration.' >&2
  exit 1
}
if grep -q '^ro.hw_timeout_multiplier=' "$stage/vendor/build.prop"; then
  echo 'Pinned runtime already defines ro.hw_timeout_multiplier; review before overriding it.' >&2
  exit 1
fi
printf 'ro.hw_timeout_multiplier=%s\n' "$RM_ANDROID_HW_TIMEOUT_MULTIPLIER" \
  >> "$stage/vendor/build.prop"
if (( append_dex2oat_property )); then
  printf '%s\n' 'dalvik.vm.dex2oat64.enabled=true' >> "$stage/vendor/build.prop"
fi

manifest_revision="unknown"
if [[ -f "$pinned_manifest" ]]; then
  manifest_revision="$(sha256sum "$pinned_manifest" | cut -d' ' -f1)"
fi
printf 'android=%s\naosp_tag=%s\nproduct=%s\nvariant=%s\nresolution=%sx%s\ndpi=%s\npinned_manifest_sha256=%s\nbase_rootfs_sha256=%s\n' \
  "$RM_ANDROID_VERSION" "$RM_ANDROID_AOSP_TAG" "$product" "$RM_ANDROID_VARIANT" \
  "$RM_ANDROID_WIDTH" "$RM_ANDROID_HEIGHT" "$RM_ANDROID_DPI" \
  "$manifest_revision" "$base_rootfs_sha" > "$stage/.remarkable-android-build"

mksquashfs "$stage" "$temporary_output" -noappend -comp zstd -all-root \
  -all-time 0 -mkfs-time 0 -no-progress
mv -f "$temporary_output" "$output"
(
  cd "$build_root"
  sha256sum "$(basename "$output")" > "$(basename "$output").sha256"
)
echo "Prepared $RM_DEVICE_MARKETING_NAME Android integration overlay: $output"
