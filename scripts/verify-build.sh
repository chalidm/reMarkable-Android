#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
[[ "$RM_ANDROID_GPU_MODE" == hardware || "$RM_ANDROID_GPU_MODE" == software ]] || {
    echo 'INVALID  RM_ANDROID_GPU_MODE must be hardware or software' >&2
    exit 1
}
[[ "$RM_ANDROID_DEVICE_NAME" == 'reMarkable Android' ]] || {
    echo 'INVALID  the user-visible Android device name changed unexpectedly' >&2
    exit 1
}
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
android_output="$workspace_root/$RM_ANDROID_ARTIFACT_DIR"
kernel_output="$workspace_root/$RM_KERNEL_ARTIFACT_DIR"
target_output="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"
runtime_output="$workspace_root/$RM_ANDROID_RUNTIME_DIR"
payload_output="$workspace_root/$RM_ANDROID_PAYLOAD_DIR"
stock_writer_manifest="$workspace_root/$RM_STOCK_BOOT_WRITER_MANIFEST"
third_party_manifest="$workspace_root/$RM_STOCK_THIRD_PARTY_MANIFEST"
patch_root="$workspace_root/sources/redroid-patches/$RM_ANDROID_PATCH_TAG"
patch_state="$aosp_root/.repo/remarkable-android/redroid-patches"

require_file() {
    [[ -f "$1" ]] || { echo "MISSING  $1" >&2; exit 1; }
}

verify_sidecar() {
    local artifact="$1" sidecar="$1.sha256" expected listed extra actual
    require_file "$artifact"
    require_file "$sidecar"
    read -r expected listed extra < "$sidecar"
    [[ -z "${extra:-}" && "$listed" == "$(basename "$artifact")" &&
       "$expected" =~ ^[0-9a-f]{64}$ ]] || {
        echo "INVALID  malformed checksum sidecar: $sidecar" >&2
        exit 1
    }
    actual="$(sha256sum "$artifact" | cut -d' ' -f1)"
    [[ "$actual" == "$expected" ]] || {
        echo "INVALID  checksum mismatch: $artifact" >&2
        exit 1
    }
}

verify_aarch64() {
    require_file "$1"
    readelf -h "$1" | grep -q 'Machine:.*AArch64' || {
        echo "INVALID  target artifact is not AArch64: $1" >&2
        exit 1
    }
}

echo 'Verifying pinned and transactionally patched Android sources...'
require_file "$patch_state/complete"
"$workspace_root/scripts/apply-local-android-patches.sh" --check
# The searched text is the literal self-relative expression in the build
# script, not this verifier's workspace path.
# shellcheck disable=SC2016
grep -Fq '"$workspace_root/scripts/apply-local-android-patches.sh"' \
    "$workspace_root/scripts/build-android-modules.sh" || {
    echo 'INVALID  focused Android build does not apply the pinned local patch set' >&2
    exit 1
}
# AppLoad remains an optional second stock-side switch entry. The direct main
# menu item is verified separately below and must work without AppLoad.
switch_app_root="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/appload/switch-to-android"
require_file "$switch_app_root/manifest.json"
require_file "$switch_app_root/resources.rcc"
require_file "$switch_app_root/backend/entry"
grep -Fq '"loadsBackend": true' "$switch_app_root/manifest.json" || {
    echo 'INVALID  switch-to-android frontend no longer loads its backend' >&2
    exit 1
}
grep -Fq 'session-switching.jpg' \
    "$workspace_root/xovi/appload-apps/switch-to-android/ui/switch.qml" || {
    echo 'INVALID  switch-to-android frontend does not show the switching artwork' >&2
    exit 1
}
computed_patch_hash="$({
    cd "$patch_root"
    find . -type f -name '*.patch' -print0 | sort -z | xargs -0 sha256sum
} | sha256sum | cut -d' ' -f1)"
[[ "$(tr -d '\n' < "$patch_state/complete")" == "$computed_patch_hash" ]] || {
    echo 'INVALID  completed reDroid patch state does not match the pinned patch set' >&2
    exit 1
}
while IFS=$'\t' read -r project _before after; do
    [[ -n "$project" && -n "$after" ]] || continue
    [[ "$(git -C "$aosp_root/$project" rev-parse HEAD)" == "$after" ]] || {
        echo "INVALID  patched Android project moved: $project" >&2
        exit 1
    }
done < "$patch_state/progress.tsv"
python3 - "$pinned_manifest" "$aosp_root" <<'PY'
import pathlib
import subprocess
import sys
import xml.etree.ElementTree as ET

manifest = ET.parse(sys.argv[1]).getroot()
root = pathlib.Path(sys.argv[2])
state = root / ".repo/remarkable-android/redroid-patches/progress.tsv"
patched = {line.split("\t")[0]: line.rstrip().split("\t")[-1]
           for line in state.read_text().splitlines() if line.strip()}
checked = 0
for project in manifest.findall("project"):
    path = project.get("path") or project.get("name")
    revision = project.get("revision", "")
    if len(revision) != 40:
        raise SystemExit(f"manifest project is not pinned to a commit: {path}")
    checkout = root / path
    if not checkout.is_dir():
        raise SystemExit(f"missing AOSP project: {path}")
    head = subprocess.check_output(
        ["git", "-C", str(checkout), "rev-parse", "HEAD"], text=True).strip()
    # Patched projects intentionally advance beyond the pristine manifest.
    if head != revision and patched.get(path) != head:
        raise SystemExit(f"AOSP project revision mismatch: {path}")
    dirty = subprocess.check_output(
        ["git", "-C", str(checkout), "status", "--porcelain", "--untracked-files=no"],
        text=True).splitlines()
    if path == "device/redroid":
        allowed = [
            " M AndroidProducts.mk",
            " M redroid.mk",
            " M redroid_arm64_only.mk",
            " M redroid_arm64_only/BoardConfig.mk",
        ]
    elif path == "hardware/interfaces":
        allowed = [
            " M graphics/composer/2.1/utils/hwc2on1adapter/HWC2On1Adapter.cpp",
            " M graphics/composer/2.1/utils/hwc2on1adapter/include/hwc2on1adapter/HWC2On1Adapter.h",
            " M health/aidl/default/main.cpp",
            " M health/utils/libhealthloop/HealthLoop.cpp",
        ]
    elif path == "frameworks/native":
        # SurfaceFlinger owns the authoritative accumulated damage for each
        # rotating client target. Preserve it through the HWC interface.
        allowed = [
            " M services/surfaceflinger/CompositionEngine/include/compositionengine/Output.h",
            " M services/surfaceflinger/CompositionEngine/include/compositionengine/impl/Output.h",
            " M services/surfaceflinger/CompositionEngine/include/compositionengine/impl/OutputCompositionState.h",
            " M services/surfaceflinger/CompositionEngine/include/compositionengine/mock/NativeWindow.h",
            " M services/surfaceflinger/CompositionEngine/mock/NativeWindow.cpp",
            " M services/surfaceflinger/CompositionEngine/src/Output.cpp",
            " M services/surfaceflinger/CompositionEngine/src/OutputCompositionState.cpp",
            " M services/surfaceflinger/CompositionEngine/src/RenderSurface.cpp",
            " M services/surfaceflinger/CompositionEngine/tests/MockHWComposer.h",
            " M services/surfaceflinger/CompositionEngine/tests/OutputTest.cpp",
            " M services/surfaceflinger/CompositionEngine/tests/RenderSurfaceTest.cpp",
            " M services/surfaceflinger/DisplayHardware/FramebufferSurface.cpp",
            " M services/surfaceflinger/DisplayHardware/HWC2.cpp",
            " M services/surfaceflinger/DisplayHardware/HWC2.h",
            " M services/surfaceflinger/DisplayHardware/HWComposer.cpp",
            " M services/surfaceflinger/DisplayHardware/HWComposer.h",
            " M services/surfaceflinger/DisplayHardware/VirtualDisplaySurface.cpp",
            " M services/surfaceflinger/fuzzer/surfaceflinger_displayhardware_fuzzer.cpp",
        ]
    elif path == "system/hardware/interfaces":
        # SystemSuspend cannot suspend from redroid's private /sys. This patch
        # publishes the aggregate blocker counter to the fail-closed host
        # coordinator and parks the guest autosuspend writer.
        allowed = [
            " M suspend/1.0/default/SystemSuspend.cpp",
            " M suspend/1.0/default/SystemSuspend.h",
        ]
    elif path == "vendor/redroid":
        allowed = [" M gpu_config.sh",
                   " M gralloc/framebuffer.cpp",
                   " M gralloc/gralloc.cpp", " M gralloc/gralloc_priv.h",
                   " M redroid.common.rc"]
    elif path == "packages/apps/Launcher3":
        # launcher3-taskbar-eink-buttons.patch: the taskbar is this device's
        # navigation bar, so the e-ink buttons and the width the hotseat is
        # centred in both live here.
        allowed = [
            " M quickstep/AndroidManifest.xml",
            " M quickstep/res/layout/overview_actions_container.xml",
            " M quickstep/res/layout/taskbar.xml",
            " M quickstep/res/layout/transient_taskbar.xml",
            " M quickstep/res/values/colors.xml",
            " M quickstep/src/com/android/launcher3/taskbar/NavbarButtonsViewController.java",
            # Opaque taskbar window: the precondition for keeping the strip on
            # the panel instead of recompositing it with every frame.
            " M quickstep/src/com/android/launcher3/taskbar/TaskbarActivityContext.java",
            " M quickstep/src/com/android/launcher3/taskbar/TaskbarBackgroundRenderer.kt",
            " M quickstep/src/com/android/launcher3/taskbar/TaskbarView.java",
            # Keep Quickstep's Recents/taskbar services but omit the launcher
            # model and all-apps callbacks that InkLauncher never consumes.
            " M quickstep/src/com/android/launcher3/taskbar/TaskbarViewController.java",
            " M quickstep/src/com/android/quickstep/TouchInteractionService.java",
            " M quickstep/src/com/android/quickstep/views/OverviewActionsView.java",
            " M quickstep/src/com/android/quickstep/views/RecentsView.java",
            " M res/values/config.xml",
            " M src/com/android/launcher3/DeviceProfile.java",
        ]
    elif path == "packages/providers/DownloadProvider":
        # The shared-media UID fix is checked byte-for-byte by the authored
        # patch audit above; its newly added test files are audited there too.
        allowed = [" M src/com/android/providers/downloads/OpenHelper.java"]
    elif path == "packages/apps/Gallery2":
        # A camera-less tablet must not run Gallery's boot receiver, whose
        # Camera.getNumberOfCameras() call waits for a service that cannot
        # exist and delays first-boot provisioning by a full minute.
        allowed = [" M AndroidManifest.xml"]
    elif path == "frameworks/base":
        # frameworks-base-scrim-surface-tint.patch: the shade scrim colour is
        # a Java constant, so the paper-coloured quick-settings surface needs
        # a patched SystemUI (shipped by the overlay) rather than an RRO.
        allowed = [
            " M core/res/res/values/config.xml",
            " M core/res/res/values/symbols.xml",
            # Bound Skia's process-local GPU resource cache and shrink it
            # immediately when the process becomes UI-hidden.
            " M libs/hwui/renderthread/CacheManager.cpp",
            # Selected third-party apps use two HWUI producer slots; every
            # non-allowlisted process retains the AOSP triple-buffer path.
            " M libs/hwui/renderthread/CanvasContext.cpp",
            " M packages/SystemUI/AndroidManifest.xml",
            # The collapsed bar has a measured, device-scalable inner wrapper
            # so its enlarged contents cannot overflow the panel edges.
            " M packages/SystemUI/res/layout/status_bar.xml",
            # The opaque bar tone is paper, not AOSP's black.
            " M packages/SystemUI/res/values/colors.xml",
            " M packages/SystemUI/res/values/config.xml",
            " M packages/SystemUI/res/values/dimens.xml",
            # BatteryService broadcasts voltage and charge-counter changes,
            # but the compact icon only depends on level and plugged state.
            # Suppress identical drawable invalidations on the e-ink panel.
            " M packages/SystemUI/src/com/android/systemui/battery/BatteryMeterViewController.java",
            # The navigation window itself is opaque paper so app-provided
            # translucent/gray bar colors cannot bleed through it.
            " M packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBar.java",
            # Phone-style navigation bars load the E-Ink Center's stateful
            # vector icons from another package. They are ordinary drawables,
            # not SystemUI's private KeyButtonDrawable, and must retain normal
            # ImageView semantics instead of crashing on an unchecked cast.
            " M packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarInflaterView.java",
            # Since ID-less custom keys are outside the stock dispatchers, the
            # transitions path explicitly gives them the navbar tint. All keys
            # are fixed to full ink and low-profile alpha fades are suppressed.
            " M packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarTransitions.java",
            " M packages/SystemUI/src/com/android/systemui/navigationbar/buttons/KeyButtonView.java",
            # Android 13's combined Internet dialog adds no value on this
            # Wi-Fi-only tablet. Keep the direct Wi-Fi toggle, and migrate the
            # persisted tile spec for existing userdata.
            " M packages/SystemUI/src/com/android/systemui/qs/QSTileHost.java",
            # frameworks-base-qs-tile-ink.patch: the quick-settings label and
            # icon colours are resolved in code from theme attributes that
            # SystemUI's dynamic-colour overlay republishes at runtime, so an
            # RRO cannot hold them; they are pinned to ink here instead.
            " M packages/SystemUI/src/com/android/systemui/qs/tileimpl/QSIconViewImpl.java",
            " M packages/SystemUI/src/com/android/systemui/qs/tileimpl/QSTileViewImpl.kt",
            " M packages/SystemUI/src/com/android/systemui/qs/tiles/InternetTile.java",
            # The Paper Pro shade keeps its stock gesture recognizers, but
            # commits only endpoint frames in the normal unlocked state.
            " M packages/SystemUI/src/com/android/systemui/shade/NotificationPanelViewController.java",
            " M packages/SystemUI/src/com/android/systemui/shade/QuickSettingsController.java",
            # Paper cards are clamped at the final SystemUI view layer so
            # app-supplied RemoteViews and palette tints cannot reintroduce
            # grey backgrounds or low-contrast copy.
            " M packages/SystemUI/src/com/android/systemui/statusbar/notification/row/NotificationBackgroundView.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/notification/row/wrapper/NotificationViewWrapper.java",
            # Opaque status bar: held opaque so the composer can keep it on the
            # panel instead of recompositing it with every frame.
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/LightBarController.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/PhoneStatusBarTransitions.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/PhoneStatusBarView.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/ScrimController.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/ScrimState.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/phone/StatusBarSignalPolicy.java",
            " M packages/SystemUI/src/com/android/systemui/statusbar/window/StatusBarWindowController.java",
            # Preserve WallpaperManager's live-service contract with a
            # one-pixel Paper Pro engine instead of full-screen buffers.
            " M packages/SystemUI/src/com/android/systemui/wallpapers/ImageWallpaper.java",
            " M packages/SystemUI/tests/src/com/android/systemui/battery/BatteryMeterViewControllerTest.java",
            " M packages/SystemUI/tests/src/com/android/systemui/qs/QSTileHostTest.java",
            " M packages/SystemUI/tests/src/com/android/systemui/shade/NotificationPanelViewControllerTest.java",
            " M packages/SystemUI/tests/src/com/android/systemui/shade/QuickSettingsControllerTest.java",
            " M packages/SystemUI/tests/src/com/android/systemui/statusbar/notification/row/wrapper/NotificationViewWrapperTest.java",
            " M packages/SystemUI/tests/src/com/android/systemui/statusbar/phone/LightBarControllerTest.java",
            # The privileged provisioner is allowed to select the cached-app
            # ceiling. Drop its Binder identity before ActivityManager reads
            # DeviceConfig through the system-server context.
            " M services/core/java/com/android/server/am/ActivityManagerService.java",
            # OomAdjuster runs under AMS/process locks. Its lmkd priority and
            # removal packets must be coalesced onto the kill thread so a
            # wedged seqpacket can never freeze system_server while holding
            # those locks.
            " M services/core/java/com/android/server/am/LmkdConnection.java",
            " M services/core/java/com/android/server/am/ProcessList.java",
            # The registered Move standby-boundary patch publishes the
            # framework sleep edge before display power is turned off.
            " M services/core/java/com/android/server/power/Notifier.java",
            # Keep services.jar resource IDs aligned with the pinned reDroid
            # framework-res. The omitted bool is the sole resource-table delta
            # between the pinned base and this AOSP tag.
            " M services/core/java/com/android/server/wm/DisplayRotation.java",
            # ActivityEmbedding is an in-task layout mechanism. Permit only
            # organizer-created embedded fragments to retain bounded
            # multi-window mode on the low-RAM profile; legacy system
            # split-screen/freeform stays disabled.
            " M services/core/java/com/android/server/wm/TaskFragment.java",
            # Keep at most three live task snapshots, ordered by real LRU.
            " M services/core/java/com/android/server/wm/TaskSnapshotCache.java",
            # frameworks-base-usb-broker-watchdog.patch: the guest's synthetic
            # state file cannot emit an enumeration uevent, so it is watched
            # through the writable /dev/remarkable bind. A new path cannot be
            # created under the read-only /sys.
            " M services/java/com/android/server/SystemServer.java",
            " M services/tests/wmtests/src/com/android/server/wm/TaskFragmentTest.java",
            " M services/tests/wmtests/src/com/android/server/wm/TaskSnapshotCacheTest.java",
            " M services/usb/java/com/android/server/usb/UsbDeviceManager.java",
            " M services/usb/java/com/android/server/usb/UsbService.java",
        ]
    elif path == "packages/apps/Settings":
        allowed = [
            " M AndroidManifest.xml",
            " M src/com/android/settings/connecteddevice/usb/UsbBackend.java",
            " M src/com/android/settings/connecteddevice/usb/UsbDetailsDataRoleController.java",
            " M src/com/android/settings/connecteddevice/usb/UsbDetailsFunctionsController.java",
            " M src/com/android/settings/connecteddevice/usb/UsbDetailsPowerRoleController.java",
            " M tests/robotests/src/com/android/settings/connecteddevice/usb/UsbBackendTest.java",
            " M tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsDataRoleControllerTest.java",
            " M tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsFunctionsControllerTest.java",
            " M tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsPowerRoleControllerTest.java",
        ]
    elif path == "build/make":
        allowed = [" M core/Makefile"]
    elif path == "build/soong":
        # Exact authored BPF path-remapping diff is checked above.
        allowed = [" M bpf/bpf.go", " M bpf/bpf_test.go"]
    elif path == "system/core":
        # The WebView memfd compatibility backport with its native regression
        # test, and the init property-service restriction with the removal of
        # its host-sysctl init actions, must remain exactly the registered
        # local patches.
        allowed = [
            " M init/property_service.cpp",
            " M libcutils/ashmem-dev.cpp",
            " M libcutils/ashmem_test.cpp",
            " M rootdir/init.rc",
        ]
    elif path == "system/memory/lmkd":
        # lmkd-cgroup-memsw-guard.patch: lmkd's meminfo and PSI are host-global,
        # so in this memory-capped container it kills the foreground far too late.
        # It now reads the container's own memsw cgroup usage/limit and trims the
        # heaviest background app before the cgroup cap is hit.
        allowed = [" M lmkd.cpp"]
    else:
        allowed = []
    if dirty != allowed:
        raise SystemExit(f"unexpected tracked AOSP source changes in {path}: {dirty}")
    checked += 1

redroid = root / "device/redroid"
base_product = subprocess.check_output(
    ["git", "-C", str(redroid), "show", "HEAD:redroid.mk"], text=True)
expected_product = (base_product.rstrip("\n") +
    "\n\n# Shared reMarkable Android integration.\n"
    "$(call inherit-product, vendor/remarkable/ferrari/ferrari.mk)\n")
if (redroid / "redroid.mk").read_text() != expected_product:
    raise SystemExit("device/redroid/redroid.mk differs from the exact reMarkable overlay")
print(f"OK       {checked} pinned AOSP projects")
PY
diff -qr --exclude=selected-target.mk \
    "$workspace_root/android/vendor/remarkable/ferrari" \
    "$aosp_root/vendor/remarkable/ferrari" >/dev/null || {
    echo 'INVALID  installed Ferrari Android source differs from the authored overlay' >&2
    exit 1
}
grep -Fq 'setprop debug.stagefright.ccodec 1' \
    "$workspace_root/android/patches/$RM_ANDROID_AOSP_TAG/vendor-redroid-etnaviv-auto.patch"
grep -Fq 'm installclean' "$workspace_root/scripts/build-android.sh" || {
    echo 'INVALID  full Android builds do not clear stale cross-product install files' >&2
    exit 1
}
grep -Fqx "PRODUCT_MODEL := $RM_ANDROID_DEVICE_NAME" \
    "$aosp_root/device/redroid/redroid_arm64_only.mk"
# MtpService exposes Build.MODEL as the portable-device model. Keep this
# causal link explicit so a future platform update cannot make the property
# override pass while Windows silently receives a different name source.
grep -Fq 'Build.MODEL, "1.0"' \
    "$aosp_root/packages/services/Mtp/src/com/android/mtp/MtpService.java"
if grep -Fq 'setprop debug.stagefright.ccodec 0' \
        "$aosp_root/vendor/redroid/redroid.common.rc"; then
    echo 'INVALID  reDroid still disables the only available media decoder stack' >&2
    exit 1
fi
marker_idc_source="$workspace_root/android/vendor/remarkable/ferrari/input/Elan_marker_input.idc"
grep -Eq '^touch\.deviceType[[:space:]]*=[[:space:]]*touchScreen[[:space:]]*$' \
    "$marker_idc_source" || {
    echo 'INVALID  authored marker IDC is not a direct touchscreen stylus' >&2
    exit 1
}
if grep -Eq '^touch\.deviceType[[:space:]]*=[[:space:]]*pointer[[:space:]]*$' \
    "$marker_idc_source"; then
    echo 'INVALID  authored marker IDC regressed to indirect pointer mode' >&2
    exit 1
fi

# Source pinning, transactional patch state, and the shared Android overlay are
# verified above for both products. The remaining artifact/runtime assertions
# are target-specific because Chiappa uses an AHAB container and no GPU.
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    exec "$workspace_root/scripts/verify-chiappa-build.sh"
fi
python3 "$workspace_root/scripts/host-payload-permissions.py" \
    --verify-archive "$workspace_root/$RM_ANDROID_PAYLOAD_DIR/remarkable-android-host-payload.tar"

echo 'Verifying the Paper Pro Android kernel and FIT...'
"$workspace_root/scripts/apply-kernel-patches.sh" --check
grep -Fq 'module_param_named(dmabuf_cache_sync' \
    "$workspace_root/$RM_KERNEL_SOURCE_DIR/drivers/gpu/drm/etnaviv/etnaviv_gem_prime.c"
grep -Fq '.begin_cpu_access = etnaviv_gem_prime_begin_cpu_access' \
    "$workspace_root/$RM_KERNEL_SOURCE_DIR/drivers/gpu/drm/etnaviv/etnaviv_gem_prime.c"
btnxpuart_source="$workspace_root/$RM_KERNEL_SOURCE_DIR/drivers/bluetooth/btnxpuart.c"
if grep -Fq 'HCI_QUIRK_NON_PERSISTENT_SETUP' "$btnxpuart_source"; then
    echo 'INVALID  btnxpuart still re-runs setup at every Android/BlueZ handoff' >&2
    exit 1
fi
if sed -n '/static int nxp_shutdown/,/^}/p' "$btnxpuart_source" |
        grep -Fq 'nxp_set_baudrate_cmd'; then
    echo 'INVALID  btnxpuart still resets UART baud when an HCI owner closes' >&2
    exit 1
fi
grep -Fq 'devm_reset_control_get_optional_exclusive' "$btnxpuart_source" || {
    echo 'INVALID  btnxpuart reset ownership does not guarantee removal-time assert' >&2
    exit 1
}
if grep -Fq 'devm_reset_control_get_optional_shared' "$btnxpuart_source"; then
    echo 'INVALID  btnxpuart still relies on non-guaranteed shared reset ownership' >&2
    exit 1
fi
[[ ! -e "$workspace_root/scripts/align-slot-bootloader.sh" ]] || {
    echo 'INVALID  the retired boot-area alignment script is still published' >&2
    exit 1
}
require_file "$kernel_output/fitImage"
require_file "$kernel_output/kernel.config"
(cd "$kernel_output" && sha256sum --quiet --strict -c SHA256SUMS)
"$workspace_root/scripts/check-kernel-config.sh" "$kernel_output/kernel.config"
fit_listing="$("$workspace_root/tools/host-bin/dumpimage" -l "$kernel_output/fitImage")"
grep -q 'Architecture: AArch64' <<< "$fit_listing"
fdtget_bin="$(find "$workspace_root/toolchains/ferrari-sdk" -type f -path '*/usr/bin/fdtget' \
    -perm -u+x -print -quit 2>/dev/null || true)"
[[ -n "$fdtget_bin" ]] || {
    echo 'MISSING  fdtget from the pinned Ferrari SDK' >&2
    exit 1
}
fit_nodes=(
    kernel-1
    fdt-freescale_ferrari-rev-c.dtb
    fdt-freescale_ferrari-rev-d.dtb
    fdt-freescale_ferrari-rev-e.dtb
    fdt-freescale_ferrari-rev-f.dtb
)
for fit_node in "${fit_nodes[@]}"; do
    "$fdtget_bin" -t x "$kernel_output/fitImage" "/images/$fit_node" \
        data-position >/dev/null || {
        echo "INVALID  FIT payload lacks an absolute data-position: $fit_node" >&2
        exit 1
    }
    if "$fdtget_bin" -t x "$kernel_output/fitImage" "/images/$fit_node" \
        data-offset >/dev/null 2>&1; then
        echo "INVALID  FIT payload uses a relative data-offset: $fit_node" >&2
        exit 1
    fi
done
[[ "$("$fdtget_bin" -t x "$kernel_output/fitImage" /images/kernel-1 \
    data-position)" == 3000 ]] || {
    echo 'INVALID  FIT kernel payload does not begin at vendor offset 0x3000' >&2
    exit 1
}
[[ "$(dd if="$kernel_output/fitImage" bs=1 skip=4096 count=8192 status=none | \
    tr -d '\000' | wc -c)" == 0 ]] || {
    echo 'INVALID  unsigned FIT HAB-reserved window is not zero-filled' >&2
    exit 1
}
readarray -t kernel_release_dirs < <(
    find "$kernel_output/modules/lib/modules" -mindepth 1 -maxdepth 1 -type d -printf '%f\n'
)
[[ "${#kernel_release_dirs[@]}" == 1 && "${kernel_release_dirs[0]}" =~ ^[A-Za-z0-9._+-]+$ ]] || {
    echo 'INVALID  kernel artifact does not contain exactly one module release' >&2
    exit 1
}
kernel_release="${kernel_release_dirs[0]}"
[[ "$kernel_release" == "$RM_ANDROID_KERNEL_RELEASE" ]] || {
    echo 'INVALID  target.env Android kernel release differs from the FIT/module tree' >&2
    exit 1
}
require_file "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/input/touchscreen/elants_spi.ko"
require_file "$kernel_output/modules/lib/modules/$kernel_release/kernel/net/netfilter/nfnetlink.ko"
require_file "$kernel_output/modules/lib/modules/$kernel_release/kernel/net/netfilter/nfnetlink_log.ko"
require_file "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/gpu/drm/etnaviv/etnaviv.ko"
require_file "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/gpu/drm/scheduler/gpu-sched.ko"
require_file "$kernel_output/modules/lib/modules/$kernel_release/extra/rm_sync_fence.ko"
for module_file in \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/input/touchscreen/elants_spi.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/bluetooth/btnxpuart.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/net/netfilter/nfnetlink.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/net/netfilter/nfnetlink_log.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/gpu/drm/etnaviv/etnaviv.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/kernel/drivers/gpu/drm/scheduler/gpu-sched.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/extra/rm_sync_fence.ko"; do
    [[ "$(modinfo -F sig_id "$module_file")" == PKCS#7 &&
       -n "$(modinfo -F signer "$module_file")" &&
       "$(modinfo -F vermagic "$module_file")" == "$kernel_release "* ]] || {
        echo "INVALID  kernel module is unsigned or release-mismatched: $module_file" >&2
        exit 1
    }
done
grep -aFq "Linux version $kernel_release" "$kernel_output/fitImage" || {
    echo 'INVALID  FIT kernel release differs from its module tree' >&2
    exit 1
}
for revision in c d e f; do
    grep -q "fdt-freescale_ferrari-rev-${revision}.dtb" <<< "$fit_listing"
    dtb="$kernel_output/ferrari-rev-${revision}.dtb"
    require_file "$dtb"
    [[ "$("$fdtget_bin" -t s "$dtb" /gpu@38000000 compatible)" == vivante,gc &&
       "$("$fdtget_bin" -t s "$dtb" /gpu@38000000 status)" == okay ]] || {
        echo 'INVALID  Ferrari DTB does not enable the etnaviv 3D node' >&2
        exit 1
    }
    [[ "$("$fdtget_bin" -t s "$dtb" /gpu@38008000 compatible)" == vivante,gc &&
       "$("$fdtget_bin" -t s "$dtb" /gpu@38008000 status)" == disabled ]] || {
        echo 'INVALID  Ferrari DTB enables the unsupported Vivante 2D node' >&2
        exit 1
    }
done

echo 'Verifying the ARM64 host bridge payload...'
for binary in rm-android-displayd rm-androidd rm-android-startup-gate \
              rm-android-home-unlock rm-inkd rm-frame-demo rm-android-btd \
              rm-android-powerd rm-android-sessiond \
              rm-android-sleepd rm-android-usbd rm-session-splash rm-slotctl \
              rm-sync-fence-test xtables-legacy-multi iptables; do
    verify_aarch64 "$target_output/usr/sbin/$binary"
done
verify_sidecar "$target_output/usr/sbin/rm-android-startup-gate"
verify_sidecar "$target_output/usr/sbin/rm-android-home-unlock"
for marker in 'startup gate: cannot secure ' \
              'startup gate: current Android Home is ready; input released'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-startup-gate" || {
        echo "INVALID  startup gate lacks current-boot input marker: $marker" >&2
        exit 1
    }
done
require_file "$target_output/usr/share/remarkable-android/android-starting.jpg"
cmp -s "$workspace_root/assets/splashes/remarkable-android-boot.jpg" \
    "$target_output/usr/share/remarkable-android/android-starting.jpg" || {
    echo 'INVALID  staged Android-starting image differs from its source' >&2
    exit 1
}
for marker in 'controller lease held' 'lease=process' \
              'settings put global bluetooth_on 1' \
              'invalid H4 packet type from guest' 'write(HCI packet)' \
              'recycling controller lease after' \
              '/usr/lib/remarkable-android/bluetooth-recover' \
              'cycling the combo radio' 'recovering-radio' \
              'allowing one immediate radio retry' \
              'failed post-recovery guest startup' \
              'clientless startup probe failed' \
              'startup-idle-probe-failed'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-btd" || {
        echo "INVALID  Bluetooth bridge lacks durable ownership marker: $marker" >&2
        exit 1
    }
done
bluetooth_recover="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/bluetooth-recover"
[[ -x "$bluetooth_recover" ]]
bash -n "$bluetooth_recover"
# The quoted marker is intentionally matched literally in the helper.
# shellcheck disable=SC2016
for marker in WIFI_3V3 30b50000.mmc '"$radio_modprobe" -r btnxpuart' \
              'try-restart rm-android-wifi-handoff.service' \
              'radio_wifi_ready' 'wlan0/phy80211'; do
    grep -Fq "$marker" "$bluetooth_recover" || {
        echo "INVALID  Bluetooth radio recovery helper lacks marker: $marker" >&2
        exit 1
    }
done
bluetooth_quiesce="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/bluetooth-quiesce"
[[ -x "$bluetooth_quiesce" ]]
bash -n "$bluetooth_quiesce"
grep -Fq 'svc bluetooth disable' "$bluetooth_quiesce"
grep -Fq 'wait-for-state:STATE_OFF' "$bluetooth_quiesce"
grep -Fq 'settings put global bluetooth_on 1' "$bluetooth_quiesce"
switching_art="$workspace_root/assets/splashes/remarkable-android-switching.jpg"
require_file "$switching_art"
require_file "$target_output/usr/share/remarkable-android/session-switching.jpg"
cmp -s "$switching_art" \
    "$target_output/usr/share/remarkable-android/session-switching.jpg" || {
    echo 'INVALID  staged session-switch artwork differs from its source' >&2
    exit 1
}
readelf -d "$target_output/usr/sbin/rm-session-splash" |
    grep 'Shared library: \[libjpeg\.so' >/dev/null || {
    echo 'INVALID  session splash is not linked to the target JPEG decoder' >&2
    exit 1
}
verify_sidecar "$target_output/usr/sbin/xtables-legacy-multi"
[[ "$(readlink "$target_output/usr/sbin/iptables")" == xtables-legacy-multi ]] || {
    echo 'INVALID  target iptables is not the pinned legacy multi-call binary' >&2
    exit 1
}
iptables_program_headers="$(readelf -l "$target_output/usr/sbin/xtables-legacy-multi")"
if grep -q 'Requesting program interpreter' <<< "$iptables_program_headers"; then
    echo 'INVALID  target iptables is not self-contained' >&2
    exit 1
fi
private_ip="$target_output/usr/lib/remarkable-android/bin/ip"
verify_aarch64 "$private_ip"
verify_sidecar "$private_ip"
[[ "$(basename "$private_ip")" == ip ]] || {
    echo 'INVALID  private iproute2 binary must retain argv[0] basename ip' >&2
    exit 1
}
readelf -d "$private_ip" | grep 'Shared library: \[libc.so.6\]' >/dev/null
for library in librmframeclient.so libquill.so; do
    verify_aarch64 "$target_output/usr/lib/$library"
done
verify_sidecar "$target_output/usr/lib/libquill.so"
grep -aFq '/run/remarkable-android/display-metrics.json' \
    "$target_output/usr/sbin/rm-android-displayd"
verify_sidecar "$target_output/usr/sbin/rm-android-displayd"
for marker in 'recentP95' 'inkProtocolVersion' 'fallbackWaitsArmed' \
              'canonical audit: repaired' \
              'foreground task transition suspended activity'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-displayd" || {
        echo "INVALID  display daemon lacks pen-latency telemetry: $marker" >&2
        exit 1
    }
done
for marker in 'color_full_gpu_ghost' \
              'ghost-bleach-now' 'ghost-bleach-then-color-full' \
              'RM_DISPLAYD_GPU_GHOST_CLEANUP' \
              'RM_DISPLAYD_GPU_FULL_BURST_QUIET_MS' \
              'RM_DISPLAYD_GPU_FULL_CLEAN_MIN_PERCENT' \
              'RM_DISPLAYD_GPU_FULL_IDLE_MAX_CHANGED_PIXELS' \
              'RM_DISPLAYD_GPU_FULL_LAUNCH_DEPOSIT_MS' \
              'RM_DISPLAYD_GPU_TRANSITION_DEPOSIT_MS' \
              'RM_DISPLAYD_GPU_TRANSITION_COMMIT_GUARD_MS' \
              'color #6 transition deposit armed' \
              'color #6 exact small partial' \
              'smallPartial' 'sceneGate' \
              'RM_DISPLAYD_SCAN_LANES' \
              'full-region-endpoint' \
              'settled Home refresh subsumed by startup clean' \
              'startup-gate: current-boot UI ready; input may release'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-displayd" || {
        echo "INVALID  target display daemon lacks Color clean renderer: $marker" >&2
        exit 1
    }
done
for marker in 'ink.frameCommit' 'power.boost' 'ink.penRefresh' 'ink.status' \
              '/run/remarkable-android/pen-refresh-active' \
              'com.remarkable.eink.center.action.SHOW_QUICK_MODE' \
              'short marker tap' 'long marker tap' \
              'penInputExclusive' 'exclusive marker grab acquired'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-inkd" || {
        echo "INVALID  ink daemon lacks sustained-latency path: $marker" >&2
        exit 1
    }
done
grep -Fq 'EVIOCGRAB' "$workspace_root/host/src/inkd.cpp" || {
    echo 'INVALID  pen refresh no longer suppresses the Android marker stream' >&2
    exit 1
}
verify_sidecar "$target_output/usr/sbin/rm-inkd"
grep -aFq 'pen refresh input' "$target_output/usr/sbin/rm-android-displayd" || {
    echo 'INVALID  display daemon lacks input-driven pen refresh' >&2
    exit 1
}
grep -aFq 'power.getPerformanceStatus' "$target_output/usr/sbin/rm-androidd"
grep -aFq 'session.switchToStock' "$target_output/usr/sbin/rm-androidd"
grep -aFq 'sleep.setScreen' "$target_output/usr/sbin/rm-androidd"
grep -aFq 'screenForwarded' "$target_output/usr/sbin/rm-androidd"
grep -aFq 'display.getMetrics' "$target_output/usr/sbin/rm-androidd"
grep -aFq 'system.homeSettled' "$target_output/usr/sbin/rm-androidd"
for standby_marker in 'standby.status' 'standby.getImage' 'standby.clearImage' \
        '/home/root/.local/share/remarkable-android/standby.raw'; do
    grep -aFq "$standby_marker" "$target_output/usr/sbin/rm-androidd" || {
        echo "INVALID  control broker lacks standby-image marker: $standby_marker" >&2
        exit 1
    }
done
grep -Fq -- '--standby-freeze /run/remarkable-android/standby-base-frozen' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq -- '--standby-freeze /run/remarkable-android/standby-base-frozen' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq -- '--standby-freeze /run/remarkable-android/standby-base-frozen' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
grep -aFq 'standby: presenting selected image' \
    "$target_output/usr/sbin/rm-android-displayd" || {
    echo 'INVALID  display daemon does not make a custom standby image authoritative' >&2
    exit 1
}
grep -aFq 'no submitted panel frame is available for the standby overlay' \
    "$target_output/usr/sbin/rm-android-displayd" || {
    echo 'INVALID  display daemon standby overlay is not panel-authoritative' >&2
    exit 1
}
grep -aFq '/run/remarkable-android/display-metrics.json' \
    "$target_output/usr/sbin/rm-androidd"
verify_sidecar "$target_output/usr/sbin/rm-androidd"
for marker in 'activity_generation=' 'cold_start=' 'activity_edge' \
              'component_generation=' 'component_edge' \
              'transition_generation=' 'transition_edge' 'reader_pages=' \
              'full-region-endpoint'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-androidd" || {
        echo "INVALID  control broker lacks lifecycle protocol marker: $marker" >&2
        exit 1
    }
done
for marker in 'rm-sleep-v1' 'deep-sleep-enabled' 'waiting-for-g2194' \
              'screen-heartbeat-stale' \
              'SW_LID + SW_PEN_INSERTED' 'pen removed' \
              'required sleep wake source did not enable' \
              'network-manager-sleep-failed' 'usb-connected' \
              'charger-wake-lock-repair-failed' 'unexpectedWakeLocks' \
              'standby marker grab acquired' 'markerInputSuppressed'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-sleepd" || {
        echo "INVALID  sleep coordinator lacks safety marker: $marker" >&2
        exit 1
    }
done
for marker in 'usb.setFunctions' 'lifeline-missing' 'no_disconnect=1' \
              'ffs-not-ready' 'configuration-mismatch' 'mtpPartial' \
              'usb-transaction' 'networkValidationPending' \
              'max77963-charger/online' 'ci_hdrc.0/state' 'androidState' \
              '0x4017' 'MSFT100' '5162001' \
              'select composite RNDIS IAD tuple' \
              'USB network traffic did not recover after enabling MTP'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-usbd" || {
        echo "INVALID  USB gadget broker lacks safety marker: $marker" >&2
        exit 1
    }
done
# The battery gauge node, pinned in both readers. "max77963_battery" never
# existed on this kernel; the gauge is the max1726x.
battery_reader=rm-androidd
grep -aFq '/sys/class/power_supply/max1726x_battery' \
    "$target_output/usr/sbin/$battery_reader" || {
    echo "INVALID  $battery_reader does not read the max1726x fuel gauge" >&2
    exit 1
}
if grep -aFq 'max77963_battery' "$target_output/usr/sbin/$battery_reader"; then
    echo "INVALID  $battery_reader still reads the non-existent max77963_battery node" >&2
    exit 1
fi
if grep -aEq 'session\.(get|set)Mode' "$target_output/usr/sbin/rm-androidd"; then
    echo 'INVALID  control broker still exposes a cold/warm selector API' >&2
    exit 1
fi
for marker in 'session.getXovi' 'session.setXovi' 'xovi-session-enabled'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-androidd" || {
        echo "INVALID  control broker lacks the XOVI preference API: $marker" >&2
        exit 1
    }
done
# Warm tier: the broker must freeze the guest rather than stop it, must verify
# FROZEN, and must keep a cold fallback (docs/SESSION_SWITCH.md).
for marker in 'freeze-guest' 'thaw-guest' 'FROZEN' \
              'disarm-android-usb' 'restore-android-usb'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-sessiond" || {
        echo "INVALID  session broker lacks the warm-tier marker: $marker" >&2
        exit 1
    }
done
grep -aFq '/run/remarkable-android-guest/usb-control.sock' \
    "$target_output/usr/sbin/rm-android-sessiond" || {
    echo 'INVALID  session broker does not order MTP disarm before stock handoff' >&2
    exit 1
}
for marker in '50-rm-session-xovi.conf' 'LD_PRELOAD=' \
              'rm-xovi-overlay-cleanup.service' 'riddle-takeover.service' \
              'appload-switch-to-android' '/home/root/xovi/exthome/appload' \
              '/usr/lib/remarkable-android/stock-menu/xovi.so' \
              'menu-bridge-ready' 'packaged Android return menu'; do
    grep -aFq "$marker" "$target_output/usr/sbin/rm-android-sessiond" || {
        echo "INVALID  session broker lacks the broker-owned XOVI lifecycle: $marker" >&2
        exit 1
    }
done
# The display daemon must own both halves of the handoff frame and must not
# depend on signal handlers the vendor Quill library overwrites: quill_init
# replaces them, and a stop would then end in SIGKILL.
grep -aFq 'displayd-transition' "$target_output/usr/sbin/rm-android-displayd"
grep -aFq '/run/rm-session/switching-frame' "$target_output/usr/sbin/rm-android-displayd"
readelf -d "$target_output/usr/sbin/rm-android-displayd" |
    grep -q 'Shared library: \[libjpeg' || {
    echo 'INVALID  display daemon cannot decode the handoff frame' >&2
    exit 1
}
grep -Fq 'signalfd' "$workspace_root/host/src/displayd.cpp"
if grep -Fq 'install_handler(SIGTERM' "$workspace_root/host/src/displayd.cpp"; then
    echo 'INVALID  display daemon still relies on a SIGTERM handler the vendor engine replaces' >&2
    exit 1
fi
grep -aFq '/run/rm-session' "$target_output/usr/sbin/rm-android-sessiond"
verify_sidecar "$target_output/usr/sbin/rm-slotctl"
strings "$target_output/usr/sbin/rm-slotctl" | grep -F 'ferrari:a->b' >/dev/null
if strings "$target_output/usr/sbin/rm-slotctl" | grep -F 'chiappa:a->b' >/dev/null; then
    echo 'INVALID  Paper Pro slot selector accepts the Move family token' >&2
    exit 1
fi
readelf -d "$target_output/usr/lib/libquill.so" | grep 'Shared library: \[libqsgepaper.so\]' >/dev/null
python3 - "$workspace_root" "$RM_DEVICE_SNAPSHOT_DIR" <<'PY'
import hashlib
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
sys.path.insert(0, str(root / "deployment"))
import rmdeploy

snapshot = root / sys.argv[2]
library = snapshot / "usr/lib/plugins/scenegraph/libqsgepaper.so"
actual = hashlib.sha256(library.read_bytes()).hexdigest()
if actual != rmdeploy.SUPPORTED_QUILL_SHA256:
    raise SystemExit("deployment Quill ABI pin differs from the captured library")
os_release = (snapshot / "rootfs/etc/os-release").read_text()
release_values = dict(line.split("=", 1) for line in os_release.splitlines() if "=" in line)
if release_values.get("IMG_VERSION", "").strip('"') != rmdeploy.SUPPORTED_OS_VERSION:
    raise SystemExit("deployment OS pin differs from the captured stock release")
kernel_version = (snapshot / "rootfs/proc/version").read_text()
if rmdeploy.SUPPORTED_STOCK_KERNEL not in kernel_version:
    raise SystemExit("deployment kernel pin differs from the captured stock kernel")
print(f"OK       deployment baseline matches the stock {rmdeploy.SUPPORTED_OS_VERSION} ABI snapshot")
PY

echo "Verifying the locally built Android $RM_ANDROID_VERSION product..."
boot_animation="$workspace_root/android/vendor/remarkable/ferrari/bootanimation/bootanimation.zip"
boot_policy="$workspace_root/android/vendor/remarkable/ferrari/bootanimation/init.ferrari.boot.rc"
verify_sidecar "$boot_animation"
grep -Fqx '    setprop debug.sf.nobootanimation 1' "$boot_policy" || {
    echo 'INVALID  Android still renders a redundant guest boot animation behind the host gate' >&2
    exit 1
}
python3 - "$workspace_root/assets/splashes/remarkable-android-boot.jpg" \
    "$switching_art" "$boot_animation" "$RM_ANDROID_WIDTH" "$RM_ANDROID_HEIGHT" <<'PY'
import pathlib
import struct
import sys
import zipfile

boot_source, switch_source, archive = map(pathlib.Path, sys.argv[1:4])
panel = (int(sys.argv[4]), int(sys.argv[5]))

def jpeg_geometry(path):
    data = path.read_bytes()
    if data[:2] != b"\xff\xd8":
        raise SystemExit(f"not a JPEG: {path}")
    offset = 2
    while offset + 4 <= len(data):
        if data[offset] != 0xff:
            offset += 1
            continue
        marker = data[offset + 1]
        offset += 2
        if marker in (0xd8, 0xd9) or 0xd0 <= marker <= 0xd7:
            continue
        length = int.from_bytes(data[offset:offset + 2], "big")
        if marker in range(0xc0, 0xc4):
            return (int.from_bytes(data[offset + 5:offset + 7], "big"),
                    int.from_bytes(data[offset + 3:offset + 5], "big"))
        offset += length
    raise SystemExit(f"JPEG geometry is missing: {path}")

for source in (boot_source, switch_source):
    width, height = jpeg_geometry(source)
    if not (0 < width <= 8192 and 0 < height <= 8192):
        raise SystemExit(f"splash geometry is outside the runtime decoder bounds: {source}")

with zipfile.ZipFile(archive) as bundle:
    if set(bundle.namelist()) != {"desc.txt", "part0/0000.png"}:
        raise SystemExit("boot splash archive has unexpected members")
    expected_desc = f"{panel[0]} {panel[1]} 1\np 1 0 part0\n".encode()
    if bundle.read("desc.txt") != expected_desc:
        raise SystemExit("boot splash descriptor is not the single-frame native layout")
    png = bundle.read("part0/0000.png")
    if png[:8] != b"\x89PNG\r\n\x1a\n" or len(png) < 24:
        raise SystemExit("boot splash frame is not PNG")
    width, height = struct.unpack(">II", png[16:24])
    if (width, height) != panel:
        raise SystemExit("boot splash PNG is not native panel geometry")
print("OK       native boot and switching splash assets")
PY
require_file "$android_output/SHA256SUMS"
(cd "$android_output" && sha256sum --quiet --strict -c SHA256SUMS)
require_file "$android_output/BUILD-METADATA"
grep -q "^android=$RM_ANDROID_VERSION$" "$android_output/BUILD-METADATA"
grep -q "^aosp_tag=$RM_ANDROID_AOSP_TAG$" "$android_output/BUILD-METADATA"
grep -q "^product=$RM_ANDROID_PRODUCT$" "$android_output/BUILD-METADATA"
grep -q "^variant=$RM_ANDROID_VARIANT$" "$android_output/BUILD-METADATA"
grep -q '^cpu_variant=cortex-a53$' "$android_output/BUILD-METADATA"
grep -q "^resolution=${RM_ANDROID_WIDTH}x${RM_ANDROID_HEIGHT}$" \
    "$android_output/BUILD-METADATA"
grep -q "^dpi=$RM_ANDROID_DPI$" "$android_output/BUILD-METADATA"
for artifact in system.img vendor.img; do
    require_file "$android_output/$artifact"
done
verify_aarch64 "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so"
verify_aarch64 "$android_output/system/bin/surfaceflinger"
verify_aarch64 "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so"
verify_aarch64 "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so"
verify_aarch64 "$android_output/vendor/lib64/libglapi_rm_preserved.so"
verify_aarch64 "$android_output/vendor/lib64/egl/libGLESv1_CM_mesa_rm_preserved.so"
verify_aarch64 "$android_output/vendor/lib64/egl/libGLESv2_mesa_rm_preserved.so"
verify_aarch64 "$android_output/vendor/lib64/hw/gralloc.ferrari_gbm.so"
verify_aarch64 "$android_output/vendor/lib64/hw/gralloc.redroid.so"
verify_aarch64 "$android_output/vendor/lib64/libhwc2on1adapter.so"
verify_aarch64 "$android_output/vendor/lib64/libremarkable_frame_client.so"
grep -aF 'rm-etna: eager submission auto-enabled' \
    "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so" >/dev/null
grep -Fq 'ETNA_BO_PENDING_WRITE_DEFERRED_RESOLVE' \
    "$aosp_root/$RM_ANDROID_MESA_SOURCE/src/gallium/drivers/etnaviv/etnaviv_context.c"
grep -Fq 'debug.rm.etna.auto_eager' \
    "$aosp_root/$RM_ANDROID_MESA_SOURCE/src/gallium/drivers/etnaviv/etnaviv_context.c"
# Keep the GC600 tile-status class selector available as a diagnostic. Live
# A/B testing falsified the original sampled-TS workaround, so the upstream
# behaviour (all class bits enabled) remains the default.
grep -Fq 'etna_surface_ts_allowed' \
    "$aosp_root/$RM_ANDROID_MESA_SOURCE/src/gallium/drivers/etnaviv/etnaviv_surface.c"
grep -aF 'debug.rm.etna.ts_classes' \
    "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so" >/dev/null
grep -aF 'BO reuse cache limit: 16 MiB' \
    "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so" >/dev/null || {
    echo 'INVALID  etnaviv driver lacks its bounded freed-BO cache' >&2
    exit 1
}
mesa_bo_cache="$aosp_root/$RM_ANDROID_MESA_SOURCE/src/etnaviv/drm/etnaviv_bo_cache.c"
for marker in 'ETNA_BO_CACHE_MAX_BYTES (16ull * 1024ull * 1024ull)' \
              'bo->size > cache->max_bytes' \
              'enforce_cache_limit(cache)' \
              'evict_oldest(cache)'; do
    grep -Fq "$marker" "$mesa_bo_cache" || {
        echo "INVALID  etnaviv BO-cache limit lacks marker: $marker" >&2
        exit 1
    }
done
grep -aF '/dev/remarkable/frame.sock' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
if grep -aF '/mnt/vendor/remarkable/frame.sock' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null; then
    echo 'INVALID  Ferrari HWC contains the obsolete /mnt frame socket path' >&2
    exit 1
fi
# The reconnect nudge is what lets an idle SurfaceFlinger survive a display
# broker restart (docs/SESSION_SWITCH.md); a build without it wedges the panel.
grep -aF 'frame broker reconnect nudge' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
# Geometry is now a compile-time target value passed to one shared HWC source,
# so the diagnostic string intentionally keeps printf placeholders.  Artifact
# metadata above proves the selected dimensions; this gate proves the runtime
# diagnostic still reports them.
grep -aF '%s HWC 1.5: %dx%d@15/30Hz dpi=%d' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
grep -aF 'hostRepaint pending=' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
grep -aF 'asyncPresent inFlight=' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
for marker in '/dev/remarkable/display-mode' 'completeTarget=yes'; do
    grep -aF "$marker" \
        "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null || {
        echo "INVALID  Ferrari HWC lacks opt-in render path: $marker" >&2
        exit 1
    }
done
grep -aF '/dev/rm-sync-fence' \
    "$android_output/vendor/lib64/hw/hwcomposer.ferrari.so" >/dev/null
# The GBM path must use the allocator's published handle ABI and reject
# non-linear modifiers before a DMA-BUF reaches displayd. The host must bracket
# every accepted DMA-BUF read with the kernel coherency ioctl. These source
# gates complement the compiled-module checks above: all of these identifiers
# are macros/types and are not guaranteed to survive as strings in the ELF.
grep -Fq '"libdrm_headers"' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/Android.bp"
grep -Fq 'GRALLOC_HANDLE_NUM_INTS' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'gbm->modifier != DRM_FORMAT_MOD_LINEAR' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'pending_direct.row_stride_bytes' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'context->pending_direct.valid' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'create_completion_fence_locked' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'fail_all_completions_locked(context, -ENOTCONN)' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'fail_all_completions_locked(context, -ECANCELED)' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'source_layer->releaseFenceFd = output_fence_fd' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'contents->retireFenceFd = output_fence_fd' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'collect_damage(contents, source_layer' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'FERRARI_CONFIG_COUNT 2U' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'FERRARI_HOST_REPAINT_SETTLE_NS 300000000ULL' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'RM_FRAME_PRESENT_REPAINT_REQUESTED' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'strcmp(value, "color_full_gpu_ghost")' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
for gpu_full_marker in 'FERRARI_LAYER_RENDER_GPU_FULL' \
                       'gpu_full_candidates' \
                       'rm_gpu_full_should_present(damage.count)' \
                       'gpu_full_unchanged_skips' \
                       'fullDamage=yes retainedBars=no'; do
    grep -Fq "$gpu_full_marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c" || {
        echo "INVALID  Ferrari HWC lacks host-gated full-frame GPU path: $gpu_full_marker" >&2
        exit 1
    }
done
grep -Fq 'capability_repaint_ack' \
    "$workspace_root/host/include/rm_android/frame_protocol.hpp"
grep -Fq 'capability_exact_repair' \
    "$workspace_root/host/include/rm_android/frame_protocol.hpp"
grep -Fq 'RM_FRAME_HINT_EXACT_REPAIR' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'context->needs_exact_repair = 1' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'rm_claim_repaint(' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'Do not clear them here: a host request may have arrived' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
require_file "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/include/rm_repaint_policy.h"
startup_gate_source="$workspace_root/host/src/displayd.cpp"
grep -Fq 'The semantic Home-settled marker is what permits the exact request' \
    "$startup_gate_source"
startup_gate_body="$(sed -n '/const auto maybe_progress_startup_gate =/,/^    };/p' \
    "$startup_gate_source")"
grep -Fq 'last_settled_content_change_ns.load' <<<"$startup_gate_body"
grep -Fq 'release_startup_frame(' <<<"$startup_gate_body"
grep -Fq 'std::future_status::ready' <<<"$startup_gate_body"
if grep -Fq 'backend->update(' <<<"$startup_gate_body"; then
    echo 'INVALID  startup release blocks frame ACKs behind a physical waveform' >&2
    exit 1
fi
if grep -Fq 'last_frame_activity_ns.load' <<<"$startup_gate_body"; then
    echo 'INVALID  startup gate still treats unchanged frame traffic as visual activity' >&2
    exit 1
fi
grep -Fq 'exact request re-armed' "$startup_gate_source"
grep -Fq '(wire_verified_full || complete_scan_frame)' "$startup_gate_source"
for retired_marker in 'rm_frame_client_present_layers' \
                      'FERRARI_LAYER_RENDER_CPU' \
                      'FERRARI_UNDERLAY_TRANSITION_PROPERTY'; do
    if grep -Fq "$retired_marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"; then
        echo "INVALID  Ferrari HWC still contains retired multi-layer code: $retired_marker" >&2
        exit 1
    fi
done
grep -Fq 'item.mSurfaceDamage' \
    "$aosp_root/frameworks/native/services/surfaceflinger/DisplayHardware/FramebufferSurface.cpp"
grep -Fq 'convertDamageToHwcRects(damage)' \
    "$aosp_root/frameworks/native/services/surfaceflinger/DisplayHardware/HWC2.cpp"
composition_output="$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/src/Output.cpp"
composition_render_surface="$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/src/RenderSurface.cpp"
composition_state="$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/include/compositionengine/impl/OutputCompositionState.h"
# Preserve SurfaceFlinger's existing coarse dirty region for its own scheduling,
# but carry a second, fail-closed region to the client-target BufferQueue.  A
# false validity bit, transformed/cropped layer, or unknown producer damage must
# widen to full rather than risk leaving stale panel pixels behind.
grep -Fq 'bool clientTargetDamageValid{false}' "$composition_state"
grep -Fq 'mapSimpleSurfaceDamageToLayerStack' "$composition_output"
grep -Fq 'preciseDamage.value_or(visibleRegion)' "$composition_output"
grep -Fq 'outputState.clientTargetDamageValid = false' "$composition_output"
grep -Fq 'native_window_set_surface_damage' "$composition_render_surface"
grep -Fq 'Unable to declare bounded client-target damage' "$composition_render_surface"
grep -Fq 'MOCK_METHOD6(setClientTarget' \
    "$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/tests/MockHWComposer.h"
grep -Fq 'queueBufferDeclaresBoundedClientTargetDamage' \
    "$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/tests/RenderSurfaceTest.cpp"
grep -aF 'clientTargetDamageValid' \
    "$android_output/system/bin/surfaceflinger" >/dev/null
grep -aF 'Unable to declare bounded client-target damage' \
    "$android_output/system/bin/surfaceflinger" >/dev/null
"$workspace_root/scripts/prepare-mesa-preserved.sh" --check
mesa_android="$aosp_root/$RM_ANDROID_MESA_SOURCE/src/egl/drivers/dri2/platform_android.c"
# The preserved-window-buffer contract: advertise the capability, seed a newly
# dequeued slot from the retained front image, and keep the whole mechanism
# behind one runtime kill switch. The resolve is performed lazily at buffer
# acquisition rather than inside eglSwapBuffers, which must not hold a second
# slot, and it survives surface recreation on the same native window.
grep -Fq 'EGL_SWAP_BEHAVIOR_PRESERVED_BIT' "$mesa_android"
grep -Fq 'droid_lazy_preserve_back_buffer' "$mesa_android"
grep -Fq 'droid_adopt_preserved_handoff' "$mesa_android"
grep -Fq '__BLIT_FLAG_FLUSH' "$mesa_android"
grep -Fq 'debug.rm.egl.preserved_blit' "$mesa_android"
grep -Fq 'droid_swap_buffers_with_damage' "$mesa_android"
grep -Fq 'native_window_set_surface_damage' "$mesa_android"
grep -Fq 'debug.rm.egl.surface_damage' "$mesa_android"
grep -Fq 'EXT_swap_buffers_with_damage = EGL_TRUE' "$mesa_android"
grep -aF 'Android EGL preserved-buffer GPU blit active' \
    "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so" >/dev/null
grep -aF 'RM Android EGL surface-damage forwarding active' \
    "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so" >/dev/null
readelf -d "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so" |
    grep -Fq 'Library soname: [libEGL_mesa.so.1]'
grep -Fq 'clientTargetLayer.surfaceDamage.numRects = mClientTargetDamage.size()' \
    "$aosp_root/hardware/interfaces/graphics/composer/2.1/utils/hwc2on1adapter/HWC2On1Adapter.cpp"
# HWC2On1 is the ownership bridge for Ferrari's real host-consumption fence:
# direct layers keep their HWC1 release fence, while a client target uses the
# display retire fence after the adapter closes its otherwise-unmapped target
# release fence.
grep -Fq 'layer.addReleaseFence(receivedLayer.releaseFenceFd)' \
    "$aosp_root/hardware/interfaces/graphics/composer/2.1/utils/hwc2on1adapter/HWC2On1Adapter.cpp"
grep -Fq 'display->addRetireFence(mHwc1Contents[hwc1Id]->retireFenceFd)' \
    "$aosp_root/hardware/interfaces/graphics/composer/2.1/utils/hwc2on1adapter/HWC2On1Adapter.cpp"
grep -Fq 'owner=0x%x' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
if grep -Fq 'stride_bytes != FERRARI_WIDTH * 4' \
        "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"; then
    echo 'INVALID  Ferrari HWC rejects safe padded linear GPU rows' >&2
    exit 1
fi
grep -Fq 'RM_FRAME_PROTOCOL_VERSION 3U' \
    "$workspace_root/android/vendor/remarkable/ferrari/framebridge/include/rm_frame_client.h"
# These two public copies intentionally live under their surrounding host and
# Android source licenses. Compare the shared ABI body, not the two-line SPDX
# preamble, so a licensing annotation cannot masquerade as a wire mismatch.
cmp -s \
    <(tail -n +3 "$workspace_root/host/include/rm_android/frame_client.h") \
    <(tail -n +3 "$workspace_root/android/vendor/remarkable/ferrari/framebridge/include/rm_frame_client.h") || {
    echo 'INVALID  host and Android frame-client C ABIs differ' >&2
    exit 1
}
grep -Fq 'wire.row_stride_bytes' "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'differ.changed(frame, scan_damage_hint, source_stride,' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'scan_row_top, scan_row_bottom' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'differ.accept_damage(frame, scan_damage_hint' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'motion_ghost_debt_requires_full_refresh' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'latest_mono_fast_pixels_ += completed_mono_fast_pixels' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'full_refresh_owed_' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'take_panel_completions()' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'policy.mark_full_refresh_pending()' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'color_full_settle_' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'slot.mode == UpdateMode::color_full' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq -- '--color-full-settle-ms 50' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fxq 'Environment=EPFB_HIGHTEMP_TMODE_THRESHOLD=35' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fxq 'Environment=RM_DISPLAYD_DISABLE_VENDOR_AUTO_PMODE=1' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fxq 'Environment=RM_DISPLAYD_COLOR_CLEAN_SMALL_WAVEFORM=pen' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -aFq 'requested ACEP2 PMode suppression is unavailable' \
    "$target_output/usr/sbin/rm-android-displayd" || {
    echo 'INVALID  display daemon lacks the ACEP2 PMode suppression guard' >&2
    exit 1
}
grep -aFq 'Color clean exact-small app-content waveform=' \
    "$target_output/usr/sbin/rm-android-displayd" || {
    echo 'INVALID  display daemon lacks the reversible exact-small waveform selector' >&2
    exit 1
}
grep -Fq 'UpdateMode::ui_preserve_color' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'case UpdateMode::ui_preserve_color:' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'case UpdateMode::system_ui_preserve_color:' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'reliable_system_strip_damage(' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'kVisibleChromaDelta = 12' \
    "$workspace_root/host/include/rm_android/color_adjustment.hpp"
grep -Fq 'RM_LAUNCH_TEST_IDLE_CLOCK=1' \
    "$workspace_root/host/tests/displayd_smoke_test.sh"
grep -Fq -- '--color-file /run/remarkable-android/display-color-adjustment' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq -- '--display-color-file /run/remarkable-android/display-color-adjustment' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq -- '--display-metrics-file /run/remarkable-android/display-metrics.json' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq -- '--standby-image /home/root/.local/share/remarkable-android/standby.raw' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq -- '--standby-preview-upload /var/lib/remarkable-android/data/android-data/data/com.remarkable.eink.center/files/standby-preview.raw' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq -- '--standby-image /home/root/.local/share/remarkable-android/standby.raw' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
if strings "$target_output/usr/sbin/rm-android-displayd" |
        grep -Fq 'Move panel base frozen before guest blank'; then
    echo 'INVALID  Paper Pro display daemon enabled the Move standby shadow' >&2
    exit 1
fi
grep -Fxq 'RequiresMountsFor=/home/root/.local/share/remarkable-android' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq 'waveform queued: ' "$workspace_root/host/src/displayd.cpp"
grep -Fq '(color adjustment)' "$workspace_root/host/src/displayd.cpp"
grep -Fq 'slot.adjustment' "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'symbol(wait_idle_, "quill_wait_idle", error)' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'quill_ghost_control_available' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'quill_ghost_bleach_now' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq '"ghost-bleach-now"' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq '_ZN19EPFramebufferSwtcon4syncEv' \
    "$workspace_root/quill/patches/0002-wait-and-named-ghost-control.patch"
grep -Fq '_ZN13EPFramebuffer12ghostControlENS_16GhostControlModeE' \
    "$workspace_root/quill/patches/0002-wait-and-named-ghost-control.patch"
grep -Fq '_ZTV13EPFramebuffer' \
    "$workspace_root/quill/patches/0002-wait-and-named-ghost-control.patch"
grep -Fq 'backend_function == base_function' \
    "$workspace_root/quill/patches/0002-wait-and-named-ghost-control.patch"
grep -Fq '_ZTV18EPFramebufferAcep2' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
grep -Fq '18Acep2_PModeInvoker' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
grep -Fq 'kPModePollIntervalMs = 3000' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
grep -Fq 'kPModeInvokerOffset = QUILL_ACEP2_PMODE_INVOKER_OFFSET' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
grep -Fq 'kPModeTimerOffset = QUILL_ACEP2_PMODE_TIMER_OFFSET' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
grep -Fq '#error "Pass the ACEP2 PMode layout' \
    "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"
if grep -Eq 'kPMode(Invoker|Timer)Offset = 0x[0-9a-fA-F]+' \
        "$workspace_root/quill/patches/0003-disable-acep2-auto-pmode.patch"; then
    echo 'INVALID  Quill PMode guard hard-codes one stock release layout' >&2
    exit 1
fi
[[ "$RM_QUILL_PMODE_INVOKER_OFFSET" =~ ^0x[0-9a-f]+$ &&
   "$RM_QUILL_PMODE_TIMER_OFFSET" =~ ^0x[0-9a-f]+$ ]] || {
    echo "INVALID  stock base $RM_STOCK_BASE_OS has no reviewed panel-library PMode layout" >&2
    exit 1
}
grep -aFq "quill-acep2-pmode-layout invoker=$RM_QUILL_PMODE_INVOKER_OFFSET timer=$RM_QUILL_PMODE_TIMER_OFFSET" \
        "$target_output/usr/lib/libquill.so" || {
    echo "INVALID  libquill.so was not built for the stock $RM_STOCK_BASE_OS panel-library layout" >&2
    exit 1
}
for symbol in quill_wait_idle quill_ghost_control_available \
              quill_ghost_bleach_now quill_disable_auto_pmode; do
    nm -D --defined-only "$target_output/usr/lib/libquill.so" |
        grep -Eq "[[:space:]]${symbol}$" || {
        echo "INVALID  libquill lacks cleanup export: $symbol" >&2
        exit 1
    }
done
grep -Fq -- '--settled-refresh-quiet-ms 600' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq -- '--settled-refresh-request /run/remarkable-android/settled-refresh-request' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq -- '--settled-refresh-request /run/remarkable-android/settled-refresh-request' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
grep -Fq 'case SIGHUP: request_settled_refresh(0);' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'waveform queued: color-full (settled endpoint, quiet_ms=' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'waveform queued: mono-quality (settled region ' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'request.method == "eink.refreshRegion"' \
    "$workspace_root/host/src/androidd.cpp"
grep -Fq 'RM_DISPLAYD_STATUS_BAR_HEIGHT_PX' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fxq 'Environment=RM_DISPLAYD_STATUS_BAR_HEIGHT_PX=64' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq 'mode, colour_stale,' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'is_monochrome_override(policy.override_mode())' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'context.monochrome_output || is_monochrome(batch.mode)' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'backend->set_monochrome_output(monochrome_output)' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'mode_transition_completion_serves(' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'mode switch to "' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'motion.observe({' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq '.producer_now_ns = present.timestamp_ns' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'Admission::acknowledge_and_repaint' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'backend->enqueue_latest(' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'cancel_pending_latest()' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'motion_session_damage' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'backend->begin_interaction(generation)' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'record_admission_lock_wait' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq '/run/remarkable-android/android-ready' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'server.request_repaint_after_ack()' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq '#define RM_FRAME_IO_TIMEOUT_MS 1000U' \
    "$workspace_root/android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c" || {
    echo 'INVALID  frame client present deadline is not the audited one-second bound' >&2
    exit 1
}
for direct_ownership_marker in \
        'class DirectSyncWorker' \
        'class DmaSyncLease' \
        'kDirectSyncSoftDeadlineMs' \
        'kDirectSyncHardDeadlineNs' \
        'quarantine_direct'; do
    grep -Fq "$direct_ownership_marker" \
        "$workspace_root/host/src/frame_transport.cpp" || {
        echo "INVALID  direct DMA-BUF ownership is not bounded and recoverable: $direct_ownership_marker" >&2
        exit 1
    }
done
# The render node must be validated before any CPU-access state exists, or a
# cold-boot open failure returns while a START is still outstanding.
python3 - "$workspace_root/host/src/frame_transport.cpp" <<'PY'
import pathlib
import sys

source = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
body = source[source.index("bool FrameServer::receive_one(const AdmissionCallback"):]
direct = body.index("if (direct) {")
node = body.index("open_direct_render_node", direct)
start = body.index("direct_sync_worker_->begin", direct)
if node > start:
    raise SystemExit(
        "INVALID  direct transport begins DMA-BUF CPU access before validating the render node")
PY
for repaint_push_marker in \
        'capability_repaint_push' \
        'present_control_exact_repaint' \
        'push_exact_repaint'; do
    grep -Fq "$repaint_push_marker" \
        "$workspace_root/host/src/frame_transport.cpp" || {
        echo "INVALID  the host cannot ask an idle guest for an exact frame: $repaint_push_marker" >&2
        exit 1
    }
done
for guest_push_marker in \
        'rm_frame_client_poll_exact_repaint' \
        'RM_FRAME_CAP_REPAINT_PUSH'; do
    grep -Fq "$guest_push_marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c" || {
        echo "INVALID  the guest cannot receive an unsolicited exact-frame request: $guest_push_marker" >&2
        exit 1
    }
done
grep -Fq 'rm_frame_client_poll_exact_repaint(context->frame_client)' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c" || {
    echo 'INVALID  the HWC nudge thread does not service host repaint requests' >&2
    exit 1
}
for audit_metric_marker in \
        'record_audit_frame' \
        'record_pre_refresh_repair' \
        'exact_audit_owed'; do
    grep -Fq "$audit_metric_marker" "$workspace_root/host/src/displayd.cpp" || {
        echo "INVALID  exact audits are not measured or not retained: $audit_metric_marker" >&2
        exit 1
    }
done
# Status-bar classification must come from producer damage, never from
# TileDiffer's tile-rounded output.
grep -Fq 'damage_is_status_bar_only(' "$workspace_root/host/src/displayd.cpp" || {
    echo 'INVALID  status-bar damage is not classified from the producer declaration' >&2
    exit 1
}
grep -Fq 'hints & hint_status_bar_only' "$workspace_root/host/src/display_policy.cpp" || {
    echo 'INVALID  policy still derives status-bar classification from rounded damage' >&2
    exit 1
}
grep -Fq 'std::uint32_t full_refresh_present_count{900}' \
    "$workspace_root/host/include/rm_android/display_policy.hpp" || {
    echo 'INVALID  the presentation-count backstop is not at its deliberate value' >&2
    exit 1
}
grep -Fq 'kDisplayWidth) * kDisplayHeight * 8' \
    "$workspace_root/host/include/rm_android/display_policy.hpp" || {
    echo 'INVALID  the changed-area debt threshold moved without a decision' >&2
    exit 1
}
# Retained system bars: the eligibility rules, the kill switch, the baseline
# handshake and the damage clipping that keeps application pixels off the bars.
for retained_bar_marker in \
        'retained_bars_property_enabled' \
        'debug.rm.hwc.retained_system_bars' \
        'clip_damage_to_retained_area' \
        'establishes_baseline_generation' \
        'invalidate_retained_baseline_locked' \
        'FERRARI_RETAIN_REJECT_REPAIR_REQUEST'; do
    grep -Fq "$retained_bar_marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c" || {
        echo "INVALID  retained system bars are not conservatively gated: $retained_bar_marker" >&2
        exit 1
    }
done
require_file "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/include/rm_retain_policy.h"
for motion_guard_marker in \
        'record_exact_repair_deferred_for_motion' \
        'record_motion_accept_damage'; do
    grep -Fq "$motion_guard_marker" "$workspace_root/host/src/displayd.cpp" || {
        echo "INVALID  a full audit can still start under a finger: $motion_guard_marker" >&2
        exit 1
    }
done
grep -Fq 'record_full_refresh_cause' "$workspace_root/host/src/displayd.cpp" || {
    echo 'INVALID  completed full refreshes are not attributed to a cause' >&2
    exit 1
}
for terminal_coalescing_marker in \
        'settled_refresh_waits_for_terminal_owner' \
        'large_animation_evidence_is_substantive' \
        'last_settled_content_change_ns.load'; do
    grep -Fq "$terminal_coalescing_marker" "$workspace_root/host/src/displayd.cpp" || {
        echo "INVALID  full-refresh owners can still race: $terminal_coalescing_marker" >&2
        exit 1
    }
done
grep -Fq 'panel_state.full_refresh_owed' "$workspace_root/host/src/displayd.cpp" || {
    echo 'INVALID  an owed full refresh is never reconciled with the panel owner' >&2
    exit 1
}
grep -Fq 'present_ack_repaint_requested' \
    "$workspace_root/host/src/frame_transport.cpp" || {
    echo 'INVALID  deferred implicit GPU fences do not request an exact replacement' >&2
    exit 1
}
if grep -Fq 'kExactAuditMinimumPixels' \
        "$workspace_root/host/src/displayd.cpp"; then
    echo 'INVALID  tiny bounded updates can still bypass the canonical exact audit' >&2
    exit 1
fi
grep -Fq 'automatic_full_refresh_deadline()' \
    "$workspace_root/host/src/displayd.cpp" || {
    echo 'INVALID  earned ghost debt has no quiet-deadline wake-up path' >&2
    exit 1
}
grep -Fq 'automatic ghost-debt, idle' \
    "$workspace_root/host/src/displayd.cpp" || {
    echo 'INVALID  automatic ghost-debt cleanup is not queued by the refresh worker' >&2
    exit 1
}
# The completion carries the classification the job was queued with, rather
# than re-deriving it from tile-rounded damage after the fact.
grep -Fq 'slot.context.status_bar_only' \
    "$workspace_root/host/src/display_backend.cpp" || {
    echo 'INVALID  panel completion cannot distinguish page debt from status-bar churn' >&2
    exit 1
}
grep -Fq 'backend->enqueue_latest(' \
    "$workspace_root/host/src/displayd.cpp"
if grep -Fq 'backend->update(differ.last_frame()' \
        "$workspace_root/host/src/displayd.cpp"; then
    echo 'INVALID  displayd still waits for a panel waveform while owning canonical state' >&2
    exit 1
fi
grep -Fq 'DMA_BUF_IOCTL_SYNC' "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ' \
    "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'DRM_IOCTL_ETNAVIV_GEM_CPU_PREP' \
    "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'DRM_IOCTL_ETNAVIV_GEM_CPU_FINI' \
    "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'if (!dma_sync_started)' \
    "$workspace_root/host/src/frame_transport.cpp" || {
    echo 'INVALID  supported DMA-BUF frames still take the cyclic second GEM wait' >&2
    exit 1
}
grep -Fq 'post_ack(error)' "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'packet_to_ack_ns' "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'ETNA_BO_CACHED' \
    "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"
grep -Fq 'format == HAL_PIXEL_FORMAT_RGBA_8888' \
    "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"
grep -Fq 'format == HAL_PIXEL_FORMAT_RGB_565' \
    "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"
grep -Fq 'return 2U;' \
    "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"
if grep -Fq '#define FERRARI_PIXEL_BYTES 4U' \
        "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"; then
    echo 'INVALID  RGB565 client target is still allocated at four bytes per pixel' >&2
    exit 1
fi
grep -Fq '/vendor/lib64/hw/gralloc.gbm.so' \
    "$workspace_root/android/vendor/remarkable/ferrari/cachegralloc/gralloc_ferrari_gbm.c"
grep -Fq 'RM_FRAME_CAP_RGB565 (1U << 6)' \
    "$workspace_root/android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c"
grep -Fq 'rm_frame_client_present_direct_format(' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'using safe XRGB staging fallback' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'context->client_target_565 = ferrari_client_target_uses_rgb565();' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/hwcomposer_ferrari.c"
grep -Fq 'packed_row_stride(kDisplayWidth, pixel_format)' \
    "$workspace_root/host/src/frame_transport.cpp"
grep -Fq 'RM_FRAME_NO_RGB565' \
    "$workspace_root/host/src/frame_transport.cpp"
grep -Fq "check 'SurfaceFlinger requests native RGB565 composition' equals \"\$composition_format\" 4" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
    echo 'INVALID  device smoke test still expects the retired 32-bit client target' >&2
    exit 1
}
grep -Fq 'format, destination_stride, stored_flags' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'DisplaySnapshotServer snapshot_server' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'compact_latest_slots_' \
    "$workspace_root/host/src/display_backend.cpp"
grep -Fq 'expand_rgb565_row(scratch_data' \
    "$workspace_root/host/src/tile_diff.cpp"
if grep -Fq 'expanded_client_target' "$workspace_root/host/src/displayd.cpp" ||
   grep -Fq 'expanded_source_' "$workspace_root/host/include/rm_android/tile_diff.hpp"; then
    echo 'INVALID  displayd still retains a full-screen RGB565 expansion buffer' >&2
    exit 1
fi
hwui_buffer_patch="$workspace_root/android/patches/$RM_ANDROID_AOSP_TAG/frameworks-base-hwui-selected-double-buffer.patch"
for marker in \
    'ro.remarkable.hwui_double_buffer_default' \
    'ro.remarkable.hwui_triple_buffer_apps' \
    'EinkBufferMode::TripleBufferedException' \
    'E-ink triple-buffered HWUI exception'; do
    grep -Fq "$marker" "$hwui_buffer_patch" || {
        echo "INVALID  HWUI default-double policy lacks marker: $marker" >&2
        exit 1
    }
done
battery_meter_controller="$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/battery/BatteryMeterViewController.java"
for marker in \
    'private int mLastLevel = -1;' \
    'if (level == mLastLevel && pluggedIn == mLastPluggedIn)' \
    'mLastPluggedIn = pluggedIn;'; do
    grep -Fq "$marker" "$battery_meter_controller" || {
        echo "INVALID  SystemUI battery redraw guard lacks marker: $marker" >&2
        exit 1
    }
done
status_bar_signal_policy="$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/statusbar/phone/StatusBarSignalPolicy.java"
status_bar_signal_policy_test="$aosp_root/frameworks/base/packages/SystemUI/tests/src/com/android/systemui/statusbar/phone/StatusBarSignalPolicyTest.java"
for marker in \
    'isSameConnectedWifiClass(' \
    'WifiIcons.WIFI_FULL_ICONS' \
    'WifiIcons.WIFI_NO_INTERNET_ICONS' \
    'if (!Objects.equals(newState, mWifiIconState))'; do
    grep -Fq "$marker" "$status_bar_signal_policy" || {
        echo "INVALID  SystemUI stable Wi-Fi status icon lacks marker: $marker" >&2
        exit 1
    }
done
for regression_test in \
    'connectedSignalBucketChanges_doNotReplaceCollapsedBarGlyph' \
    'internetClassChange_replacesCollapsedBarGlyph'; do
    grep -Fq "$regression_test" "$status_bar_signal_policy_test" || {
        echo "INVALID  SystemUI stable Wi-Fi status icon lacks regression test: $regression_test" >&2
        exit 1
    }
done
grep -Fq "\"\$product_output/system/build.prop\"" \
    "$workspace_root/scripts/build-android-modules.sh" || {
    echo 'INVALID  focused Android build does not refresh system/build.prop' >&2
    exit 1
}
grep -Fq 'ro.surface_flinger.default_composition_pixel_format' \
    "$aosp_root/frameworks/native/services/surfaceflinger/CompositionEngine/src/RenderSurface.cpp"
grep -Fq "composition_pixel_format=\"\$(sed -n" \
    "$workspace_root/scripts/build-android-overlay.sh"
if grep -Eq 'ro\.surface_flinger\.default_composition_pixel_format=[45]' \
        "$workspace_root/scripts/build-android-overlay.sh"; then
    echo 'INVALID  runtime overlay hardcodes a composition format instead of using the built artifact' >&2
    exit 1
fi
grep -Fq 'setprop ro.hardware.gralloc ferrari_gbm' \
    "$workspace_root/android/patches/$RM_ANDROID_AOSP_TAG/vendor-redroid-etnaviv-auto.patch"
health_loop="$aosp_root/hardware/interfaces/health/utils/libhealthloop/HealthLoop.cpp"
grep -Fq 'timerfd_create(CLOCK_BOOTTIME, TFD_NONBLOCK)' "$health_loop"
if grep -Fq 'timerfd_create(CLOCK_BOOTTIME_ALARM' "$health_loop"; then
    echo 'INVALID  Android Health HAL can still wake the host for gauge polling' >&2
    exit 1
fi
health_main="$aosp_root/hardware/interfaces/health/aidl/default/main.cpp"
for marker in \
    '/sys/class/power_supply/max77963-charger/status' \
    'health_info->batteryLevel < 99' \
    'health_info->batteryStatus = BatteryStatus::FULL'; do
    grep -Fq "$marker" "$health_main" || {
        echo "INVALID  Android Health HAL lacks charge-termination stabilizer: $marker" >&2
        exit 1
    }
done
lmkd_native_source="$aosp_root/system/memory/lmkd/lmkd.cpp"
for marker in \
    'DEF_CGROUP_MEMSW_RECOVERY_PERCENTAGE 85' \
    'DEF_CGROUP_MEMSW_KILL_INTERVAL_MS 1000' \
    'DEF_CGROUP_MEMSW_KILL_BACKOFF_MAX_MS 8000' \
    'DEF_CGROUP_MEMSW_SAMPLE_INTERVAL_MS 100' \
    'cgroup_memsw_pressure_active' \
    'cgroup_memsw_note_kill_result'; do
    grep -Fq "$marker" "$lmkd_native_source" || {
        echo "INVALID  lmkd cgroup guard lacks bounded-pressure marker: $marker" >&2
        exit 1
    }
done
# The same guard must see the container cap on both host cgroup layouts: the
# v1 memsw files (stock 3.28) and the v2 memory/swap pair (stock 3.29 onward).
for marker in \
    '/memory.memsw.limit_in_bytes' \
    '/sys/fs/cgroup/memory.max' \
    '/sys/fs/cgroup/memory.swap.max' \
    '/sys/fs/cgroup/memory.current' \
    '/sys/fs/cgroup/memory.swap.current' \
    'cgroup_memsw_swap_usage_path'; do
    grep -Fq "$marker" "$lmkd_native_source" || {
        echo "INVALID  lmkd cgroup guard lacks a host cgroup layout: $marker" >&2
        exit 1
    }
done
# Without a v1 memory controller there are no per-app memory cgroups. lmkd must
# switch that mode off rather than drop every process registration while
# looking up a soft limit, or it has no kill candidates on a unified host.
for marker in \
    'static bool per_app_memcg_usable() {' \
    'CgroupGetAttributePathForTask("MemSoftLimit", getpid(), &path)' \
    'if (per_app_memcg && !per_app_memcg_usable()) {' \
    'per_app_memcg = false;'; do
    grep -Fq "$marker" "$lmkd_native_source" || {
        echo "INVALID  lmkd keeps per-app memory cgroups without their controller: $marker" >&2
        exit 1
    }
done
if [[ "$(grep -Fc 'epoll_wait(epollfd, events, MAX_EPOLL_EVENTS' "$lmkd_native_source")" -ne 3 ]]; then
    echo 'INVALID  lmkd epoll wait capacity can underflow with connection bookkeeping' >&2
    exit 1
fi
grep -Fq '"schemaVersion":13' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
for artifact in \
    vendor/bin/gpu_config.sh \
    vendor/etc/init/redroid.common.rc \
    vendor/usr/idc/Elan_marker_input.idc \
    vendor/usr/idc/Elan_touch_input.idc \
    system/lib64/libhwui.so \
    system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk \
    system/etc/permissions/privapp-permissions-com.remarkable.android.xml \
    system/app/EinkProvision/EinkProvision.apk \
    system/product/priv-app/InkLauncher/InkLauncher.apk \
    system/priv-app/EinkCenter/EinkCenter.apk \
    system/priv-app/EinkMetricsHud/EinkMetricsHud.apk \
    system/priv-app/InkPad/InkPad.apk \
    system/priv-app/MarginNotes/MarginNotes.apk \
    system/product/app/Gallery2/Gallery2.apk \
    system/product/app/Gallery2/oat/arm64/Gallery2.odex \
    system/product/app/Gallery2/oat/arm64/Gallery2.vdex \
    system/etc/permissions/privapp-permissions-com.remarkable.eink.center.xml \
    system/framework/framework-res.apk \
    system/framework/services.jar \
    system/framework/oat/arm64/services.art \
    system/framework/oat/arm64/services.odex \
    system/framework/oat/arm64/services.vdex \
    system/system_ext/priv-app/Settings/Settings.apk \
    system/system_ext/priv-app/Settings/oat/arm64/Settings.odex \
    system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex \
    system/system_ext/framework/androidx.window.extensions.jar \
    system/system_ext/framework/androidx.window.sidecar.jar \
    system/system_ext/etc/permissions/androidx.window.extensions.xml \
    system/system_ext/etc/permissions/androidx.window.sidecar.xml \
    system/bin/hw/android.system.suspend@1.0-service \
    vendor/bin/hw/android.hardware.lights-service.ferrari \
    vendor/etc/init/android.hardware.lights-service.ferrari.rc \
    vendor/etc/vintf/manifest/android.hardware.light-service.ferrari.xml \
    vendor/bin/hw/android.hardware.power-service.ferrari \
    vendor/etc/init/android.hardware.power-service.ferrari.rc \
    vendor/etc/vintf/manifest/android.hardware.power-service.ferrari.xml \
    vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari \
    vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc \
    vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml \
    vendor/bin/hw/android.hardware.health-service.example \
    vendor/lib64/libbt-vendor.so \
    vendor/bin/hw/android.hardware.audio.service \
    vendor/etc/init/android.hardware.audio.service.rc \
    vendor/lib64/hw/audio.bluetooth.default.so \
    vendor/lib64/android.hardware.bluetooth.audio-impl.so \
    vendor/lib64/android.hardware.audio.common@5.0.so \
    vendor/lib64/android.hardware.bluetooth.audio@2.0.so \
    vendor/lib64/android.hardware.bluetooth.audio@2.1.so \
    vendor/lib64/libbluetooth_audio_session.so \
    vendor/lib64/libbluetooth_audio_session_aidl.so \
    vendor/etc/vintf/manifest/bluetooth_audio.xml \
    vendor/etc/audio_policy_configuration.xml \
    vendor/etc/bluetooth_audio_policy_configuration_7_0.xml \
    system/product/overlay/RemarkableEinkFrameworkOverlay.apk \
    system/product/overlay/RemarkableEinkSettingsProviderOverlay.apk \
    system/product/overlay/RemarkableEinkSystemUIOverlay.apk \
    system/product/overlay/RemarkableEinkLauncher3Overlay.apk; do
    require_file "$android_output/$artifact"
done
# shellcheck disable=SC2016  # match the guest script's literal $driver
grep -Fq '[ "$driver" = etnaviv ]' "$android_output/vendor/bin/gpu_config.sh"
grep -Fq 'setprop ro.opengles.version 131072' \
    "$android_output/vendor/bin/gpu_config.sh"
grep -Fq 'setprop ro.opengles.version 196610' \
    "$android_output/vendor/bin/gpu_config.sh"
grep -Fq 'setprop ro.hardware.vulkan pastel' \
    "$android_output/vendor/bin/gpu_config.sh"
grep -Fq 'auto|host|hardware)' \
    "$android_output/vendor/bin/gpu_config.sh"
grep -Fq 'guest|software)' \
    "$android_output/vendor/bin/gpu_config.sh"
if grep -Fq 'setprop ro.opengles.version 196610' \
        "$android_output/vendor/etc/init/redroid.common.rc"; then
    echo 'INVALID  init pins GLES before the GPU selector can run' >&2
    exit 1
fi
grep -Fq 'setprop debug.stagefright.ccodec 1' \
    "$android_output/vendor/etc/init/redroid.common.rc" || {
    echo 'INVALID  Android init does not enable the DMA-heap-backed Codec2 path' >&2
    exit 1
}
grep -Fq 'exec -- /vendor/bin/gpu_config.sh' \
    "$android_output/vendor/etc/init/redroid.common.rc"
unzip -p "$android_output/system/priv-app/InkPad/InkPad.apk" classes.dex |
    grep -aF 'ink.frameCommit' >/dev/null || {
    echo 'INVALID  InkPad does not publish predictive-ink frame watermarks' >&2
    exit 1
}
margin_notes_apk="$android_output/system/priv-app/MarginNotes/MarginNotes.apk"
for marker in ink.frameCommit ink.penRefresh remarkable_margin_notes_active \
              com.remarkable.inkpad.extra.MARGIN_PACKAGE \
              'auto-created page' margin_notes_browser NotePreviewRenderer \
              'screen settled; requested one full refresh' \
              /dev/remarkable/display-snapshot.sock CanonicalCaptureClient; do
    unzip -p "$margin_notes_apk" 'classes*.dex' | grep -aF "$marker" >/dev/null || {
        echo "INVALID  Margin Notes lacks runtime marker: $marker" >&2
        exit 1
    }
done
if unzip -p "$margin_notes_apk" 'classes*.dex' | grep -aF 'captureDisplay' >/dev/null; then
    echo 'INVALID  Margin Notes still allocates SurfaceFlinger capture buffers' >&2
    exit 1
fi
margin_notes_source="$workspace_root/android/vendor/remarkable/ferrari/marginnotes/src/com/remarkable/marginnotes/MarginNotesService.java"
grep -Fq 'SCREEN_CHANGE_FRACTION = 0.30' "$margin_notes_source" || {
    echo 'INVALID  Margin Notes lacks the 30-percent screen-change page split' >&2
    exit 1
}
grep -Fq 'SCREEN_STABLE_FRACTION' "$margin_notes_source" || {
    echo 'INVALID  Margin Notes does not debounce changing app screens' >&2
    exit 1
}
grep -Fq 'Map<String, List<PreviewTarget>> previewWaiters' \
    "$workspace_root/android/vendor/remarkable/ferrari/marginnotes/src/com/remarkable/marginnotes/MarginNotesActivity.java" || {
    echo 'INVALID  Margin Notes preview fan-out regression' >&2
    exit 1
}
require_file "$workspace_root/android/vendor/remarkable/ferrari/marginnotes/src/com/remarkable/marginnotes/NotePreviewRenderer.java"
companion_apk="$android_output/system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk"
eink_center_apk="$android_output/system/priv-app/EinkCenter/EinkCenter.apk"
eink_metrics_apk="$android_output/system/priv-app/EinkMetricsHud/EinkMetricsHud.apk"
provision_apk="$android_output/system/app/EinkProvision/EinkProvision.apk"
launcher_apk="$android_output/system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk"
ink_launcher_apk="$android_output/system/product/priv-app/InkLauncher/InkLauncher.apk"
system_ui_apk="$android_output/system/system_ext/priv-app/SystemUI/SystemUI.apk"
settings_apk="$android_output/system/system_ext/priv-app/Settings/Settings.apk"
gallery_apk="$android_output/system/product/app/Gallery2/Gallery2.apk"
systemui_overlay_apk="$android_output/system/product/overlay/RemarkableEinkSystemUIOverlay.apk"
launcher_overlay_apk="$android_output/system/product/overlay/RemarkableEinkLauncher3Overlay.apk"
framework_overlay_apk="$android_output/system/product/overlay/RemarkableEinkFrameworkOverlay.apk"
# Prove the precompiled verifier data belongs to the exact APK beside it. A
# file-existence/timestamp check cannot detect an incremental-build artifact
# left from an older classes.dex; ART then ignores it and quietly runs from the
# APK under severe boot-time memory pressure.
python3 - "$android_output" <<'PY'
import pathlib
import re
import struct
import sys
import zipfile

root = pathlib.Path(sys.argv[1])
pairs = [
    ("system/app/EinkProvision/EinkProvision.apk",
     "system/app/EinkProvision/oat/arm64/EinkProvision.vdex"),
    ("system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk",
     "system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.vdex"),
    ("system/priv-app/EinkCenter/EinkCenter.apk",
     "system/priv-app/EinkCenter/oat/arm64/EinkCenter.vdex"),
    ("system/priv-app/EinkMetricsHud/EinkMetricsHud.apk",
     "system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex"),
    ("system/priv-app/InkPad/InkPad.apk",
     "system/priv-app/InkPad/oat/arm64/InkPad.vdex"),
    ("system/priv-app/MarginNotes/MarginNotes.apk",
     "system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex"),
    ("system/product/app/Gallery2/Gallery2.apk",
     "system/product/app/Gallery2/oat/arm64/Gallery2.vdex"),
    ("system/product/priv-app/InkLauncher/InkLauncher.apk",
     "system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.vdex"),
    ("system/system_ext/priv-app/SystemUI/SystemUI.apk",
     "system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.vdex"),
    ("system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk",
     "system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.vdex"),
    ("system/system_ext/priv-app/Settings/Settings.apk",
     "system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex"),
]

def dex_order(name):
    match = re.fullmatch(r"classes(\d*)\.dex", name)
    if not match:
        return None
    return 1 if not match.group(1) else int(match.group(1))

for apk_name, vdex_name in pairs:
    apk = root / apk_name
    vdex = (root / vdex_name).read_bytes()
    if len(vdex) < 60 or vdex[:4] != b"vdex" or vdex[4:8] != b"027\0":
        raise SystemExit(f"invalid Android 13 VDEX header: {vdex_name}")
    section_count = struct.unpack_from("<I", vdex, 8)[0]
    if section_count < 1 or len(vdex) < 12 + 12 * section_count:
        raise SystemExit(f"invalid VDEX section table: {vdex_name}")
    checksum_section = None
    for index in range(section_count):
        kind, offset, size = struct.unpack_from("<III", vdex, 12 + 12 * index)
        if kind == 0:
            checksum_section = (offset, size)
            break
    if checksum_section is None:
        raise SystemExit(f"VDEX lacks a checksum section: {vdex_name}")
    offset, size = checksum_section
    if size % 4 or offset + size > len(vdex):
        raise SystemExit(f"invalid VDEX checksum bounds: {vdex_name}")
    actual = list(struct.unpack_from(f"<{size // 4}I", vdex, offset))
    with zipfile.ZipFile(apk) as archive:
        entries = [(dex_order(info.filename), info.CRC)
                   for info in archive.infolist()
                   if dex_order(info.filename) is not None]
    expected = [crc for _, crc in sorted(entries)]
    if not expected or actual != expected:
        raise SystemExit(
            f"stale VDEX beside {apk_name}: vdex={actual}, apk={expected}")
print(f"OK       {len(pairs)} APK/VDEX checksum pairs")
PY
aapt="$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt"
aapt2="$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2"
require_file "$aapt"
require_file "$aapt2"
gallery_camera_receiver="$($aapt2 dump xmltree "$gallery_apk" \
    --file AndroidManifest.xml | \
    grep -F -A1 'com.android.camera.DisableCameraReceiver')"
grep -Fq 'android:enabled(0x0101000e)=false' \
    <<< "$gallery_camera_receiver" || {
    echo 'INVALID  Gallery camera boot receiver is enabled on camera-less hardware' >&2
    exit 1
}
provision_badging="$($aapt dump badging "$provision_apk")"
grep -Fq "package: name='com.remarkable.eink.provision' versionCode='41'" \
    <<< "$provision_badging" || {
    echo 'INVALID  E-Ink provisioning package identity/version is stale' >&2
    exit 1
}
if $aapt dump permissions "$provision_apk" |
        grep -Fq "uses-permission: name='android.permission.READ_DEVICE_CONFIG'"; then
    echo 'INVALID  E-Ink provisioning carries an unnecessary DeviceConfig permission' >&2
    exit 1
fi
provision_manifest="$workspace_root/android/vendor/remarkable/ferrari/provision/AndroidManifest.xml"
grep -Fq '<intent-filter android:priority="1000">' "$provision_manifest" || {
    echo 'INVALID  first-boot provisioning is again queued behind base BOOT_COMPLETED receivers' >&2
    exit 1
}
unzip -p "$provision_apk" 'classes*.dex' |
    grep -aF 'Early BOOT_COMPLETED provisioning pass started' >/dev/null || {
    echo 'INVALID  built provisioner lacks the measurable early-boot marker' >&2
    exit 1
}
process_limit_source="$workspace_root/$RM_ANDROID_WORKTREE/frameworks/base/services/core/java/com/android/server/am/ActivityManagerService.java"
sed -n '/public void setProcessLimit(int max)/,/public int getProcessLimit()/p' \
    "$process_limit_source" | grep -Fq 'Binder.clearCallingIdentity()' || {
    echo 'INVALID  ActivityManager process-limit call retains the app Binder identity' >&2
    exit 1
}
launcher_badging="$($aapt dump badging "$launcher_apk")"
grep -Fq "package: name='com.android.launcher3' versionCode='39'" \
    <<< "$launcher_badging" || {
    echo 'INVALID  Launcher3 package identity/version is stale' >&2
    exit 1
}
unzip -p "$launcher_apk" 'classes*.dex' |
    grep -aF 'ro.remarkable.launcher3_taskbar_only' >/dev/null || {
    echo 'INVALID  built Launcher3 lacks its taskbar-only memory gate' >&2
    exit 1
}
unzip -p "$system_ui_apk" 'classes*.dex' |
    grep -aF 'ro.remarkable.minimal_wallpaper' >/dev/null || {
    echo 'INVALID  built SystemUI lacks its minimal wallpaper engine gate' >&2
    exit 1
}
key_button_view="$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/buttons/KeyButtonView.java"
for marker in \
    'if (!(drawable instanceof KeyButtonDrawable))' \
    'setImageTintList(ColorStateList.valueOf(genericIconTint(darkIntensity)))' \
    'R.color.dark_mode_icon_color_single_tone'; do
    grep -Fq "$marker" "$key_button_view" || {
        echo "INVALID  external navigation icon support lacks marker: $marker" >&2
        exit 1
    }
done
grep -Fq 'applyDarkIntensityToUnregisteredKeys(mView, darkIntensity)' \
    "$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarTransitions.java" || {
    echo 'INVALID  external navigation icons do not follow navbar light/dark appearance' >&2
    exit 1
}
for navbar_contract in \
    'transitionTo(MODE_OPAQUE, false /* animate */)' \
    'final boolean lightsOut = false' \
    'final float darkIntensity = 1f'; do
    grep -Fq "$navbar_contract" \
        "$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarTransitions.java" || {
        echo "INVALID  e-ink navbar lacks binary contrast contract: $navbar_contract" >&2
        exit 1
    }
done
grep -Fq 'PixelFormat.OPAQUE);' \
    "$aosp_root/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBar.java" || {
    echo 'INVALID  e-ink navbar window is not declared opaque' >&2
    exit 1
}
for marker in \
    'ro.remarkable.hwui_double_buffer_default' \
    'ro.remarkable.hwui_double_buffer_apps' \
    'ro.remarkable.hwui_triple_buffer_apps' \
    'ro.remarkable.hwui_gpu_cache_foreground_mb' \
    'ro.remarkable.hwui_gpu_cache_background_mb' \
    'HWUI GPU cache limits: foreground=' \
    'E-ink double-buffered HWUI surface' \
    'E-ink triple-buffered HWUI exception'; do
    grep -aF "$marker" "$android_output/system/lib64/libhwui.so" >/dev/null || {
        echo "INVALID  built HWUI lacks default-double policy marker: $marker" >&2
        exit 1
    }
done
task_snapshot_cache="$aosp_root/frameworks/base/services/core/java/com/android/server/wm/TaskSnapshotCache.java"
for marker in 'ro.remarkable.task_snapshot_cache_entries' \
              'mRunningCacheLru.addLast(taskId)' \
              'removeRunningEntry(mRunningCacheLru.getFirst())'; do
    grep -Fq "$marker" "$task_snapshot_cache" || {
        echo "INVALID  task-snapshot LRU lacks marker: $marker" >&2
        exit 1
    }
done
unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
    grep -aF 'ro.remarkable.task_snapshot_cache_entries' >/dev/null || {
    echo 'INVALID  built services.jar lacks the bounded task-snapshot cache' >&2
    exit 1
}
"$aapt2" dump resources "$launcher_apk" |
    grep -F 'id/action_clear_all' >/dev/null || {
    echo 'INVALID  built Launcher3 lacks the fixed overview Clear all action' >&2
    exit 1
}
systemui_overlay_badging="$($aapt dump badging "$systemui_overlay_apk")"
grep -Fq "package: name='com.remarkable.eink.systemui' versionCode='40'" \
    <<< "$systemui_overlay_badging" || {
    echo 'INVALID  SystemUI RRO package identity/version is stale' >&2
    exit 1
}
framework_resources="$android_output/system/framework/framework-res.apk"
ethernet_slot_id="$("$aapt2" dump resources "$framework_resources" |
    awk '/string\/status_bar_ethernet/ && !seen {print $2; seen=1}')"
systemui_exclusions="$("$aapt2" dump resources "$systemui_overlay_apk" |
    awk '/array\/config_statusBarIconsToExclude/{found=1; next}
         found == 1 && /\(array\) size=/{print; getline; print; found=2}')"
[[ "$ethernet_slot_id" =~ ^0x[0-9a-f]{8}$ ]] || {
    echo 'INVALID  framework Ethernet status slot could not be resolved' >&2
    exit 1
}
grep -Fq '(array) size=3' <<< "$systemui_exclusions"
grep -Fq "@$ethernet_slot_id" <<< "$systemui_exclusions" || {
    echo 'INVALID  built SystemUI RRO does not suppress the private Ethernet warning' >&2
    exit 1
}
launcher_overlay_badging="$($aapt dump badging "$launcher_overlay_apk")"
grep -Fq "package: name='com.remarkable.eink.launcher3' versionCode='37'" \
    <<< "$launcher_overlay_badging" || {
    echo 'INVALID  Launcher3 RRO package identity/version is stale' >&2
    exit 1
}
framework_overlay_badging="$($aapt dump badging "$framework_overlay_apk")"
grep -Fq "package: name='com.remarkable.eink.framework' versionCode='36'" \
    <<< "$framework_overlay_badging" || {
    echo 'INVALID  framework RRO package identity/version is stale' >&2
    exit 1
}
"$aapt2" dump resources "$framework_overlay_apk" |
    grep -F 'bool/config_use16BitTaskSnapshotPixelFormat' >/dev/null || {
    echo 'INVALID  framework RRO lacks RGB565 task snapshots' >&2
    exit 1
}
"$aapt2" dump resources "$launcher_overlay_apk" |
    grep -F 'bool/config_enableTaskSnapshotPreloading' >/dev/null || {
    echo 'INVALID  Launcher3 RRO lacks the snapshot-preload override' >&2
    exit 1
}
margin_notes_badging="$($aapt dump badging "$margin_notes_apk")"
grep -Fq "package: name='com.remarkable.marginnotes' versionCode='45'" \
    <<< "$margin_notes_badging" || {
    echo 'INVALID  Margin Notes package identity/version is stale' >&2
    exit 1
}
eink_metrics_badging="$($aapt dump badging "$eink_metrics_apk")"
grep -Fq "package: name='com.remarkable.eink.metrics' versionCode='37'" \
    <<< "$eink_metrics_badging" || {
    echo 'INVALID  E-Ink Metrics package identity/version is stale' >&2
    exit 1
}
for marker in display.getMetrics /dev/remarkable/control.sock \
              ghostDebtFlashes packetToAckNs android.intent.action.SCREEN_OFF \
              E-INK\ METRICS; do
    unzip -p "$eink_metrics_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Metrics lacks runtime marker: $marker" >&2
        exit 1
    }
done
grep -Fq 'motion_flash_debt_percent=' \
    "$workspace_root/host/include/rm_android/display_tuning.hpp"
grep -Fq 'finger_feedback_enabled=' \
    "$workspace_root/host/include/rm_android/display_tuning.hpp"
grep -Fq 'keep_wifi_awake_during_sleep=' \
    "$workspace_root/host/include/rm_android/display_tuning.hpp"
grep -Fq 'refresh_after_taps=' \
    "$workspace_root/host/include/rm_android/display_tuning.hpp"
grep -Fq 'fingerFeedbackEnabled' \
    "$workspace_root/host/src/androidd.cpp"
grep -Fq 'keepWifiAwakeDuringSleep' \
    "$workspace_root/host/src/androidd.cpp"
grep -Fq 'refreshAfterTaps' \
    "$workspace_root/host/src/androidd.cpp"
grep -Fq 'backend->finger_feedback' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'FullRefreshCause::tap_count' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'RM_DISPLAYD_GPU_FULL_ANIMATION_QUIET_MS' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'deferred_panel_settle_hold' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'large animation settle: exact composition requested' \
    "$workspace_root/host/src/displayd.cpp"
grep -Fq 'request.method == "display.setTuning"' \
    "$workspace_root/host/src/androidd.cpp"
wifi_tile_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/qs/tiles/InternetTile.java"
qs_host_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/qs/QSTileHost.java"
shade_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/shade/NotificationPanelViewController.java"
qs_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/shade/QuickSettingsController.java"
qs_tile_view_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/qs/tileimpl/QSTileViewImpl.kt"
notification_background_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/statusbar/notification/row/NotificationBackgroundView.java"
notification_wrapper_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/statusbar/notification/row/wrapper/NotificationViewWrapper.java"
status_bar_view_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/statusbar/phone/PhoneStatusBarView.java"
light_bar_controller_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/statusbar/phone/LightBarController.java"
status_bar_layout_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/res/layout/status_bar.xml"
systemui_dimens_source="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/res/values/dimens.xml"
systemui_manifest="$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/AndroidManifest.xml"
systemui_overlay_config="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/values/config.xml"
systemui_overlay_bools="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/values/bools.xml"
systemui_overlay_dimens="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/values/dimens.xml"
systemui_overlay_manifest="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/AndroidManifest.xml"
framework_overlay_dimens="$workspace_root/android/vendor/remarkable/ferrari/overlay/framework/res/values/dimens.xml"
framework_overlay_manifest="$workspace_root/android/vendor/remarkable/ferrari/overlay/framework/AndroidManifest.xml"
grep -Fq 'public static final String TILE_SPEC = "wifi";' "$wifi_tile_source" || {
    echo 'INVALID  SystemUI does not bind the direct Wi-Fi tile' >&2
    exit 1
}
grep -Fq 'mController.setWifiEnabled(enable);' "$wifi_tile_source" || {
    echo 'INVALID  Wi-Fi tile no longer toggles Wi-Fi directly' >&2
    exit 1
}
grep -Fq 'tiles.set(tiles.indexOf("internet"), "wifi");' "$qs_host_source" || {
    echo 'INVALID  existing Internet tiles are not migrated to Wi-Fi' >&2
    exit 1
}
grep -Fq '<string name="quick_settings_tiles_default" translatable="false">wifi,' \
    "$systemui_overlay_config" || {
    echo 'INVALID  Wi-Fi is not the default first quick-settings tile' >&2
    exit 1
}
grep -Fq '<string name="quick_settings_tiles_stock" translatable="false">wifi,' \
    "$systemui_overlay_config" || {
    echo 'INVALID  Wi-Fi is absent from the quick-settings tile editor' >&2
    exit 1
}
grep -Fq '<bool name="config_enableBinaryNotificationShade">true</bool>' \
    "$systemui_overlay_config" || {
    echo 'INVALID  Paper Pro binary notification shade is not enabled' >&2
    exit 1
}
for hidden_status_icon in status_bar_rotate status_bar_headset status_bar_ethernet; do
    grep -Fq "<item>@*android:string/$hidden_status_icon</item>" \
        "$systemui_overlay_config" || {
        echo "INVALID  SystemUI does not hide $hidden_status_icon" >&2
        exit 1
    }
done
grep -Fq '<bool name="config_navigation_bar_enable_auto_dim_no_visible_wallpaper">false</bool>' \
    "$systemui_overlay_bools" || {
    echo 'INVALID  e-ink navigation controls can still auto-dim to grey' >&2
    exit 1
}
grep -Fq 'if (!isBinaryShadeEnabled()) {' "$shade_source" || {
    echo 'INVALID  notification shade still publishes intermediate drag heights' >&2
    exit 1
}
grep -Fq 'if (!mPanelViewControllerLazy.get().isBinaryShadeEnabled()) {' "$qs_source" || {
    echo 'INVALID  quick settings still publishes intermediate drag heights' >&2
    exit 1
}
for reliable_shade_marker in \
        'final float binaryGestureStartY = mInitialExpandY;' \
        'mInitialExpandY = binaryGestureStartY;' \
        'mUpdateFlingOnLayout = expandNow && mPanelClosedOnDown' \
        'mView.postInvalidateOnAnimation();' \
        'intent.putExtra(EINK_SETTLED_REFRESH_EXTRA, true);' \
        'com.remarkable.eink.center.action.FULL_REFRESH'; do
    grep -Fq "$reliable_shade_marker" "$shade_source" || {
        echo "INVALID  binary shade lacks reliable endpoint behavior: $reliable_shade_marker" >&2
        exit 1
    }
done
# Closing must take a deliberate swipe, not touch slop: contact-onset jitter
# exceeds slop upwards, and on e-ink the freshly opened shade is not visible
# yet, so a slop-sized trigger closed it before the user ever saw it.
for jitter_proof_marker in \
        'float getBinaryShadeCollapseDistance()' \
        'h < -getBinaryShadeCollapseDistance()' \
        'deltaY >= -getBinaryShadeCollapseDistance();'; do
    grep -Fq "$jitter_proof_marker" "$shade_source" || {
        echo "INVALID  binary shade collapse is still slop-triggered: $jitter_proof_marker" >&2
        exit 1
    }
done
for qs_jitter_proof_marker in \
        '< -mPanelViewControllerLazy.get().getBinaryShadeCollapseDistance();' \
        '.getBinaryShadeCollapseDistance());'; do
    grep -Fq "$qs_jitter_proof_marker" "$qs_source" || {
        echo "INVALID  quick settings collapse is still slop-triggered: $qs_jitter_proof_marker" >&2
        exit 1
    }
done
for shade_regression_test in \
        'binaryShade_interceptKeepsOriginalGestureDistance' \
        'binaryShade_smallUpwardDragKeepsOpenShade' \
        'binaryShade_deliberateUpwardSwipeCollapsesOpenShade'; do
    grep -Fq "$shade_regression_test" \
        "$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/tests/src/com/android/systemui/shade/NotificationPanelViewControllerTest.java" || {
        echo "INVALID  binary shade lacks its regression test: $shade_regression_test" >&2
        exit 1
    }
done
grep -Fq 'internal const val PAPER_BORDER_WIDTH_PX = 2' "$qs_tile_view_source" || {
    echo 'INVALID  quick-settings tiles lack their 2 px ink border' >&2
    exit 1
}
grep -Fq 'background.setStroke(PAPER_BORDER_WIDTH_PX, INK)' "$qs_tile_view_source" || {
    echo 'INVALID  quick-settings tile state changes can erase the ink border' >&2
    exit 1
}
grep -Fq 'PAPER_CARD_BORDER_WIDTH_PX = 2.0f' "$notification_background_source" || {
    echo 'INVALID  notification cards lack their 2 px ink border' >&2
    exit 1
}
grep -Fq 'mBackground.setColorFilter(Color.WHITE, PorterDuff.Mode.SRC_ATOP)' \
    "$notification_background_source" || {
    echo 'INVALID  notification card backgrounds are not pinned to paper' >&2
    exit 1
}
grep -Fq '((TextView) view).setTextColor(Color.BLACK)' "$notification_wrapper_source" || {
    echo 'INVALID  notification RemoteViews are not pinned to ink text' >&2
    exit 1
}
grep -Fq '<item name="collapsed_status_bar_content_scale" format="float" type="dimen">1.0</item>' \
    "$systemui_dimens_source" || {
    echo 'INVALID  SystemUI lacks the safe default collapsed-bar scale' >&2
    exit 1
}
grep -Fq 'R.dimen.collapsed_status_bar_content_scale' "$status_bar_view_source" || {
    echo 'INVALID  collapsed status bar does not consume its scoped scale' >&2
    exit 1
}
python3 - "$status_bar_layout_source" <<'PY'
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

layout = Path(sys.argv[1])
root = ET.parse(layout).getroot()
android_id = "{http://schemas.android.com/apk/res/android}id"
by_id = {view.attrib.get(android_id): view for view in root.iter()}
start = by_id.get("@+id/status_bar_start_side_content")
end = by_id.get("@+id/status_bar_end_side_content")
if start is None or start.tag != "FrameLayout":
    raise SystemExit("INVALID  scaled start side changed its AOSP FrameLayout contract")
if end is None or end.tag != "com.android.keyguard.AlphaOptimizedLinearLayout":
    raise SystemExit("INVALID  scaled end side changed its AOSP LinearLayout contract")
scaled = [view for view in root.iter("view") if view.attrib.get("class") ==
          "com.android.systemui.statusbar.phone.PhoneStatusBarView$ScaledContentView"]
if len(scaled) != 2 or any(view.attrib.get(android_id) for view in scaled):
    raise SystemExit("INVALID  collapsed-bar scalers must be two anonymous inner wrappers")
PY
for status_bar_measure_marker in \
        'Math.round(MeasureSpec.getSize(measureSpec) / scale)' \
        'Math.ceil(mUnscaledMeasuredWidth * mContentScale)' \
        'content.setPivotX(0f)' \
        'content.setScaleX(mContentScale)'; do
    grep -Fq "$status_bar_measure_marker" "$status_bar_view_source" || {
        echo "INVALID  collapsed-bar wrapper lacks bounded scaling: $status_bar_measure_marker" >&2
        exit 1
    }
done
grep -Fq '<item name="collapsed_status_bar_content_scale" format="float" type="dimen">1.5</item>' \
    "$systemui_overlay_dimens" || {
    echo 'INVALID  Paper Pro collapsed status-bar contents are not enlarged by 50%' >&2
    exit 1
}
grep -Fq '<item name="status_bar_icon_drawing_alpha" format="fraction" type="dimen">100%</item>' \
    "$systemui_overlay_dimens" || {
    echo 'INVALID  opaque Paper Pro status-bar group can again become an HWUI alpha layer' >&2
    exit 1
}
grep -Fq 'white icons on our white replacement (some apps do exactly that).' \
    "$light_bar_controller_source" || {
    echo 'INVALID  opaque paper status bar again follows an app-provided background tint' >&2
    exit 1
}
grep -Fq 'true, false /* animate */);' "$light_bar_controller_source" || {
    echo 'INVALID  opaque paper status-bar icons are not pinned dark without animation' >&2
    exit 1
}
for status_bar_height in status_bar_height_default status_bar_height_portrait \
                         status_bar_height_landscape; do
    grep -Fq "<dimen name=\"$status_bar_height\">36dp</dimen>" \
        "$framework_overlay_dimens" || {
        echo "INVALID  Paper Pro $status_bar_height is not 36dp" >&2
        exit 1
    }
done
if grep -Fq 'name="quick_qs_offset_height"' "$framework_overlay_dimens"; then
    echo 'INVALID  collapsed-bar sizing leaks into the expanded Quick Settings layout' >&2
    exit 1
fi
grep -Fq 'android:versionCode="36"' "$framework_overlay_manifest" || {
    echo 'INVALID  framework RRO did not bump for the task-snapshot update' >&2
    exit 1
}
grep -Fq 'android:versionCode="40"' "$systemui_overlay_manifest" || {
    echo 'INVALID  SystemUI RRO did not bump for the Ethernet-slot exclusion' >&2
    exit 1
}
grep -Fq 'android:versionCode="50"' "$systemui_manifest" || {
    echo 'INVALID  minimal-wallpaper SystemUI did not bump beyond the prior copy' >&2
    exit 1
}
system_ui_badging="$("$aapt" dump badging "$system_ui_apk")"
grep -Fq "versionCode='50'" <<< "$system_ui_badging" || {
    echo 'INVALID  built SystemUI did not retain the stable-status-redraw version bump' >&2
    exit 1
}
"$aapt2" dump resources "$system_ui_apk" |
    grep -F 'bool/config_enableBinaryNotificationShade' >/dev/null || {
    echo 'INVALID  built SystemUI lacks the binary-shade resource' >&2
    exit 1
}
unzip -p "$system_ui_apk" 'classes*.dex' | strings |
    grep -F 'isBinaryShadeEnabled' >/dev/null || {
    echo 'INVALID  built SystemUI lacks binary-shade bytecode' >&2
    exit 1
}
unzip -p "$system_ui_apk" 'classes*.dex' | strings |
    grep -F 'applyPaperTextColors' >/dev/null || {
    echo 'INVALID  built SystemUI lacks paper-card bytecode' >&2
    exit 1
}
for systemui_runtime_marker in ScaledContentView \
                               com.remarkable.eink.center.action.FULL_REFRESH; do
    unzip -p "$system_ui_apk" 'classes*.dex' | strings |
        grep -F "$systemui_runtime_marker" >/dev/null || {
        echo "INVALID  built SystemUI lacks enlarged/reliable shade bytecode: $systemui_runtime_marker" >&2
        exit 1
    }
done
# The retired all-in-one MainActivity is absent from the manifest and R8 may
# remove it. Check the two supported entry points, not its obsolete controls.
for marker in 'session.switchToStock' 'SwitchToStockActivity' \
              'PowerMenuActivity'; do
    unzip -p "$companion_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  Paper Pro controls lacks a session launcher/control: $marker" >&2
        exit 1
    }
done
if unzip -p "$companion_apk" classes.dex | strings |
        grep -Eq 'session\.(get|set)Mode|Switch style:'; then
    echo 'INVALID  Paper Pro controls still exposes the removed switch-style selector' >&2
    exit 1
fi
# The switch entry shows the session-switching artwork immediately instead of
# a text card, so the tap and displayd's handoff frame read as one image.
"$aapt2" dump resources "$companion_apk" |
    grep -F 'drawable/session_switching' >/dev/null || {
    echo 'INVALID  Paper Pro controls lacks the immediate switching artwork' >&2
    exit 1
}
companion_version_code="$(sed -n \
    's/.*android:versionCode="\([0-9][0-9]*\)".*/\1/p' \
    "$workspace_root/android/vendor/remarkable/ferrari/companion/AndroidManifest.xml")"
if [[ ! "$companion_version_code" =~ ^[0-9]+$ ]] || \
        (( companion_version_code < 110 )); then
    echo 'INVALID  companion launcher cleanup did not bump versionCode above the installed copy' >&2
    exit 1
fi
grep -Fq 'android:name=".SwitchToStockActivity"' \
    "$workspace_root/android/vendor/remarkable/ferrari/companion/AndroidManifest.xml" || {
    echo 'INVALID  companion manifest lacks its dedicated home-screen switch activity' >&2
    exit 1
}
companion_badging="$("$aapt" dump badging "$companion_apk")"
grep -Fq "versionCode='$companion_version_code'" <<< "$companion_badging"
grep -Fq "launchable-activity: name='com.remarkable.android.SwitchToStockActivity'" \
    <<< "$companion_badging" || {
    echo 'INVALID  companion does not expose the dedicated reMarkable switch' >&2
    exit 1
}
if grep -Fq "launchable-activity: name='com.remarkable.android.MainActivity'" \
        <<< "$companion_badging"; then
    echo 'INVALID  superseded Paper Pro controls screen is still launchable' >&2
    exit 1
fi
grep -Fq "application-icon-160:'res/drawable/ic_paper_pro_controls.xml'" \
    <<< "$companion_badging" || {
    echo 'INVALID  Paper Pro controls still has a generic launcher icon' >&2
    exit 1
}
provision_badging="$("$aapt" dump badging "$provision_apk")"
grep -Fq "versionCode='41'" <<< "$provision_badging" || {
    echo 'INVALID  tablet-layout provisioner did not bump beyond the installed copy' >&2
    exit 1
}
grep -Fq '<integer name="config_customizedMaxCachedProcesses">8</integer>' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/framework/res/values/config.xml" || {
    echo 'INVALID  framework overlay does not cap disposable cached processes at eight' >&2
    exit 1
}
unzip -p "$provision_apk" 'classes*.dex' |
    grep -aF 'setProcessLimit' >/dev/null || {
    echo 'INVALID  provisioner does not enforce the cached-process limit at boot' >&2
    exit 1
}
grep -Fq 'android.permission.SET_PROCESS_LIMIT' \
    "$workspace_root/android/vendor/remarkable/ferrari/provision/AndroidManifest.xml" || {
    echo 'INVALID  provisioner lacks permission to enforce the process limit' >&2
    exit 1
}
settings_badging="$("$aapt" dump badging "$settings_apk")"
grep -Fq "versionCode='35'" <<< "$settings_badging" || {
    echo 'INVALID  tablet-layout Settings did not bump beyond the installed broker-aware copy' >&2
    exit 1
}
unzip -p "$settings_apk" 'classes*.dex' |
    grep -aF 'ro.vendor.remarkable.usb_broker' >/dev/null || {
    echo 'INVALID  Settings lacks the host-brokered USB policy' >&2
    exit 1
}
unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
    grep -aF '/dev/remarkable/android_usb' >/dev/null || {
    echo 'INVALID  services.jar lacks the brokered android_usb path' >&2
    exit 1
}
unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
    grep -aF 'Cannot read brokered USB state' >/dev/null || {
    echo 'INVALID  services.jar lacks live brokered USB-state observation' >&2
    exit 1
}
lmkd_connection_source="$aosp_root/frameworks/base/services/core/java/com/android/server/am/LmkdConnection.java"
lmkd_process_source="$aosp_root/frameworks/base/services/core/java/com/android/server/am/ProcessList.java"
lmkd_queue_source="$aosp_root/frameworks/base/services/core/java/com/android/server/am/LmkdProcCommandQueue.java"
lmkd_queue_test="$aosp_root/frameworks/base/services/tests/servicestests/src/com/android/server/am/LmkdProcCommandQueueTest.java"
grep -Fq 'LMKD_IO_TIMEOUT_MS = 250' "$lmkd_connection_source" || {
    echo 'INVALID  lmkd socket writes have no bounded kernel timeout' >&2
    exit 1
}
grep -Fq 'LMKD_REPLY_TIMEOUT_MS = 1000' "$lmkd_connection_source" || {
    echo 'INVALID  synchronous lmkd queries have no reply deadline' >&2
    exit 1
}
grep -Fq 'socket.setSoTimeout(LMKD_IO_TIMEOUT_MS)' "$lmkd_connection_source" || {
    echo 'INVALID  lmkd socket timeout is declared but not applied' >&2
    exit 1
}
if grep -Fq 'waitForConnection(3 * LMKD_RECONNECT_DELAY_MS)' "$lmkd_process_source"; then
    echo 'INVALID  ProcessList can still block an AMS lock holder waiting for lmkd' >&2
    exit 1
fi
grep -Fq 'LMKD_DRAIN_BATCH_SIZE = 64' "$lmkd_process_source" || {
    echo 'INVALID  lmkd process-command draining is not yield-bounded' >&2
    exit 1
}
grep -Fq 'DEFAULT_MAX_PENDING = 1024' "$lmkd_queue_source" || {
    echo 'INVALID  lmkd process-command queue is not memory-bounded' >&2
    exit 1
}
grep -Fq 'mPending.clear();' "$lmkd_queue_source" || {
    echo 'INVALID  lmkd queue overflow cannot collapse into an authoritative resync' >&2
    exit 1
}
grep -Fq 'overflowRequiresPurgedFullResync' "$lmkd_queue_test" || {
    echo 'INVALID  lmkd queue overflow/resync regression test is missing' >&2
    exit 1
}
for marker in \
    'Timed out waiting for lmkd reply; reconnecting' \
    'live processes after lmkd reconnect' \
    'LMKD command queue overflowed'; do
    unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
        grep -aF "$marker" >/dev/null || {
        echo "INVALID  services.jar lacks LMKD deadlock guard marker: $marker" >&2
        exit 1
    }
done
unzip -p "$provision_apk" classes.dex | grep -aF 'folio lid behavior' >/dev/null || {
    echo 'INVALID  E-ink provisioner lacks the preserved-data folio migration' >&2
    exit 1
}
unzip -p "$provision_apk" classes.dex | grep -aF 'two-pane Settings' >/dev/null || {
    echo 'INVALID  E-ink provisioner lacks the tablet Settings layout migration' >&2
    exit 1
}
grep -Fq 'if (!supportsMultiWindow() && !isEmbedded())' \
    "$aosp_root/frameworks/base/services/core/java/com/android/server/wm/TaskFragment.java" || {
    echo 'INVALID  low-RAM ActivityEmbedding compatibility fix is missing' >&2
    exit 1
}
grep -Fq 'testEmbeddedTaskFragmentKeepsMultiWindowWhenSystemMultiWindowDisabled' \
    "$aosp_root/frameworks/base/services/tests/wmtests/src/com/android/server/wm/TaskFragmentTest.java" || {
    echo 'INVALID  low-RAM ActivityEmbedding regression test is missing' >&2
    exit 1
}
grep -Fq '<bool name="config_lidControlsSleep">true</bool>' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/framework/res/values/config.xml" || {
    echo 'INVALID  framework overlay does not enable native SW_LID power policy' >&2
    exit 1
}
eink_center_badging="$("$aapt" dump badging "$eink_center_apk")"
bash "$workspace_root/scripts/verify-eink-center-apk.sh" \
    "$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2" "$eink_center_apk"
python3 "$workspace_root/scripts/verify-host-app-auth.py" \
    --aapt2 "$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2" \
    --android-output "$android_output"
eink_center_manifest="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/AndroidManifest.xml"
eink_center_version_code="$(sed -n \
    's/.*android:versionCode="\([0-9][0-9]*\)".*/\1/p' \
    "$eink_center_manifest")"
[[ "$eink_center_version_code" =~ ^[0-9]+$ ]] || {
    echo 'INVALID  E-Ink Center source manifest lacks a numeric versionCode' >&2
    exit 1
}
(( eink_center_version_code > 33 )) || {
    echo 'INVALID  E-Ink Center versionCode must stay above the platform SDK level' >&2
    exit 1
}
grep -Fq "versionCode='$eink_center_version_code'" <<< "$eink_center_badging" || {
    echo 'INVALID  built E-Ink Center lacks current render-mode versionCode' >&2
    exit 1
}
grep -Fq "application-icon-160:'res/drawable/ic_eink_center.xml'" \
    <<< "$eink_center_badging" || {
    echo 'INVALID  E-Ink Center still has a generic launcher icon' >&2
    exit 1
}
for marker in 'FAST_INK_TOGGLE' 'ink.renew' 'commitMode' 'settledFullRefresh' \
              'keepWifiAwakeDuringSleep' 'eink-center'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks required runtime marker: $marker" >&2
        exit 1
    }
done
for marker in 'color_full_gpu_ghost' 'Color, clean' \
              'reader-refresh-pages:' 'reader_pages'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks GPU-clean selector: $marker" >&2
        exit 1
    }
done
for marker in 'PEN_REFRESH_TOGGLE' 'remarkable_pen_refresh_active' \
              'ink.penRefresh' 'pen refresh toggle was refused' \
              'SHOW_QUICK_MODE'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks pen-refresh arbitration: $marker" >&2
        exit 1
    }
done
grep -Fq "uses-permission: name='android.permission.FORCE_STOP_PACKAGES'" \
    <<< "$eink_center_badging" || {
    echo 'INVALID  E-Ink Center cannot enforce its background-app budget' >&2
    exit 1
}
for marker in 'background-app-limit' 'force-stopped background app' \
              'rebuilt background-app MRU'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks background-app policy: $marker" >&2
        exit 1
    }
done
retention_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayModeService.java"
for marker in 'UserHandle.getAppId(application.uid) < Process.FIRST_APPLICATION_UID' \
              'ApplicationInfo.FLAG_SYSTEM' 'ApplicationInfo.FLAG_PERSISTENT' \
              'packages.length == 1' 'homePackages.contains(packageName)' \
              'Settings.Secure.DEFAULT_INPUT_METHOD' 'candidate.equals(liveTop)'; do
    grep -Fq "$marker" "$retention_source" || {
        echo "INVALID  background-app policy lacks safety gate: $marker" >&2
        exit 1
    }
done
for marker in 'foregroundLaunchGrace.noteMovedToFront' \
              'foregroundLaunchGrace.resolveTop(top)' \
              'handler.postDelayed(appRetentionGraceExpiry, delayMs)' \
              'handler.removeCallbacks(appRetentionGraceExpiry)' \
              'rechecking background-app budget after launch grace'; do
    grep -Fq "$marker" "$retention_source" || {
        echo "INVALID  background-app grace repair is missing: $marker" >&2
        exit 1
    }
done
if grep -Fq 'lastForegroundSeenNs' "$retention_source"; then
    echo 'INVALID  background-app policy restored blanket recent-app grace' >&2
    exit 1
fi
grep -Fq 'android:id="@+id/background_app_limit"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_eink_settings.xml" || {
    echo 'INVALID  E-Ink Center lacks the 0-3 background-app setting' >&2
    exit 1
}
settings_layout="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_eink_settings.xml"
eink_center_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/EinkCenterActivity.java"
mode_store_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/ModeStore.java"
home_shortcut_store="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/HomeShortcutStore.java"
ink_launcher_activity="$workspace_root/android/vendor/remarkable/ferrari/launcher/src/com/remarkable/inklauncher/HomeActivity.java"
eink_settings_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/EinkSettingsActivity.java"
for source_marker in \
    "$eink_center_source:store.setDefaultProfile(profile)" \
    "$eink_center_source:store.defaultProfile()" \
    "$mode_store_source:void setDefaultProfile(DisplayProfile input)" \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/values/strings.xml:<string name=\"default_row\">All apps</string>"; do
    source="${source_marker%%:*}"
    marker="${source_marker#*:}"
    grep -Fq "$marker" "$source" || {
        echo "INVALID  E-Ink Center lacks all-apps default profile: $marker" >&2
        exit 1
    }
done
for marker in 'android:id="@+id/finger_feedback"' \
              '@string/finger_feedback_explainer'; do
    grep -Fq "$marker" "$settings_layout" || {
        echo "INVALID  E-Ink Center lacks finger-feedback UI: $marker" >&2
        exit 1
    }
done
grep -Fq "uses-permission: name='android.permission.WRITE_SECURE_SETTINGS'" \
    <<< "$eink_center_badging" || {
    echo 'INVALID  E-Ink Center cannot store device-wide home shortcuts' >&2
    exit 1
}
for key in remarkable_home_clock_component remarkable_home_calendar_component; do
    grep -Fq "\"$key\"" "$home_shortcut_store" || {
        echo "INVALID  E-Ink Center lacks home shortcut key: $key" >&2
        exit 1
    }
    grep -Fq "\"$key\"" "$ink_launcher_activity" || {
        echo "INVALID  InkLauncher does not consume home shortcut key: $key" >&2
        exit 1
    }
done
for marker in 'Intent.ACTION_PICK_ACTIVITY' \
              'Intent.EXTRA_INTENT, HomeShortcutStore.launcherQuery()' \
              'homeShortcuts.set(key, selected, fallback)' \
              'homeShortcuts.reset(key)' \
              'refreshHomeShortcutControls()'; do
    grep -Fq "$marker" "$eink_settings_source" || {
        echo "INVALID  E-Ink Center home shortcut UI lacks marker: $marker" >&2
        exit 1
    }
done
for marker in 'Settings.Secure.putString' \
              'Intent.FLAG_INCLUDE_STOPPED_PACKAGES' \
              'candidate.equals(new ComponentName(activity.packageName, activity.name))'; do
    grep -Fq "$marker" "$home_shortcut_store" || {
        echo "INVALID  E-Ink Center home shortcut storage lacks marker: $marker" >&2
        exit 1
    }
done
for marker in 'FINGER_FEEDBACK_ENABLED' 'fingerFeedbackEnabled' \
              'KEEP_WIFI_AWAKE_DURING_SLEEP' 'keepWifiAwakeDuringSleep'; do
    grep -Fq "$marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/TuningStore.java" || {
        echo "INVALID  E-Ink Center does not persist global tuning: $marker" >&2
        exit 1
    }
done
profile_pane_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/ProfilePane.java"
for marker in 'new ModeCards(' 'profile.mode = mode' \
              'listener.onProfileChanged(profile.copy())'; do
    grep -Fq "$marker" "$profile_pane_source" || {
        echo "INVALID  all-apps render-mode editor is not wired: $marker" >&2
        exit 1
    }
done
for marker in 'EinkQuickMode' 'request-to-window' 'direct picker mode' \
              'settled full clean requested' 'full-panel clean for'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks the task-less quick-mode path: $marker" >&2
        exit 1
    }
done
for marker in 'eink.setColorAdjustment' 'Image brightness'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks per-app colour adjustment: $marker" >&2
        exit 1
    }
done
for marker in 'auto-refresh-enabled:' 'auto-refresh-seconds:' 'update-delay-enabled:' \
              'animation-detect-enabled:' 'animation-area-percent:' \
              'refresh-after-taps:' 'monoFlatten' 'setAppBehavior'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks full per-app profiles: $marker" >&2
        exit 1
    }
done
profile_layout="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/pane_profile.xml"
for marker in 'android:id="@+id/waveform_cards"' \
              'android:id="@+id/pen_flatten"' \
              'android:id="@+id/refresh_idle"' \
              'android:id="@+id/refresh_pages"' \
              'android:id="@+id/preset_reader"'; do
    grep -Fq "$marker" \
        "$profile_layout" || {
        echo "INVALID  E-Ink Center lacks per-app profile UI: $marker" >&2
        exit 1
    }
done
grep -Fq 'android:id="@+id/quick_tab_color"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_quick_mode.xml"
for marker in 'android:id="@+id/quick_tab_refresh"' \
              'android:id="@+id/refresh_scope"' \
              'android:id="@+id/refresh_animation"' \
              'android:id="@+id/refresh_taps"' \
              'android:id="@+id/refresh_delay"' \
              'android:id="@+id/quick_revert"'; do
    grep -Fq "$marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_quick_mode.xml" || {
        echo "INVALID  E-Ink Center lacks per-app quick settings UI: $marker" >&2
        exit 1
    }
done
grep -Fq 'ColorProfileStore' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/EinkCenterActivity.java"
grep -Fq "'versionCode=$eink_center_version_code'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
    echo 'INVALID  device smoke test expects a stale E-Ink Center versionCode' >&2
    exit 1
}
grep -Fq "    \"\$systemui_overlay_package\" 'versionCode=40'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
    echo 'INVALID  device smoke test expects a stale SystemUI RRO versionCode' >&2
    exit 1
}
# shellcheck disable=SC2016 # The first entry is an asserted literal shell fragment.
for ethernet_smoke_marker in \
        'status_bar_icon_exclusions="$($runtime exec "$container" /system/bin/cmd overlay lookup' \
        "check 'private Android Ethernet bridge icon excluded' contains"; do
    grep -Fq "$ethernet_smoke_marker" \
        "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
        echo "INVALID  device smoke test lacks live Ethernet exclusion check: $ethernet_smoke_marker" >&2
        exit 1
    }
done
display_mode_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayMode.java"
display_mode_service_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayModeService.java"
if grep -Eq 'usesConditionedCleanup|CONDITIONED_FOREGROUND_RECHECK_COUNT|scheduleConditionedForegroundRechecks' \
        "$display_mode_source" "$display_mode_service_source"; then
    echo 'INVALID  retired Color clean #1-#5 behavior remains live in E-Ink Center' >&2
    exit 1
fi
if grep -Fq 'applyAndroidGrayscale' "$display_mode_service_source"; then
    echo 'INVALID  process-global Android grayscale switching is live' >&2
    exit 1
fi
for marker in 'retireLegacyAndroidGrayscale()' \
              'LEGACY_GRAYSCALE_ENABLED' \
              'retired stale Android grayscale override'; do
    grep -Fq "$marker" "$display_mode_service_source" || {
        echo "INVALID  stale Android grayscale migration is missing: $marker" >&2
        exit 1
    }
done
for declaration in \
    'MONO_FAST("mono_fast", "Monochrome, fast")' \
    'MONO_QUALITY("mono_quality", "Monochrome, clean")' \
    'COLOR("color", "Color, flicker-reduced")' \
    'COLOR_FULL_GPU_GHOST("color_full_gpu_ghost", "Color, clean")'; do
    grep -Fq "$declaration" "$display_mode_source" || {
        echo "INVALID  E-Ink Center mode declaration missing: $declaration" >&2
        exit 1
    }
done
if grep -Fq 'AUTO(' "$display_mode_source"; then
    echo 'INVALID  retired Auto mode remains selectable in E-Ink Center' >&2
    exit 1
fi
for marker in 'observedMainProcessPids' 'mainProcessPid' \
              'HostControl.setForegroundMode(mode.wire, coldStart,' \
              'HostControl.noteForegroundTransition(mode.wire)' \
              'foregroundLaunchEdge' 'foregroundComponentEdge' \
              'componentChanged' 'flattenToShortString'; do
    grep -Fq "$marker" "$retention_source" || {
        echo "INVALID  E-Ink Center lacks process-lifetime launch evidence: $marker" >&2
        exit 1
    }
done
for marker in 'cold_start' 'cold process' 'warm process' 'activity_edge' \
              'component_edge' 'component edge' 'transition_edge' \
              'early foreground-task transition'; do
    unzip -p "$eink_center_apk" classes.dex | grep -aF "$marker" >/dev/null || {
        echo "INVALID  E-Ink Center APK lacks process-lifetime launch signaling: $marker" >&2
        exit 1
    }
done
color_editor_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/ColorProfileEditor.java"
for marker in 'R.string.color_reset' 'R.string.color_slider_reset' \
              'profile.set(binding.key, binding.neutral)' \
              'listener.onChanged(profile.copy(), true)'; do
    grep -Fq "$marker" "$color_editor_source" || {
        echo "INVALID  E-Ink Center lacks color reset behavior: $marker" >&2
        exit 1
    }
done
for marker in 'name="color_reset"' 'name="color_slider_reset"' \
              'name="color_slider_reset_description"'; do
    grep -Fq "$marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/values/strings.xml" || {
        echo "INVALID  E-Ink Center lacks color reset resource: $marker" >&2
        exit 1
    }
done
quick_mode_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java"
quick_mode_styles="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/values/styles.xml"
display_mode_service_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayModeService.java"
grep -Fq 'TYPE_APPLICATION_OVERLAY' "$quick_mode_source" || {
    echo 'INVALID  quick-mode picker is no longer a task-less overlay' >&2
    exit 1
}
for marker in 'setWindowAnimations(R.style.Animation_EinkNone)' \
              'params.windowAnimations = R.style.Animation_EinkNone' \
              'snapToFinalState(decor)' 'snapToFinalState(root)'; do
    grep -Fq "$marker" "$quick_mode_source" || {
        echo "INVALID  quick-mode picker lacks motion-free attach marker: $marker" >&2
        exit 1
    }
done
if grep -Fq 'params.windowAnimations = 0' "$quick_mode_source"; then
    echo 'INVALID  quick-mode picker restored implicit/default window animation policy' >&2
    exit 1
fi
for marker in '<style name="Animation_EinkNone">' \
              '<item name="android:windowEnterAnimation">@null</item>' \
              '<item name="android:windowExitAnimation">@null</item>' \
              '<item name="android:windowShowAnimation">@null</item>' \
              '<item name="android:windowHideAnimation">@null</item>' \
              '<item name="android:windowAnimationStyle">@style/Animation_EinkNone</item>' \
              '<item name="android:windowElevation">0dp</item>'; do
    grep -Fq "$marker" "$quick_mode_styles" || {
        echo "INVALID  quick-mode theme lacks motion-free marker: $marker" >&2
        exit 1
    }
done
grep -Fq 'android:layout_height="wrap_content"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_quick_mode.xml" || {
    echo 'INVALID  quick-mode picker no longer bounds its composition surface' >&2
    exit 1
}
grep -Fq 'android:columnCount="2"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_quick_mode.xml" || {
    echo 'INVALID  quick-mode picker no longer uses a two-column mode grid' >&2
    exit 1
}
mode_cards_source="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/ModeCards.java"
for marker in 'inflater.inflate(R.layout.mode_card' 'final int column = index % 2' \
              'params.columnSpec = GridLayout.spec(column, 1f)'; do
    grep -Fq "$marker" "$mode_cards_source" || {
        echo "INVALID  quick-mode cards lost their compact two-column layout: $marker" >&2
        exit 1
    }
done
grep -Fq '<item name="android:background">@drawable/quick_mode_tab</item>' \
    "$quick_mode_styles" || {
    echo 'INVALID  quick-mode tab controls look like mode cards again' >&2
    exit 1
}
grep -Fq 'lockInitialWindowGeometry' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java" || {
    echo 'INVALID  quick-mode picker can again submit two opening geometries' >&2
    exit 1
}
grep -Fq 'params.height = windowHeight;' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java" || {
    echo 'INVALID  quick-mode picker no longer locks its first window height' >&2
    exit 1
}
grep -Fq 'detail.setText(detailFor(mode));' "$mode_cards_source" || {
    echo 'INVALID  quick-mode buttons lack their one-line explanations' >&2
    exit 1
}
quick_mode_layout_dump="$($aapt dump xmltree \
    "$eink_center_apk" res/layout/activity_quick_mode.xml)"
if ! grep -Fq 'E: GridLayout' <<< "$quick_mode_layout_dump"; then
    echo 'INVALID  built E-Ink Center lacks the two-column mode grid' >&2
    exit 1
fi
if ! grep -Eq 'android:columnCount.*0x2$' <<< "$quick_mode_layout_dump"; then
    echo 'INVALID  built E-Ink Center lacks the two-column mode grid' >&2
    exit 1
fi
mode_card_dump="$($aapt dump xmltree \
    "$eink_center_apk" res/layout/mode_card.xml)"
if [[ "$(grep -c 'E: TextView' <<< "$mode_card_dump")" -lt 3 ]] || \
        ! grep -Fq 'android:clickable' <<< "$mode_card_dump"; then
    echo 'INVALID  built E-Ink Center lacks compact mode cards' >&2
    exit 1
fi
grep -Fq 'private static void dismissWithRefresh' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java" || {
    echo 'INVALID  quick-mode selection no longer repairs its dismissed region' >&2
    exit 1
}
grep -Fq 'dismissWithRefresh(owner, "selection", selectionStartedMs);' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java" || {
    echo 'INVALID  quick-mode selection can again disappear without a panel update' >&2
    exit 1
}
for marker in 'next.setOnCancelListener' \
              'requestEndpointClean(reason, dismissedAtMs, dismissedRegion)' \
              'requestEndpointClean("open", requestedAtMs, sheetRegion)' \
              'new Rect(activeRegion)' \
              'dismissForExternalRefresh()' \
              'DisplayModeService.refreshOverlayFull(reason, activityRegion)'; do
    grep -Fq "$marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java" || {
        echo "INVALID  quick-mode endpoint clean is incomplete: $marker" >&2
        exit 1
    }
done
grep -Fq 'HostControl.settledFullRefresh(activityRegion, 700)' \
        "$display_mode_service_source" || {
    echo 'INVALID  quick-mode clean is no longer signaled before its HWC endpoint' >&2
    exit 1
}
if grep -Fq 'refreshOverlayRegion' \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/QuickModeOverlay.java"; then
    echo 'INVALID  quick-mode overlay reverted to a non-cleaning regional waveform' >&2
    exit 1
fi
if grep -Fq 'startActivity(' \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/NavButtonReceiver.java"; then
    echo 'INVALID  navbar quick-mode press reintroduced Activity/task churn' >&2
    exit 1
fi
for apk_marker in \
        "$launcher_apk:FAST_INK_TOGGLE" \
        "$launcher_apk:remarkable_fast_ink_active" \
        "$system_ui_apk:FAST_INK_TOGGLE" \
        "$system_ui_apk:eink_fast_ink"; do
    apk="${apk_marker%:*}"
    marker="${apk_marker##*:}"
    unzip -p "$apk" 'classes*.dex' | grep -aF "$marker" >/dev/null || {
        echo "INVALID  $(basename "$apk") lacks universal fast-ink navigation: $marker" >&2
        exit 1
    }
done
for apk_marker in \
        "$launcher_apk:PEN_REFRESH_TOGGLE" \
        "$launcher_apk:remarkable_pen_refresh_active" \
        "$system_ui_apk:PEN_REFRESH_TOGGLE" \
        "$system_ui_apk:eink_pen_refresh"; do
    apk="${apk_marker%:*}"
    marker="${apk_marker##*:}"
    unzip -p "$apk" 'classes*.dex' | grep -aF "$marker" >/dev/null || {
        echo "INVALID  $(basename "$apk") lacks pen-refresh navigation: $marker" >&2
        exit 1
    }
done
for apk_marker in \
        "$launcher_apk:com.remarkable.marginnotes.action.TOGGLE" \
        "$launcher_apk:remarkable_margin_notes_active" \
        "$system_ui_apk:com.remarkable.marginnotes.action.TOGGLE" \
        "$system_ui_apk:margin_notes"; do
    apk="${apk_marker%:*}"
    marker="${apk_marker##*:}"
    unzip -p "$apk" 'classes*.dex' | grep -aF "$marker" >/dev/null || {
        echo "INVALID  $(basename "$apk") lacks margin-note navigation: $marker" >&2
        exit 1
    }
done
grep -Fq 'android.permission.WRITE_SECURE_SETTINGS' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/AndroidManifest.xml"
grep -Fq 'EINK_FAST_INK = "eink_fast_ink"' \
    "$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarInflaterView.java"
grep -Fq 'EINK_PEN_REFRESH = "eink_pen_refresh"' \
    "$workspace_root/worktrees/aosp13/frameworks/base/packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarInflaterView.java"
grep -Fq 'FAST_INK_TOGGLE' \
    "$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/launcher3/taskbar/NavbarButtonsViewController.java"
grep -Fq 'PEN_REFRESH_TOGGLE' \
    "$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/launcher3/taskbar/NavbarButtonsViewController.java"
launcher_nav_controller="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/launcher3/taskbar/NavbarButtonsViewController.java"
launcher_manifest="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/AndroidManifest.xml"
launcher_taskbar_layout="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/res/layout/taskbar.xml"
launcher_transient_layout="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/res/layout/transient_taskbar.xml"
launcher_taskbar_colors="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/res/values/colors.xml"
launcher_taskbar_renderer="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/launcher3/taskbar/TaskbarBackgroundRenderer.kt"
launcher_overview_actions_layout="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/res/layout/overview_actions_container.xml"
launcher_overview_actions_source="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/quickstep/views/OverviewActionsView.java"
launcher_recents_source="$workspace_root/worktrees/aosp13/packages/apps/Launcher3/quickstep/src/com/android/quickstep/views/RecentsView.java"
systemui_nav_config="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/values/config.xml"
grep -Fq 'android:versionCode="39"' "$launcher_manifest" || {
    echo 'INVALID  Launcher3 taskbar update did not bump versionCode above the base copy' >&2
    exit 1
}
grep -Fq 'android:id="@+id/action_clear_all"' "$launcher_overview_actions_layout" || {
    echo 'INVALID  Launcher3 overview lacks a fixed Clear all action' >&2
    exit 1
}
grep -Fq 'recentsView.dismissAllTasks()' "$launcher_overview_actions_source" || {
    echo 'INVALID  Launcher3 Clear all action is not wired to RecentsView' >&2
    exit 1
}
grep -Fq 'public void dismissAllTasks()' "$launcher_recents_source" || {
    echo 'INVALID  Launcher3 does not expose its shared task-dismissal path' >&2
    exit 1
}
grep -Fq 'mEinkButtonContainer = mNavButtonsView.findViewById(R.id.start_nav_buttons)' \
    "$launcher_nav_controller"
grep -Fq 'addEinkButton(mEinkButtonContainer, true)' "$launcher_nav_controller"
grep -Fq 'addPenRefreshButton(mEinkButtonContainer)' "$launcher_nav_controller"
grep -Fq 'addFastInkButton(mEinkButtonContainer)' "$launcher_nav_controller"
grep -Fq 'addEinkButton(mEinkButtonContainer, false)' "$launcher_nav_controller"
grep -Fq 'addMarginNotesButton(mEinkButtonContainer)' "$launcher_nav_controller"
grep -Fq 'einkButtonParams.setMarginStart(navMarginEnd)' "$launcher_nav_controller"
grep -Fq '<color name="taskbar_nav_icon_dark_color">#000000</color>' "$launcher_taskbar_colors"
grep -Fq 'paint.color = Color.WHITE' "$launcher_taskbar_renderer" || {
    echo 'INVALID  Launcher3 taskbar renderer is not pinned to pure paper white' >&2
    exit 1
}
for contrast_or_refresh_marker in \
        'getNavbarBackgroundAlpha()' \
        'getNavbarBackgroundAlpha().value = 1' \
        'final int iconColor = mDarkIconColor' \
        'ACTION_HOME_SETTLED' \
        'refresh.putExtra("settled", true)' \
        'forwarded settled InkLauncher full refresh'; do
    grep -Fq "$contrast_or_refresh_marker" "$launcher_nav_controller" || {
        echo "INVALID  Launcher3 lacks navigation contrast/home refresh: $contrast_or_refresh_marker" >&2
        exit 1
    }
done
for home_manifest_marker in \
        'com.android.launcher3.permission.REQUEST_EINK_REFRESH' \
        "NavbarButtonsViewController\$HomeSettledReceiver" \
        'com.remarkable.inklauncher.action.HOME_SETTLED'; do
    grep -Fq "$home_manifest_marker" "$launcher_manifest" || {
        echo "INVALID  Launcher3 manifest lacks protected home refresh bridge: $home_manifest_marker" >&2
        exit 1
    }
done
ink_launcher_manifest="$workspace_root/android/vendor/remarkable/ferrari/launcher/AndroidManifest.xml"
grep -Fq 'android:versionCode="42"' "$ink_launcher_manifest"
grep -Fq 'com.android.launcher3.permission.REQUEST_EINK_REFRESH' "$ink_launcher_manifest"
ink_launcher_preferred="$(sed -n '/<preferred>/,/<\/preferred>/p' "$ink_launcher_manifest")"
for preferred_marker in \
        'android.intent.action.MAIN' \
        'android.intent.category.HOME' \
        'android.intent.category.DEFAULT'; do
    grep -Fq "$preferred_marker" <<< "$ink_launcher_preferred" || {
        echo "INVALID  InkLauncher lacks first-boot HOME preference: $preferred_marker" >&2
        exit 1
    }
done
ink_launcher_badging="$($aapt dump badging "$ink_launcher_apk")"
grep -Fq "package: name='com.remarkable.inklauncher' versionCode='42'" \
    <<< "$ink_launcher_badging" || {
    echo 'INVALID  built InkLauncher package identity/version is stale' >&2
    exit 1
}
python3 - "$workspace_root/android/vendor/remarkable/ferrari/launcher/src/com/remarkable/inklauncher/AppOrderStore.java" <<'PY'
import pathlib
import re
import sys

source = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
block = re.search(r"DEFAULT_ORDER\s*=\s*Collections\.unmodifiableList\(Arrays\.asList\((.*?)\)\);",
                  source, re.S)
if not block:
    raise SystemExit("INVALID  InkLauncher has no immutable default component order")
actual = re.findall(r'"([^"]+)"', block.group(1))
expected = [
    "com.remarkable.android/.SwitchToStockActivity",
    "com.remarkable.eink.center/.EinkCenterActivity",
    "com.remarkable.eink.metrics/.MetricsActivity",
    "com.remarkable.eink.center/.StandbyActivity",
    "com.remarkable.inkpad/.DrawActivity",
    "com.remarkable.marginnotes/.MarginNotesActivity",
    "com.android.settings/.Settings",
    "com.remarkable.appstarter/.InstallFdroid",
    "com.remarkable.appstarter/.InstallEinkBro",
    "com.android.calendar/.AllInOneActivity",
    "com.android.deskclock/.DeskClock",
    "com.android.contacts/.activities.PeopleActivity",
    "com.android.documentsui/.LauncherActivity",
    "com.android.quicksearchbox/.SearchActivity",
    "org.chromium.webview_shell/.WebViewBrowserActivity",
    "dev.imranr.obtainium/.MainActivity",
]
if actual != expected:
    raise SystemExit(f"INVALID  InkLauncher default order differs: {actual!r}")
print("OK       InkLauncher default component order")
PY
for page_store_marker in \
        'private static final String PAGES_KEY = "icon_pages_v2"' \
        'PageLayout restorePages(List<AppEntry> entries, int pageCapacity)' \
        'void savePages(List<List<AppEntry>> pages, int homePage)' \
        '.remove(ORDER_KEY).remove(PAGES_KEY)'; do
    grep -Fq "$page_store_marker" \
        "$workspace_root/android/vendor/remarkable/ferrari/launcher/src/com/remarkable/inklauncher/AppOrderStore.java" || {
        echo "INVALID  InkLauncher lacks persistent page layout: $page_store_marker" >&2
        exit 1
    }
done
ink_launcher_xmltree="$($aapt dump xmltree "$ink_launcher_apk" AndroidManifest.xml)"
grep -Fq 'E: preferred' <<< "$ink_launcher_xmltree" || {
    echo 'INVALID  built InkLauncher lacks its first-boot preferred HOME filter' >&2
    exit 1
}
# Swipe-down anywhere on the home surface opens the shade; the 36dp bar alone
# is a five-millimetre target and pulls that start below it went nowhere.
grep -Fq 'android.permission.EXPAND_STATUS_BAR' "$ink_launcher_manifest" || {
    echo 'INVALID  InkLauncher cannot expand the status bar' >&2
    exit 1
}
for shade_pull_marker in \
        'statusBar.expandNotificationsPanel();' \
        'dy > shadePullDistancePx && dy > 2f * Math.abs(dx)' \
        'Intent.FLAG_INCLUDE_STOPPED_PACKAGES' \
        'clock.setOnClickListener(view -> launchClock())' \
        'launchHomeShortcut(CLOCK_COMPONENT_SETTING, CLOCK_PACKAGE, "Clock")' \
        'date.setOnClickListener(view -> launchCalendar())' \
        'launchHomeShortcut(CALENDAR_COMPONENT_SETTING, CALENDAR_PACKAGE, "Calendar")' \
        'Settings.Secure.getString(getContentResolver(), setting)' \
        'candidate.equals(new ComponentName(' \
        'source.startDragAndDrop(' \
        'homeRoot.setOnDragListener(this::onHomeDrag)' \
        'x >= homeRoot.getWidth() - dragEdgeWidthPx' \
        'showAdjacentDragPage(direction)' \
        'order.savePages(pages, homePage)' \
        'showPage(homePage)'; do
    grep -Fq "$shade_pull_marker" "$ink_launcher_activity" || {
        echo "INVALID  InkLauncher lacks the shade pull gesture: $shade_pull_marker" >&2
        exit 1
    }
done
for settled_home_marker in \
        'contentLoading || rearranging || refreshCompletedForResume' \
        'stoppedSinceRefresh' \
        'final boolean pageChanged = page != homePage' \
        'mainHandler.postDelayed(settledFullRefresh, FULL_REFRESH_SETTLE_MS)' \
        'com.remarkable.inklauncher.action.HOME_SETTLED' \
        'home settled; requested one full refresh'; do
    grep -Fq "$settled_home_marker" "$ink_launcher_activity" || {
        echo "INVALID  InkLauncher lacks settled full refresh: $settled_home_marker" >&2
        exit 1
    }
done
grep -Fq '<color name="taskbar_background">#ffffffff</color>' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/launcher3/res/values/colors.xml" || {
    echo 'INVALID  Launcher3 taskbar background is not pinned to pure paper white' >&2
    exit 1
}
grep -Fq '<color name="taskbar_nav_icon_light_color">#ff000000</color>' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/launcher3/res/values/colors.xml" || {
    echo 'INVALID  Launcher3 taskbar foreground is not pinned to pure black' >&2
    exit 1
}
grep -Fq 'android:versionCode="37"' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/launcher3/AndroidManifest.xml" || {
    echo 'INVALID  Launcher3 snapshot-preload overlay did not bump versionCode' >&2
    exit 1
}
if grep -Eq 'add(Eink|PenRefresh|FastInk|MarginNotes)Button\((mNavButtonContainer|navContainer)' \
        "$launcher_nav_controller"; then
    echo 'INVALID  Launcher3 still interleaves custom and stock navigation buttons' >&2
    exit 1
fi
for layout in "$launcher_taskbar_layout" "$launcher_transient_layout"; do
    grep -Fq 'android:id="@+id/start_nav_buttons"' "$layout"
    grep -A6 -F 'android:id="@+id/end_nav_buttons"' "$layout" | \
        grep -Fq 'android:layout_gravity="end"'
done
grep -Fq 'eink_refresh[1WC],eink_pen_refresh[1WC],eink_fast_ink[1WC],eink_mode[1WC],margin_notes[1WC];;back[1WC],home[1WC],recent[1WC]' \
    "$systemui_nav_config"
for qualifier in values-sw600dp values-sw900dp; do
    qualified_nav_config="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/$qualifier/config.xml"
    require_file "$qualified_nav_config"
    grep -Fq 'eink_refresh[1WC],eink_pen_refresh[1WC],eink_fast_ink[1WC],eink_mode[1WC],margin_notes[1WC];;back[1WC],home[1WC],recent[1WC]' \
        "$qualified_nav_config"
done
move_nav_config="$workspace_root/android/vendor/remarkable/ferrari/overlay/systemui/res/values-sw372dp/config.xml"
require_file "$move_nav_config"
grep -Fq 'eink_refresh[1WC],eink_mode[1WC],eink_fast_ink[1WC];;back[1WC],home[1WC],recent[1WC]' \
    "$move_nav_config" || {
    echo 'INVALID  Paper Pro Move navbar does not expose exactly refresh, E-Ink Center and fast ink' >&2
    exit 1
}
unzip -p "$launcher_apk" resources.arsc | grep -aF 'start_nav_buttons' >/dev/null || {
    echo 'INVALID  Launcher3 APK lacks the separate start-side e-ink container' >&2
    exit 1
}
for apk_marker in \
        "$launcher_apk:forwarded settled InkLauncher full refresh" \
        "$ink_launcher_apk:home settled; requested one full refresh"; do
    apk="${apk_marker%%:*}"
    marker="${apk_marker#*:}"
    unzip -p "$apk" 'classes*.dex' | grep -aF "$marker" >/dev/null || {
        echo "INVALID  $(basename "$apk") lacks settled-home runtime marker: $marker" >&2
        exit 1
    }
done
grep -Fq '<integer name="taskbar_nav_button_count">8</integer>' \
    "$workspace_root/android/vendor/remarkable/ferrari/overlay/launcher3/res/values/integers.xml"
for icon in ic_nav_fast_ink.xml ic_nav_fast_ink_off.xml ic_nav_fast_ink_on.xml \
            ic_nav_pen_refresh.xml ic_nav_pen_refresh_off.xml ic_nav_pen_refresh_on.xml; do
    require_file "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/drawable/$icon"
done
grep -Fq "name='com.remarkable.eink.center.StandbyActivity'  label='Standby Screen' icon='res/drawable/ic_standby_screen.xml'" \
    <<< "$eink_center_badging" || {
    echo 'INVALID  Standby Screen does not advertise its own launcher icon' >&2
    exit 1
}
grep -Fq "android:versionCode=\"$eink_center_version_code\"" \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/AndroidManifest.xml" || {
    echo 'INVALID  responsive E-Ink Center layouts do not use the current app revision' >&2
    exit 1
}
eink_layouts="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res"
for layout in activity_eink_center.xml activity_eink_settings.xml activity_standby.xml; do
    require_file "$eink_layouts/layout/$layout"
    require_file "$eink_layouts/layout-sw900dp/$layout"
done
# The Move uses a compact, full-width master/detail screen and a scrollable
# single settings column. Paper Pro must retain the existing wide layouts;
# these checks make the device split an explicit release invariant.
grep -Fq 'android:id="@+id/index_pane"' \
    "$eink_layouts/layout/activity_eink_center.xml"
grep -Fq 'android:id="@+id/compact_back_to_apps"' \
    "$eink_layouts/layout/activity_eink_center.xml"
grep -Fq '<ScrollView' "$eink_layouts/layout/activity_eink_settings.xml"
for layout in "$eink_layouts/layout/activity_eink_settings.xml" \
              "$eink_layouts/layout-sw900dp/activity_eink_settings.xml"; do
    grep -Fq 'android:id="@+id/keep_wifi_awake_during_sleep"' "$layout" || {
        echo "INVALID  E-Ink Center layout lacks standby Wi-Fi policy: $layout" >&2
        exit 1
    }
done
for layout in "$eink_layouts/layout/activity_eink_settings.xml" \
              "$eink_layouts/layout-sw900dp/activity_eink_settings.xml"; do
    grep -Fq 'layout="@layout/home_shortcut_settings"' "$layout" || {
        echo "INVALID  E-Ink Center settings layout lacks home shortcuts: $layout" >&2
        exit 1
    }
done
home_shortcut_layout="$eink_layouts/layout/home_shortcut_settings.xml"
for shortcut_id in home_clock_app home_clock_default \
                   home_calendar_app home_calendar_default; do
    grep -Fq "android:id=\"@+id/$shortcut_id\"" "$home_shortcut_layout" || {
        echo "INVALID  E-Ink Center lacks home shortcut control: $shortcut_id" >&2
        exit 1
    }
done
grep -Fq 'android:layout_width="360dp"' \
    "$eink_layouts/layout-sw900dp/activity_eink_center.xml"
grep -Fq 'android:layout_width="640dp"' \
    "$eink_layouts/layout-sw900dp/activity_eink_settings.xml"
grep -Fq 'android:layout_width="640dp"' \
    "$eink_layouts/layout-sw900dp/activity_standby.xml"
if grep -Fq 'compact_back_to_apps' \
        "$eink_layouts/layout-sw900dp/activity_eink_center.xml"; then
    echo 'INVALID  compact Move navigation leaked into the Paper Pro layout' >&2
    exit 1
fi
for standby_ui_marker in standby.clearImage standby.getImage standby-thumbnail.png; do
    unzip -p "$eink_center_apk" 'classes*.dex' | grep -aF "$standby_ui_marker" >/dev/null || {
        echo "INVALID  E-Ink Center lacks standby-image UI marker: $standby_ui_marker" >&2
        exit 1
    }
done
grep -Fq 'android:id="@+id/standby_thumbnail"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_standby.xml"
grep -Fq 'android:id="@+id/standby_clear"' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_standby.xml"
if grep -Fq 'android:id="@+id/standby_preview"' \
        "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/res/layout/activity_standby.xml"; then
    echo 'INVALID  obsolete standalone standby preview button is still present' >&2
    exit 1
fi
verify_aarch64 "$android_output/vendor/bin/hw/android.hardware.lights-service.ferrari"
verify_aarch64 "$android_output/vendor/bin/hw/android.hardware.power-service.ferrari"
verify_aarch64 "$android_output/vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari"
verify_aarch64 "$android_output/vendor/lib64/android.hardware.usb.gadget@1.0.so"
verify_aarch64 "$android_output/vendor/lib64/libbt-vendor.so"
grep -aFq 'waiting for host HCI bridge during lease reclaim' \
    "$android_output/vendor/lib64/libbt-vendor.so" || {
    echo 'INVALID  Ferrari Bluetooth transport lacks bounded broker reconnect' >&2
    exit 1
}
verify_aarch64 "$android_output/vendor/bin/hw/android.hardware.audio.service"
for provider_loader_marker in android.hardware.bluetooth.audio-impl \
                              createIBluetoothAudioProviderFactory; do
    grep -aFq "$provider_loader_marker" \
        "$android_output/vendor/bin/hw/android.hardware.audio.service" || {
        echo "INVALID  audio HAL lacks Bluetooth provider loader: $provider_loader_marker" >&2
        exit 1
    }
done
for bluetooth_audio_elf in \
    vendor/lib64/hw/audio.bluetooth.default.so \
    vendor/lib64/android.hardware.bluetooth.audio-impl.so \
    vendor/lib64/android.hardware.audio.common@5.0.so \
    vendor/lib64/android.hardware.bluetooth.audio@2.0.so \
    vendor/lib64/android.hardware.bluetooth.audio@2.1.so \
    vendor/lib64/libbluetooth_audio_session.so \
    vendor/lib64/libbluetooth_audio_session_aidl.so; do
    verify_aarch64 "$android_output/$bluetooth_audio_elf"
done
readelf -d "$android_output/vendor/lib64/android.hardware.bluetooth.audio@2.0.so" |
    grep -Fq 'Shared library: [android.hardware.audio.common@5.0.so]' || {
    echo 'INVALID  Bluetooth HIDL 2.0 lacks its vendor audio-common dependency' >&2
    exit 1
}
readelf -d "$android_output/vendor/lib64/hw/audio.bluetooth.default.so" |
    grep -Fq 'Shared library: [libbluetooth_audio_session_aidl.so]'
readelf -d "$android_output/vendor/lib64/hw/audio.bluetooth.default.so" |
    grep -Fq 'Shared library: [libbluetooth_audio_session.so]'
for hidl_audio_interface in android.hardware.bluetooth.audio@2.0.so \
                            android.hardware.bluetooth.audio@2.1.so; do
    readelf -d "$android_output/vendor/lib64/libbluetooth_audio_session_aidl.so" |
        grep -Fq "Shared library: [$hidl_audio_interface]" || {
        echo "INVALID  Bluetooth AIDL session lacks $hidl_audio_interface dependency" >&2
        exit 1
    }
done
grep -Fq '<name>android.hardware.bluetooth.audio</name>' \
    "$android_output/vendor/etc/vintf/manifest/bluetooth_audio.xml"
grep -Fq '<fqname>IBluetoothAudioProviderFactory/default</fqname>' \
    "$android_output/vendor/etc/vintf/manifest/bluetooth_audio.xml"
cmp -s "$workspace_root/android/vendor/remarkable/ferrari/audio/audio_policy_configuration.xml" \
       "$android_output/vendor/etc/audio_policy_configuration.xml" || {
    echo 'INVALID  exported Bluetooth-capable audio policy differs from Ferrari source' >&2
    exit 1
}
grep -Fq '<xi:include href="bluetooth_audio_policy_configuration_7_0.xml"/>' \
    "$android_output/vendor/etc/audio_policy_configuration.xml"
for a2dp_device in AUDIO_DEVICE_OUT_BLUETOOTH_A2DP \
                   AUDIO_DEVICE_OUT_BLUETOOTH_A2DP_HEADPHONES \
                   AUDIO_DEVICE_OUT_BLUETOOTH_A2DP_SPEAKER; do
    grep -Fq "$a2dp_device" \
        "$android_output/vendor/etc/bluetooth_audio_policy_configuration_7_0.xml"
done
grep -aFq '/dev/remarkable/usb-control.sock' \
    "$android_output/vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari" || {
    echo 'INVALID  USB gadget HAL lacks the host broker socket' >&2
    exit 1
}
verify_aarch64 "$android_output/system/bin/hw/android.system.suspend@1.0-service"
verify_aarch64 "$android_output/vendor/bin/hw/android.hardware.health-service.example"
grep -aFq '/sys/class/power_supply/max77963-charger/status' \
    "$android_output/vendor/bin/hw/android.hardware.health-service.example" || {
    echo 'INVALID  exported Health HAL lacks the Ferrari charge-termination stabilizer' >&2
    exit 1
}
grep -aFq '/dev/remarkable/sleep-control.sock' \
    "$android_output/system/bin/hw/android.system.suspend@1.0-service" || {
    echo 'INVALID  SystemSuspend lacks the host blocker bridge' >&2
    exit 1
}
grep -aFq '/dev/remarkable/sleep-bridge-enabled' \
    "$android_output/system/bin/hw/android.system.suspend@1.0-service" || {
    echo 'INVALID  SystemSuspend lacks its pre-container readiness marker' >&2
    exit 1
}
grep -aFq 'sleep-resume-probe' \
    "$android_output/system/bin/hw/android.system.suspend@1.0-service" || {
    echo 'INVALID  SystemSuspend lacks immediate host resume probing' >&2
    exit 1
}
if grep -Eq '^touch\.pressure\.calibration[[:space:]]*=' \
    "$android_output/vendor/usr/idc/Elan_touch_input.idc"; then
    echo 'INVALID  finger IDC calibrates pressure that the Ferrari controller does not report' >&2
    exit 1
fi
grep -Eq '^touch\.pressure\.calibration[[:space:]]*=[[:space:]]*physical[[:space:]]*$' \
    "$android_output/vendor/usr/idc/Elan_marker_input.idc"
grep -Eq '^touch\.deviceType[[:space:]]*=[[:space:]]*touchScreen[[:space:]]*$' \
    "$android_output/vendor/usr/idc/Elan_marker_input.idc" || {
    echo 'INVALID  exported marker IDC is not a direct touchscreen stylus' >&2
    exit 1
}
if grep -Eq '^touch\.deviceType[[:space:]]*=[[:space:]]*pointer[[:space:]]*$' \
    "$android_output/vendor/usr/idc/Elan_marker_input.idc"; then
    echo 'INVALID  exported marker IDC regressed to indirect pointer mode' >&2
    exit 1
fi
if [[ -e "$android_output/system/product/overlay/RemarkableEinkPenCursorOverlay.apk" ]]; then
    echo 'INVALID  obsolete global pen-cursor overlay is still exported' >&2
    exit 1
fi
grep -q "^ro.build.version.release=$RM_ANDROID_VERSION$" "$android_output/system/build.prop"
grep -Fqx "ro.product.system.model=$RM_ANDROID_DEVICE_NAME" \
    "$android_output/system/build.prop"
grep -Fqx 'ro.remarkable.hwui_double_buffer_default=true' \
    "$android_output/system/build.prop"
grep -Fqx 'ro.remarkable.hwui_double_buffer_apps=com.amazon.kindle' \
    "$android_output/system/build.prop"
grep -Fqx 'ro.remarkable.hwui_triple_buffer_apps=com.android.systemui,com.android.launcher3,com.android.inputmethod.latin,com.google.android.inputmethod.latin,com.remarkable.inklauncher,com.remarkable.eink.center,com.remarkable.marginnotes,com.remarkable.inkpad,com.remarkable.android' \
    "$android_output/system/build.prop"
grep -Fqx 'ro.remarkable.minimal_wallpaper=true' \
    "$android_output/system/build.prop"
grep -Fqx 'ro.remarkable.launcher3_taskbar_only=true' \
    "$android_output/system/build.prop"
grep -Fqx "ro.product.vendor.model=$RM_ANDROID_DEVICE_NAME" \
    "$android_output/vendor/build.prop"
grep -q '^ro.hardware.hwcomposer=ferrari$' "$android_output/vendor/build.prop"
grep -q '^ro.vendor.remarkable.usb_broker=true$' "$android_output/vendor/build.prop"
grep -q '^bluetooth.profile.a2dp.source.enabled=true$' \
    "$android_output/vendor/build.prop"
grep -q '^bluetooth.profile.avrcp.target.enabled=true$' \
    "$android_output/vendor/build.prop"
grep -q '^ro.bluetooth.a2dp_offload.supported=false$' \
    "$android_output/vendor/build.prop"
grep -q '^persist.bluetooth.a2dp_offload.disabled=true$' \
    "$android_output/vendor/build.prop"
for dynamic_graphics_property in ro.hardware.gralloc ro.hardware.egl \
                                 ro.hardware.vulkan ro.opengles.version; do
    if grep -q "^${dynamic_graphics_property}=" "$android_output/vendor/build.prop"; then
        echo "INVALID  static $dynamic_graphics_property prevents safe GPU selection" >&2
        exit 1
    fi
done
grep -q "^ro.sf.lcd_density=$RM_ANDROID_DPI$" "$android_output/vendor/build.prop"
grep -q '^ro.surface_flinger.default_composition_pixel_format=4$' \
    "$android_output/vendor/build.prop"
grep -q '^ro.surface_flinger.supports_background_blur=0$' \
    "$android_output/vendor/build.prop"
# Focused module builds do not regenerate the product-level vendor build.prop.
# The deployable base-plus-overlay image is checked below, after the runtime
# overlay has appended the scheduler policy properties.
grep -q '^ro.config.low_ram=true$' "$android_output/vendor/build.prop"
grep -q '^dalvik.vm.heapgrowthlimit=192m$' "$android_output/vendor/build.prop"
grep -q '^dalvik.vm.dex2oat64.enabled=true$' "$android_output/vendor/build.prop"
# Every Java package copied into the runtime overlay must contain compiled
# code, not the tiny verify-only metadata that previously forced its hot paths
# through the interpreter after each cold session return.
oatdump="$aosp_root/out/host/linux-x86/bin/oatdump"
require_file "$oatdump"
for odex in \
    system/system_ext/priv-app/SystemUI/oat/arm64/SystemUI.odex \
    system/system_ext/priv-app/Launcher3QuickStep/oat/arm64/Launcher3QuickStep.odex \
    system/priv-app/RemarkableAndroidCompanion/oat/arm64/RemarkableAndroidCompanion.odex \
    system/app/EinkProvision/oat/arm64/EinkProvision.odex \
    system/product/priv-app/InkLauncher/oat/arm64/InkLauncher.odex \
    system/priv-app/EinkCenter/oat/arm64/EinkCenter.odex \
    system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex \
    system/priv-app/InkPad/oat/arm64/InkPad.odex \
    system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex \
    system/product/app/Gallery2/oat/arm64/Gallery2.odex \
    system/system_ext/priv-app/Settings/oat/arm64/Settings.odex; do
    require_file "$android_output/$odex"
    "$oatdump" --header-only --oat-file="$android_output/$odex" 2>/dev/null |
        grep -Fx 'compiler-filter = speed' >/dev/null || {
        echo "INVALID  overlay app is not dexpreopted with speed: $odex" >&2
        exit 1
    }
done

echo 'Verifying immutable runtime layers and native geometry...'
for artifact in redroid-rootfs.squashfs remarkable-android-overlay.squashfs android-data.ext4; do
    verify_sidecar "$runtime_output/$artifact"
done
release_marker="$(unsquashfs -cat \
    "$runtime_output/remarkable-android-overlay.squashfs" \
    .remarkable-android-release 2>/dev/null || true)"
if [[ "$release_marker" == production-signed-full-rootfs ]]; then
    bash "$workspace_root/scripts/verify-production-android-runtime.sh"
else
    [[ "${RM_ALLOW_UNSIGNED_ANDROID_DEV:-0}" == 1 ]] || {
        echo 'INVALID  runtime is not the externally signed production image' >&2
        echo 'Set RM_ALLOW_UNSIGNED_ANDROID_DEV=1 only for a local development verification.' >&2
        exit 1
    }
    echo 'WARNING: verifying an explicitly allowed unsigned development runtime.' >&2
# The base squashfs is published as a release artifact, so its copyleft
# component set has to stay the reviewed one. A base image bump that adds a
# component nobody has arranged source for stops the build here rather than
# reaching a release whose published source does not cover it.
"$workspace_root/scripts/audit-redistributed-licences.sh" \
    "$runtime_output/redroid-rootfs.squashfs"
# The reviewed subtraction from the pinned reDroid base must be exactly what
# shipped: every pruned path absent, every load-bearing path still present.
# The pinned OCI archive is unchanged - this only shapes the squashfs.
python3 - "$workspace_root/manifests/redroid-base-prune-ferrari.txt" \
    "$runtime_output/redroid-rootfs.squashfs" \
    "$runtime_output/redroid-base-prune.report.txt" <<'PRUNEGATE'
import pathlib
import subprocess
import sys

manifest, image, report = (pathlib.Path(argument) for argument in sys.argv[1:4])
for required in (manifest, image, report):
    if not required.exists():
        raise SystemExit(f"missing base-prune input: {required}")

entries = [line.strip() for line in manifest.read_text().splitlines()
           if line.strip() and not line.strip().startswith("#")]
if not entries:
    raise SystemExit("base-prune manifest is empty")

listing = subprocess.run(["unsquashfs", "-ll", str(image)], check=True,
                         capture_output=True, text=True).stdout
present = set()
for line in listing.splitlines():
    marker = line.find("squashfs-root/")
    if marker < 0:
        continue
    path = line[marker + len("squashfs-root/"):].split(" -> ")[0].strip()
    if path:
        present.add(path)

leaked = []
for entry in entries:
    target = entry.rstrip("/")
    if target in present or any(p.startswith(target + "/") for p in present):
        leaked.append(entry)
if leaked:
    raise SystemExit("pruned paths are still in the base image: " + ", ".join(leaked))

# Load-bearing paths the prune must never touch: the camera/graphics closures
# every app process links, the Mesa chain the kept etnaviv driver needs, the
# overlay build's own input, and the telephony pieces deliberately retained.
keep = [
    "system/framework/framework.jar",
    "system/lib64/libcamera_client.so",
    "system/lib64/libcamera_metadata.so",
    "system/lib64/libcamera2ndk.so",
    "vendor/build.prop",
    "vendor/lib64/egl/libEGL_mesa.so",
    "vendor/lib64/egl/libGLESv1_CM_mesa.so",
    "vendor/lib64/egl/libGLESv2_mesa.so",
    "vendor/lib64/dri/libgallium_dri.so",
    "vendor/lib64/hw/gralloc.redroid.so",
    "vendor/lib64/hw/gralloc.gbm.so",
    "vendor/lib64/libdrm.so.2",
    "vendor/lib64/libdrm_etnaviv.so.1",
    "vendor/lib64/libgbm.so.1",
    "vendor/lib64/libglapi.so.0",
    "vendor/lib64/hw/vulkan.pastel.so",
    "vendor/lib64/android.hardware.bluetooth@1.0.so",
    "vendor/lib64/android.hardware.bluetooth@1.1.so",
    "system/priv-app/Telecom",
    "system/priv-app/BlockedNumberProvider",
]
missing = [path for path in keep if path not in present]
if missing:
    raise SystemExit("base image lost a load-bearing path: " + ", ".join(missing))
print(f"OK       reDroid base prune: {len(entries)} reviewed entries, "
      f"{len(keep)} load-bearing paths intact")
PRUNEGATE

for artifact in redroid-rootfs.squashfs remarkable-android-overlay.squashfs android-data.ext4; do
    verify_sidecar "$runtime_output/$artifact"
done
base_framework_res_sha="$(unsquashfs -cat "$runtime_output/redroid-rootfs.squashfs" \
    system/framework/framework-res.apk | sha256sum | cut -d' ' -f1)"
built_framework_res_sha="$(sha256sum \
    "$android_output/system/framework/framework-res.apk" | cut -d' ' -f1)"
[[ "$built_framework_res_sha" == "$base_framework_res_sha" ]] || {
    echo 'INVALID  rebuilt services.jar does not share the pinned framework resource ABI' >&2
    exit 1
}
"$workspace_root/scripts/preopt-usb-framework-against-base.sh" --check "$android_output"
[[ "$(stat -c '%s' "$runtime_output/android-data.ext4")" == "$RM_ANDROID_DATA_BYTES" ]]
unsquashfs -cat "$runtime_output/redroid-rootfs.squashfs" system/build.prop |
    grep -q "^ro.build.version.release=$RM_ANDROID_VERSION$"
unsquashfs -ll "$runtime_output/redroid-rootfs.squashfs" |
    grep -E '/vendor/lib64/hw/gralloc\.redroid\.so$' >/dev/null
unsquashfs -ll "$runtime_output/redroid-rootfs.squashfs" |
    grep -E '/vendor/lib64/hw/gralloc\.gbm\.so$' >/dev/null
unsquashfs -ll "$runtime_output/redroid-rootfs.squashfs" |
    grep -E '/vendor/lib64/egl/libEGL_mesa\.so$' >/dev/null
unsquashfs -ll "$runtime_output/redroid-rootfs.squashfs" |
    grep -E '/vendor/lib64/dri/etnaviv_dri\.so -> libgallium_dri\.so$' >/dev/null
overlay_marker="$(unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    .remarkable-android-build)"
grep -q "^android=$RM_ANDROID_VERSION$" <<< "$overlay_marker"
grep -q "^aosp_tag=$RM_ANDROID_AOSP_TAG$" <<< "$overlay_marker"
grep -q "^product=$RM_ANDROID_PRODUCT$" <<< "$overlay_marker"
grep -q "^variant=$RM_ANDROID_VARIANT$" <<< "$overlay_marker"
grep -q "^resolution=${RM_ANDROID_WIDTH}x${RM_ANDROID_HEIGHT}$" <<< "$overlay_marker"
grep -q "^dpi=$RM_ANDROID_DPI$" <<< "$overlay_marker"
grep -q "^base_rootfs_sha256=$(sha256sum "$runtime_output/redroid-rootfs.squashfs" | cut -d' ' -f1)$" \
    <<< "$overlay_marker"
overlay_vendor_properties="$(unsquashfs -cat \
    "$runtime_output/remarkable-android-overlay.squashfs" vendor/build.prop)"
overlay_system_properties="$(unsquashfs -cat \
    "$runtime_output/remarkable-android-overlay.squashfs" system/build.prop)"
# A focused Android rebuild followed by an old overlay used to pass this gate:
# source and product output were current, while the deployable squashfs still
# carried an older HWC/framebridge pair.  Compare the display-critical members
# byte-for-byte so the wire capability advertised by the guest can never lag
# the host daemon selected by the same deployment.
for display_artifact in \
    system/bin/surfaceflinger \
    system/lib64/libhwui.so \
    vendor/lib64/hw/hwcomposer.ferrari.so \
    vendor/lib64/hw/gralloc.ferrari_gbm.so \
    vendor/lib64/libremarkable_frame_client.so; do
    built_display_sha="$(sha256sum "$android_output/$display_artifact" | cut -d' ' -f1)"
    overlay_display_sha="$(unsquashfs -cat \
        "$runtime_output/remarkable-android-overlay.squashfs" \
        "$display_artifact" | sha256sum | cut -d' ' -f1)"
    if [[ "$built_display_sha" != "$overlay_display_sha" ]]; then
        echo "INVALID  runtime overlay has stale display artifact: $display_artifact" >&2
        exit 1
    fi
done
grep -Fqx "ro.product.model=$RM_ANDROID_DEVICE_NAME" <<< "$overlay_vendor_properties"
grep -Fqx 'ro.remarkable.hwui_double_buffer_default=true' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.hwui_double_buffer_apps=com.amazon.kindle' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.hwui_triple_buffer_apps=com.android.systemui,com.android.launcher3,com.android.inputmethod.latin,com.google.android.inputmethod.latin,com.remarkable.inklauncher,com.remarkable.eink.center,com.remarkable.marginnotes,com.remarkable.inkpad,com.remarkable.android' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.hwui_gpu_cache_foreground_mb=64' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.hwui_gpu_cache_background_mb=16' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.task_snapshot_cache_entries=3' \
    <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.minimal_wallpaper=true' <<< "$overlay_system_properties"
grep -Fqx 'ro.remarkable.launcher3_taskbar_only=true' <<< "$overlay_system_properties"
grep -q '^ro.hardware.hwcomposer=ferrari$' <<< "$overlay_vendor_properties"
grep -q '^ro.vendor.remarkable.usb_broker=true$' <<< "$overlay_vendor_properties"
grep -q '^bluetooth.profile.a2dp.source.enabled=true$' <<< "$overlay_vendor_properties"
grep -q '^bluetooth.profile.avrcp.target.enabled=true$' <<< "$overlay_vendor_properties"
grep -q '^ro.bluetooth.a2dp_offload.supported=false$' <<< "$overlay_vendor_properties"
grep -q '^persist.bluetooth.a2dp_offload.disabled=true$' <<< "$overlay_vendor_properties"
# The shipped pre-SurfaceFlinger selector owns all dynamic graphics
# properties. A build.prop value would be immutable and turn an etnaviv probe
# failure back into the SurfaceFlinger crash loop this gate is designed to
# avoid.
for dynamic_graphics_property in ro.hardware.gralloc ro.hardware.egl \
                                 ro.hardware.vulkan ro.opengles.version; do
    if grep -q "^${dynamic_graphics_property}=" <<< "$overlay_vendor_properties"; then
        echo "INVALID  runtime overlay pins dynamic property ${dynamic_graphics_property}" >&2
        exit 1
    fi
done
grep -q "^ro.sf.lcd_density=$RM_ANDROID_DPI$" <<< "$overlay_vendor_properties"
grep -q '^ro.surface_flinger.default_composition_pixel_format=4$' \
    <<< "$overlay_vendor_properties"
grep -q '^ro.surface_flinger.max_frame_buffer_acquired_buffers=2$' \
    <<< "$overlay_vendor_properties"
grep -q '^ro.surface_flinger.supports_background_blur=0$' <<< "$overlay_vendor_properties"
grep -q '^ro.surface_flinger.set_touch_timer_ms=500$' <<< "$overlay_vendor_properties"
grep -q '^ro.surface_flinger.set_idle_timer_ms=500$' <<< "$overlay_vendor_properties"
grep -q '^persist.sys.autorotation=0$' <<< "$overlay_vendor_properties"
grep -q '^ro.config.low_ram=true$' <<< "$overlay_vendor_properties"
grep -q "^ro.hw_timeout_multiplier=$RM_ANDROID_HW_TIMEOUT_MULTIPLIER$" \
    <<< "$overlay_vendor_properties"
grep -q '^dalvik.vm.heapgrowthlimit=192m$' <<< "$overlay_vendor_properties"
grep -q '^dalvik.vm.dex2oat64.enabled=true$' <<< "$overlay_vendor_properties"
grep -q '^ro.lmk.cgroup_memsw_kill_percentage=90$' <<< "$overlay_vendor_properties"
grep -q '^ro.lmk.cgroup_memsw_recovery_percentage=85$' <<< "$overlay_vendor_properties"
grep -q '^ro.lmk.cgroup_memsw_kill_interval_ms=1000$' <<< "$overlay_vendor_properties"
grep -q '^ro.lmk.cgroup_memsw_kill_backoff_max_ms=8000$' <<< "$overlay_vendor_properties"
grep -q '^ro.lmk.cgroup_memsw_sample_interval_ms=100$' <<< "$overlay_vendor_properties"
overlay_listing="$(unsquashfs -ll "$runtime_output/remarkable-android-overlay.squashfs")"
if grep -q 'RemarkableEinkPenCursorOverlay.apk' <<< "$overlay_listing"; then
    echo 'INVALID  runtime still contains the obsolete global pen-cursor overlay' >&2
    exit 1
fi
if grep -q 'WaveformLab' <<< "$overlay_listing"; then
    echo 'INVALID  runtime still contains the retired Waveform Lab app' >&2
    exit 1
fi
for path in surfaceflinger libEGL_mesa.so.1.0.0 \
            hwcomposer.ferrari.so gralloc.ferrari_gbm.so \
            libhwc2on1adapter.so libremarkable_frame_client.so \
            gpu_config.sh redroid.common.rc \
            RemarkableAndroidCompanion.apk Elan_marker_input.idc Elan_touch_input.idc \
            InkLauncher.apk RemarkableEinkFrameworkOverlay.apk \
            RemarkableEinkSettingsProviderOverlay.apk \
            RemarkableEinkSystemUIOverlay.apk \
            RemarkableEinkLauncher3Overlay.apk \
            EinkCenter.apk EinkMetricsHud.apk InkPad.apk MarginNotes.apk Settings.apk services.jar services.odex services.vdex services.art \
            androidx.window.extensions.jar androidx.window.sidecar.jar \
            androidx.window.extensions.xml androidx.window.sidecar.xml \
            android.hardware.lights-service.ferrari \
            android.hardware.power-service.ferrari \
            android.hardware.usb.gadget@1.0-service.ferrari \
            android.hardware.usb.gadget@1.0.so \
            android.hardware.health-service.example \
            android.hardware.audio.service \
            audio.bluetooth.default.so \
            android.hardware.bluetooth.audio-impl.so \
            android.hardware.audio.common@5.0.so \
            android.hardware.bluetooth.audio@2.0.so \
            android.hardware.bluetooth.audio@2.1.so \
            libbluetooth_audio_session.so libbluetooth_audio_session_aidl.so \
            bluetooth_audio.xml audio_policy_configuration.xml \
            bluetooth_audio_policy_configuration_7_0.xml \
            android.system.suspend@1.0-service; do
    grep -q "$path" <<< "$overlay_listing"
done
if grep -qE 'system/lib64/(libEGL|libgui)\.so$' <<< "$overlay_listing"; then
    echo 'INVALID  runtime overlays framework EGL/libgui instead of vendor Mesa' >&2
    exit 1
fi
grep -qE '/vendor/lib64/egl/libEGL_mesa\.so -> libEGL_mesa\.so\.1\.0\.0$' \
    <<< "$overlay_listing"
grep -qE '/vendor/lib64/egl/libEGL_mesa\.so\.1 -> libEGL_mesa\.so\.1\.0\.0$' \
    <<< "$overlay_listing"
unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    system/product/media/bootanimation.zip |
    cmp -s "$boot_animation" - || {
    echo 'INVALID  runtime overlay boot splash differs from its authored archive' >&2
    exit 1
}
for path in system/bin/surfaceflinger \
            vendor/lib64/hw/hwcomposer.ferrari.so \
            vendor/lib64/hw/gralloc.ferrari_gbm.so \
            vendor/lib64/libhwc2on1adapter.so \
            vendor/lib64/libremarkable_frame_client.so \
            vendor/bin/gpu_config.sh \
            vendor/etc/init/redroid.common.rc; do
    unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" "$path" |
        cmp -s "$android_output/$path" - || {
        echo "INVALID  runtime overlay differs from exported Android artifact: $path" >&2
        exit 1
    }
done
unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    vendor/lib64/egl/libEGL_mesa.so.1.0.0 |
    cmp -s "$android_output/vendor/lib64/egl/libEGL_mesa_rm_preserved.so" - || {
    echo 'INVALID  runtime vendor EGL differs from the preserved Mesa artifact' >&2
    exit 1
}
unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    vendor/lib64/dri/libgallium_dri.so |
    cmp -s "$android_output/vendor/lib64/dri/libgallium_dri_rm_preserved.so" - || {
    echo 'INVALID  runtime Gallium driver differs from the preserved Mesa artifact' >&2
    exit 1
}
# The loader and the driver refuse a mismatched pair at eglInitialize, which
# takes SurfaceFlinger down before Android can boot. Both carry the Mesa build
# identity this workspace pins, so a stale half of the pair is caught here
# rather than on the device.
# Only the loader and the megadriver embed the Mesa version and git identity;
# libglapi and the GLES dispatch libraries carry neither, so they are gated by
# architecture and by being exported from this same build instead.
for mesa_pair_path in vendor/lib64/egl/libEGL_mesa_rm_preserved.so \
                      vendor/lib64/dri/libgallium_dri_rm_preserved.so; do
    grep -aF "$RM_ANDROID_MESA_VERSION" "$android_output/$mesa_pair_path" >/dev/null || {
        echo "INVALID  Mesa artifact lacks the pinned version string: $mesa_pair_path" >&2
        exit 1
    }
    grep -aF 'git-441f064c1c' "$android_output/$mesa_pair_path" >/dev/null || {
        echo "INVALID  Mesa artifact lacks the pinned build identity: $mesa_pair_path" >&2
        exit 1
    }
done
# The e-ink UI layer: overlay/launcher APKs must be byte-identical to the
# exported build, and the overlay enablement must be the authored immutable
# configuration so preserved /data overlay state cannot disable the theme.
for path in system/app/EinkProvision/EinkProvision.apk \
            system/product/priv-app/InkLauncher/InkLauncher.apk \
            system/priv-app/EinkCenter/EinkCenter.apk \
            system/priv-app/EinkMetricsHud/EinkMetricsHud.apk \
            system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.odex \
            system/priv-app/EinkMetricsHud/oat/arm64/EinkMetricsHud.vdex \
            system/priv-app/InkPad/InkPad.apk \
            system/priv-app/InkPad/oat/arm64/InkPad.odex \
            system/priv-app/InkPad/oat/arm64/InkPad.vdex \
            system/priv-app/MarginNotes/MarginNotes.apk \
            system/priv-app/MarginNotes/oat/arm64/MarginNotes.odex \
            system/priv-app/MarginNotes/oat/arm64/MarginNotes.vdex \
            system/product/app/Gallery2/Gallery2.apk \
            system/product/app/Gallery2/oat/arm64/Gallery2.odex \
            system/product/app/Gallery2/oat/arm64/Gallery2.vdex \
            system/framework/services.jar \
            system/framework/oat/arm64/services.art \
            system/framework/oat/arm64/services.odex \
            system/framework/oat/arm64/services.vdex \
            system/system_ext/priv-app/Settings/Settings.apk \
            system/system_ext/priv-app/Settings/oat/arm64/Settings.odex \
            system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex \
            system/system_ext/framework/androidx.window.extensions.jar \
            system/system_ext/framework/androidx.window.sidecar.jar \
            system/system_ext/etc/permissions/androidx.window.extensions.xml \
            system/system_ext/etc/permissions/androidx.window.sidecar.xml \
            vendor/bin/hw/android.hardware.lights-service.ferrari \
            vendor/bin/hw/android.hardware.power-service.ferrari \
            vendor/bin/hw/android.hardware.usb.gadget@1.0-service.ferrari \
            vendor/lib64/android.hardware.usb.gadget@1.0.so \
            vendor/etc/init/android.hardware.usb.gadget-service.ferrari.rc \
            vendor/etc/vintf/manifest/android.hardware.usb.gadget-service.ferrari.xml \
            vendor/bin/hw/android.hardware.health-service.example \
            vendor/bin/hw/android.hardware.audio.service \
            vendor/etc/init/android.hardware.audio.service.rc \
            vendor/lib64/hw/audio.bluetooth.default.so \
            vendor/lib64/android.hardware.bluetooth.audio-impl.so \
            vendor/lib64/android.hardware.audio.common@5.0.so \
            vendor/lib64/android.hardware.bluetooth.audio@2.0.so \
            vendor/lib64/android.hardware.bluetooth.audio@2.1.so \
            vendor/lib64/libbluetooth_audio_session.so \
            vendor/lib64/libbluetooth_audio_session_aidl.so \
            vendor/etc/vintf/manifest/bluetooth_audio.xml \
            vendor/etc/audio_policy_configuration.xml \
            vendor/etc/bluetooth_audio_policy_configuration_7_0.xml \
            system/bin/hw/android.system.suspend@1.0-service \
            system/product/overlay/RemarkableEinkFrameworkOverlay.apk \
            system/product/overlay/RemarkableEinkSettingsProviderOverlay.apk \
            system/product/overlay/RemarkableEinkSystemUIOverlay.apk \
            system/product/overlay/RemarkableEinkLauncher3Overlay.apk; do
    unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" "$path" |
        cmp -s "$android_output/$path" - || {
        echo "INVALID  runtime overlay differs from exported Android artifact: $path" >&2
        exit 1
    }
done
overlay_config_source="$workspace_root/android/vendor/remarkable/ferrari/overlay/product-config/config.xml"
unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    system/product/overlay/config/config.xml |
    cmp -s "$overlay_config_source" - || {
    echo 'INVALID  runtime overlay enablement differs from the authored product config' >&2
    exit 1
}
for overlay_package in com.remarkable.eink.framework \
                       com.remarkable.eink.settingsprovider \
                       com.remarkable.eink.systemui \
                       com.remarkable.eink.launcher3; do
    grep -Fq "<overlay package=\"$overlay_package\" enabled=\"true\" mutable=\"false\" />" \
        "$overlay_config_source" || {
        echo "INVALID  e-ink overlay is not enabled immutably: $overlay_package" >&2
        exit 1
    }
done
if grep -Fq 'com.remarkable.eink.pencursor' "$overlay_config_source"; then
    echo 'INVALID  product config still enables the obsolete pen-cursor overlay' >&2
    exit 1
fi
overlay_marker_idc="$(unsquashfs -cat \
    "$runtime_output/remarkable-android-overlay.squashfs" \
    vendor/usr/idc/Elan_marker_input.idc)"
grep -Eq '^touch\.deviceType[[:space:]]*=[[:space:]]*touchScreen[[:space:]]*$' \
    <<< "$overlay_marker_idc" || {
    echo 'INVALID  runtime marker IDC is not a direct touchscreen stylus' >&2
    exit 1
}
unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    vendor/lib64/hw/hwcomposer.ferrari.so |
    grep -aF '/dev/remarkable/frame.sock' >/dev/null
if unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    vendor/lib64/hw/hwcomposer.ferrari.so |
    grep -aF '/mnt/vendor/remarkable/frame.sock' >/dev/null; then
    echo 'INVALID  runtime overlay contains an HWC with the obsolete /mnt socket path' >&2
    exit 1
fi
fi
python3 "$workspace_root/scripts/verify-runtime-oci-contract.py" \
    --rootfs "$runtime_output/redroid-rootfs.squashfs" \
    --overlay "$runtime_output/remarkable-android-overlay.squashfs" \
    --config "$workspace_root/runtime/oci/config.json"
python3 - "$workspace_root/runtime/oci/config.json" \
    "$workspace_root/config/targets/$RM_DEVICE_FAMILY.env" <<'PY'
import json
import sys

config = json.load(open(sys.argv[1], encoding="utf-8"))
target = {}
for line in open(sys.argv[2], encoding="utf-8"):
    if line.strip() and not line.lstrip().startswith("#"):
        key, value = line.strip().split("=", 1)
        target[key] = value
args = set(config["process"]["args"])
required_args = {
    f"androidboot.redroid_width={target['RM_ANDROID_WIDTH']}",
    f"androidboot.redroid_height={target['RM_ANDROID_HEIGHT']}",
    f"androidboot.redroid_dpi={target['RM_ANDROID_DPI']}",
    f"androidboot.redroid_fps={target['RM_ANDROID_FPS']}",
    "androidboot.redroid_gpu_mode=auto",
}
if not required_args <= args:
    raise SystemExit("OCI config does not preserve native Paper Pro geometry")
capabilities = config["process"]["capabilities"]
for scope in ("bounding", "effective", "inheritable", "permitted", "ambient"):
    required_caps = {
        "CAP_AUDIT_CONTROL", "CAP_BLOCK_SUSPEND", "CAP_SYSLOG", "CAP_SYS_PTRACE",
    }
    if not required_caps.issubset(capabilities.get(scope, [])):
        raise SystemExit(f"OCI config prevents Android core-service startup in {scope}")
seccomp_denied = {
    name
    for entry in config["linux"].get("seccomp", {}).get("syscalls", [])
    if entry.get("action") != "SCMP_ACT_ALLOW"
    for name in entry.get("names", [])
}
if "syslog" in seccomp_denied:
    raise SystemExit("OCI seccomp policy prevents logd startup")
mounts = {entry["destination"]: entry for entry in config["mounts"]}
bridge = mounts.get("/dev/remarkable")
if (bridge is None or bridge.get("source") != "/run/remarkable-android-guest"
        or set(bridge.get("options", [])) != {"rbind", "ro", "nosuid", "nodev", "noexec"}):
    raise SystemExit("OCI config does not expose only the read-only curated guest bridge")
if "/mnt/vendor/remarkable" in mounts:
    raise SystemExit("OCI display bridge is hidden by Android first-stage /mnt tmpfs")
dri = mounts.get("/dev/dri")
if (dri is None or dri.get("source") != "/run/remarkable-android/dri" or
        "rbind" not in dri.get("options", [])):
    raise SystemExit("OCI config does not expose the curated DRM render-node view")
if "nodev" in dri.get("options", []):
    raise SystemExit("OCI curated DRM mount disables its render device with nodev")
if any(entry.get("source") == "/dev/dri" for entry in config["mounts"]):
    raise SystemExit("OCI config exposes the host DRM primary-node directory")
for binder in ("/dev/binder", "/dev/hwbinder", "/dev/vndbinder"):
    if binder not in mounts:
        raise SystemExit(f"OCI config omits {binder}")
if "/dev/fuse" not in mounts or "rw" not in mounts["/dev/fuse"]["options"]:
    raise SystemExit("OCI config omits writable /dev/fuse for Android emulated storage")
sync_fence = mounts.get("/dev/rm-sync-fence")
if (sync_fence is None or sync_fence.get("source") != "/dev/rm-sync-fence" or
        "rw" not in sync_fence.get("options", [])):
    raise SystemExit("OCI config omits the real host-consumption sync-file provider")
ffs = mounts.get("/dev/usb-ffs/mtp")
if ffs is None or ffs.get("source") != "/run/remarkable-android/usb-ffs/mtp" \
        or "rw" not in ffs.get("options", []):
    raise SystemExit("OCI config omits the writable MTP functionfs bind")
# The android_usb existence/state tree is surfaced through the existing
# /dev/remarkable bind (guest path /dev/remarkable/android_usb); the patched
# UsbService/UsbDeviceManager read it there. It must NOT be bound onto the
# read-only /sys, which makes runc fail to create the mountpoint and crash the
# container on boot.
if "/sys/class/android_usb" in mounts:
    raise SystemExit("android_usb must not be bound onto read-only /sys; use /dev/remarkable")
expected_inputs = {
    "/dev/input/event1": "/dev/remarkable-hall",
    "/dev/input/event2": "/dev/remarkable-marker",
    "/dev/input/event3": "/dev/remarkable-touch",
}
for input_path, source in expected_inputs.items():
    if (input_path not in mounts or mounts[input_path].get("source") != source or
            "rw" not in mounts[input_path]["options"]):
        raise SystemExit(f"OCI input mapping does not permit Android EventHub O_RDWR: {input_path}")
rules = config["linux"]["resources"]["devices"]
if rules[:1] != [{"allow": False, "access": "rwm"}]:
    raise SystemExit("OCI device policy does not begin with deny-all")
sentinels = {
    (entry.get("major"), entry.get("minor"), entry.get("access"))
    for entry in rules[1:]
}
expected_sentinels = {
    (65001, 65101, "rw"), (65002, 65102, "rw"),
    (65003, 65103, "rw"), (65004, 65104, "rw"),
    (65005, 65105, "rw"), (65006, 65106, "rw"),
    (65007, 65107, "rw"), (65008, 65108, "rw"),
    (65009, 65109, "rw"), (65010, 65110, "rw"),
    (65012, 65112, "rwm"),
}
if sentinels != expected_sentinels or any(entry.get("type") != "c" for entry in rules[1:]):
    raise SystemExit("OCI template does not carry the exact per-device sentinel policy")
dma_heap_device = {
    "path": "/dev/dma_heap/system",
    "type": "c",
    "major": 65011,
    "minor": 65111,
    "fileMode": 0o444,
    "uid": 1000,
    "gid": 1000,
}
if config["linux"].get("devices") != [dma_heap_device]:
    raise SystemExit("OCI config does not create only the system DMA heap")
dma_heap_rule = {
    "allow": True,
    "type": "c",
    "major": 65012,
    "minor": 65112,
    "access": "rwm",
}
if dma_heap_rule not in config["linux"]["resources"]["devices"]:
    raise SystemExit("OCI device policy does not permit the Codec2 system DMA heap")
memory = config["linux"]["resources"]["memory"]
if (memory.get("limit") != int(target["RM_ANDROID_MEMORY_MAX"]) or
        memory.get("reservation") != int(target["RM_ANDROID_MEMORY_HIGH"])):
    raise SystemExit("OCI memory limits differ from the selected target profile")
if config["linux"]["resources"].get("cpu", {}).get("shares") != 512:
    raise SystemExit("OCI CPU shares do not preserve host display responsiveness")
if config["linux"]["resources"].get("pids", {}).get("limit") != 4096:
    raise SystemExit("OCI process limit is missing")
if config["linux"].get("maskedPaths", []).count("@RM_BOOT_STATE_SYSFS_DIR@") != 1:
    raise SystemExit("OCI config lacks its image-time boot-state path placeholder")
network = [entry for entry in config["linux"]["namespaces"] if entry["type"] == "network"]
if network != [{"type": "network", "path": "/run/netns/rm-android"}]:
    raise SystemExit("OCI config does not use the isolated Android network namespace")
print("OK       OCI isolation and device mappings")
PY
runtime_prepare="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
password_sync="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/sync-developer-password"
container_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-container.service"
require_file "$password_sync"
[[ -x "$password_sync" ]] || {
    echo 'INVALID  developer-password synchronizer is not executable' >&2
    exit 1
}
grep -Fxq 'ExecStartPre=-/usr/lib/remarkable-android/sync-developer-password' \
    "$container_unit"
password_sync_line="$(grep -nF 'ExecStartPre=-/usr/lib/remarkable-android/sync-developer-password' \
    "$container_unit" | cut -d: -f1)"
runtime_prepare_line="$(grep -nF 'ExecStartPre=/usr/lib/remarkable-android/runtime-prepare start' \
    "$container_unit" | cut -d: -f1)"
[[ "$password_sync_line" =~ ^[0-9]+$ && "$runtime_prepare_line" =~ ^[0-9]+$ &&
   "$password_sync_line" -lt "$runtime_prepare_line" ]] || {
    echo 'INVALID  developer password is not synchronized before Android preparation' >&2
    exit 1
}
# shellcheck disable=SC2016  # These are literal source-code markers.
for password_sync_marker in \
        '/home/root/.config/remarkable/xochitl.conf' \
        'secure_root_file "$config"' \
        '^[A-Za-z0-9]{8,64}$' \
        "printf 'root:%s\\n'" \
        'unset developer_password password_values'; do
    grep -Fq "$password_sync_marker" "$password_sync" || {
        echo "INVALID  developer-password synchronizer lacks marker: $password_sync_marker" >&2
        exit 1
    }
done
# shellcheck disable=SC2016  # Match the helper's literal variable name.
if grep -Eq '(echo|printf)[[:space:]]+"?\$developer_password|chpasswd[^|]*developer_password' \
        "$password_sync"; then
    echo 'INVALID  developer-password synchronizer may expose the credential in output or argv' >&2
    exit 1
fi
# shellcheck disable=SC2016  # These are literal deploy-script markers.
for deploy_marker in \
        'source "$workspace_root/config/target.env"' \
        'menu_stage="$workspace_root/$RM_STOCK_MENU_BUILD_DIR"' \
        'sessiond="$workspace_root/$RM_HOST_TARGET_STAGE_DIR/usr/sbin/rm-android-sessiond"' \
        'mkdir -p "$remote_base"' \
        "! -path './HOTPATCH-SHA256SUMS'" \
        'sha256sum -c HOTPATCH-SHA256SUMS >/dev/null'; do
    grep -Fq "$deploy_marker" "$workspace_root/scripts/deploy-stock-menu.sh" || {
        echo "INVALID  clean-device stock-menu deploy lacks marker: $deploy_marker" >&2
        exit 1
    }
done
if grep -Eq 'sha256sum[[:space:]]+--(quiet|strict)' \
        "$workspace_root/scripts/deploy-stock-menu.sh"; then
    echo 'INVALID  stock-menu deploy requires unsupported GNU sha256sum flags' >&2
    exit 1
fi
grep -Fq 'Required Android Codec2 DMA heap is missing' "$runtime_prepare"
grep -Fq "stat -c '%t:%T'" "$runtime_prepare"
grep -Fq 'fd:0' "$runtime_prepare"
grep -Fq "grep -q '^rm_sync_fence ' /proc/modules" "$runtime_prepare"
grep -Fq 'modprobe rm_sync_fence' "$runtime_prepare"
grep -Fq 'chown 0:1003 /dev/rm-sync-fence' "$runtime_prepare"
grep -Fq 'display release-fence provider is owned by Android graphics' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
for input_probe in \
        "check 'Android can open every physical input device read/write'" \
        "check 'InputReader registered the touchscreen'" \
        "check 'InputReader registered the pen'" \
        "check 'InputReader registered the Hall sensors'"; do
    grep -Fq "$input_probe" \
        "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
        echo "INVALID  device smoke test lacks physical-input gate: $input_probe" >&2
        exit 1
    }
done
# shellcheck disable=SC2016 # Assert the payload script contains this literal expression.
grep -Fq 'rm -f "$state_root/rootfs/vendor/etc/init/rm-etna-flush.rc"' \
    "$runtime_prepare"
# shellcheck disable=SC2016 # The obsolete default expansion must not reappear literally.
if grep -Fq '${RM_ANDROID_ETNA_DEBUG:-flush_all}' "$runtime_prepare"; then
    echo 'INVALID  runtime still enables the global etnaviv flush tax by default' >&2
    exit 1
fi
grep -Fq 'RM_ANDROID_CACHED_CLIENT_TARGET:-auto' "$runtime_prepare"
grep -Fq "RM_ANDROID_CUSTOM_IMAGE:-\$asset_root/remarkable-android-overlay.squashfs" \
    "$runtime_prepare"
grep -Fq 'RM_ANDROID_ASSET_MANIFEST:-/usr/lib/remarkable-android/runtime-assets.sha256' \
    "$runtime_prepare"
for layer_marker in 'mounted_loop_backing_file()' \
                    'Replacing stale immutable layer mount' \
                    'Immutable runtime layer changed while the merged root is mounted'; do
    grep -Fq "$layer_marker" "$runtime_prepare" || {
        echo "INVALID  runtime layer identity guard lacks marker: $layer_marker" >&2
        exit 1
    }
done
grep -Fq 'Cached client targets requested without DMA-BUF cache synchronization' \
    "$runtime_prepare"
# These are literal source-code sentinels, not shell expansions.
# shellcheck disable=SC2016
grep -Fq 'iptables -I INPUT 1 -i "$host_interface" -j DROP' "$runtime_prepare"
# shellcheck disable=SC2016
grep -Fq 'net.ipv6.conf.$host_interface.disable_ipv6=1' "$runtime_prepare"
grep -Fq 'guest_run_root=/run/remarkable-android-guest' "$runtime_prepare"
# shellcheck disable=SC2016
grep -Fq '"$run_root" "$guest_run_root"' "$runtime_prepare"
grep -Fq 'RM_OCI_POLICY_PRIVATE_ROOT:-/run/remarkable-android-private' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/oci-device-policy"
# shellcheck disable=SC2016  # These are literal helper source-code markers.
for policy_marker in \
        'replace_boot_arg "$temporary" androidboot.redroid_width "$RM_ANDROID_WIDTH"' \
        'replace_boot_arg "$temporary" androidboot.redroid_height "$RM_ANDROID_HEIGHT"' \
        'replace_boot_arg "$temporary" androidboot.redroid_gpu_mode "$RM_ANDROID_GPU_MODE"' \
        'RM_OCI_BOOT_STATE_SYSFS_DIR' \
        'OCI policy received an invalid boot-state sysfs directory'; do
    grep -Fq "$policy_marker" \
        "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/oci-device-policy" || {
        echo "INVALID  exact OCI policy lacks target normalization: $policy_marker" >&2
        exit 1
    }
done
for hotpatch_marker in \
        'oci-device-policy.sha256' \
        'oci-config.json.sha256' \
        '90-attended-hotpatch-no-reboot.conf' \
        "printf '[Unit]\\nFailureAction=none\\n'" \
        "guest-interface-transaction.sh' commit '\$interface_bundle'"; do
    grep -Fq "$hotpatch_marker" "$workspace_root/scripts/deploy-overlay.sh" || {
        echo "INVALID  attended hot-patch safety lacks marker: $hotpatch_marker" >&2
        exit 1
    }
done
for memguard_marker in \
        'memguard_cached_candidates()' \
        'send-trim-memory --user 0' \
        '/system/bin/am kill --user 0' \
        'RM_ANDROID_MEMGUARD_AVAILABLE_ENTER_KB:-327680' \
        'RM_ANDROID_MEMGUARD_PSI_ENTER_MILLI:-1000' \
        'psi_streak >= 3' \
        'bad_streak >= 3' \
        'memguard-status) memguard_status'; do
    grep -Fq "$memguard_marker" "$runtime_prepare" || {
        echo "INVALID  pressure-aware memory guard lacks marker: $memguard_marker" >&2
        exit 1
    }
done
if sed -n '/^memguard_cached_candidates()/,/^memguard_mem_available_kb()/p' \
        "$runtime_prepare" | grep -F '/system/bin/am force-stop' >/dev/null; then
    echo 'INVALID  memory guard can persistently stop a user package' >&2
    exit 1
fi
grep -qx 'Nice=-5' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -qx 'Type=notify' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
grep -Fq 'READY=1\nSTATUS=Frame and ink brokers ready' \
    "$workspace_root/host/src/displayd.cpp"
grep -qx 'TimeoutStopSec=10' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
startup_gate_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-startup-gate.service"
ui_ready_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-ui-ready.service"
ack_android_ui="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-ui"
grep -Fxq 'Type=notify' "$startup_gate_unit"
grep -Fxq 'Before=rm-android-sleepd.service rm-inkd.service rm-android-displayd.service rm-android-container.service' \
    "$startup_gate_unit"
grep -Fxq 'PartOf=rm-android-container.service' "$startup_gate_unit"
grep -Fq 'EVIOCGRAB' "$workspace_root/host/src/startup_gate.cpp"
grep -Fq 'Requires=rm-android-boot-success.service' "$ui_ready_unit"
grep -Fxq 'PartOf=rm-android-container.service' "$ui_ready_unit"
grep -Fxq 'ExecStart=/usr/lib/remarkable-android/ack-android-ui' "$ui_ready_unit"
[[ -x "$ack_android_ui" ]]
bash -n "$ack_android_ui"
for marker in 'remarkable_eink_ui' 'android.intent.category.HOME' \
              'home-settled' 'ui-ready-request' 'ui-ready' \
              'recovered a missing Home-settled marker'; do
    grep -Fq "$marker" "$ack_android_ui" || {
        echo "INVALID  Android UI readiness helper lacks marker: $marker" >&2
        exit 1
    }
done
if grep -Fq 'cmd role get-role-holders' "$ack_android_ui"; then
    echo 'INVALID  Android UI readiness uses an unavailable Android 13 role command' >&2
    exit 1
fi
if grep -Fq -- '--pen-refresh-state' \
        "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"; then
    echo 'INVALID  displayd can again treat finger input as pen-refresh input' >&2
    exit 1
fi
for motion_setting in \
        'Environment=RM_DISPLAYD_LATEST_MOTION=1' \
        'Environment=RM_DISPLAYD_MOTION_MAX_FRAME_AGE_MS=250' \
        'Environment=RM_DISPLAYD_MOTION_MAX_STALE_DROPS=1' \
        'Environment=RM_DISPLAYD_MOTION_MAX_TAIL_MS=1200' \
        'Environment=RM_DISPLAYD_MOTION_TOUCH_SLOP=32' \
        'Environment=RM_DISPLAYD_REPAIR_GUARD_MS=0' \
        'Environment=RM_DISPLAYD_MOTION_FLASH_DEBT_PERCENT=800' \
        'Environment=RM_DISPLAYD_MOTION_READY_FILE=/run/remarkable-android/android-ready' \
        'Environment=RM_DISPLAYD_MOTION_READY_GRACE_MS=0'; do
    grep -qx "$motion_setting" \
        "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
done
# Verify the literal variable use in the payload script.
# shellcheck disable=SC2016
grep -Fq ': > "$runtime_success_dir/android-ready"' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-boot"
grep -Fq 'Android is not the persistent boot target' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-boot"
grep -Fq "check 'Android remains the persistent boot target'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq '"boot-android"' "$workspace_root/deployment/rmdeploy.py"
grep -Fq 'A healthy Android boot clears the counter, stays selected' \
    "$workspace_root/deployment/rmdeploy.py"
if grep -Fq 'boot-once' "$workspace_root/deployment/rmdeploy.py"; then
    echo 'INVALID  developer deployment still advertises one-shot Android boot' >&2
    exit 1
fi
grep -Fxq 'ExecStopPost=-/bin/rm -f /run/remarkable-android/android-ready' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-boot-success.service"
idle_policy="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/android-idle-policy"
idle_policy_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-idle-policy.service"
# shellcheck disable=SC2016 # Assert literal helper source, not a local expansion.
grep -Fq 'device_config put device_idle "$1" "$2"' "$idle_policy"
grep -Fq 'readonly inactive_ms=60000' "$idle_policy"
grep -Fq 'readonly idle_after_inactive_ms=60000' "$idle_policy"
grep -Fq 'dumpsys deviceidle force-inactive' "$idle_policy"
grep -Fq 'dumpsys deviceidle unforce' "$idle_policy"
grep -Fxq 'After=rm-android-boot-success.service' "$idle_policy_unit"
grep -Fxq 'PartOf=rm-android-container.service' "$idle_policy_unit"
grep -Fxq 'ExecStart=/usr/lib/remarkable-android/android-idle-policy' "$idle_policy_unit"
bluetooth_bridge_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-btd.service"
bluetooth_owner_gate="$workspace_root/packaging/rootfs/usr/lib/systemd/system/bluetooth.service.d/90-rm-android-owner.conf"
grep -Fxq 'Type=notify' "$bluetooth_bridge_unit"
grep -Fxq 'PartOf=rm-android-container.service' "$bluetooth_bridge_unit"
grep -Fxq 'ExecStartPre=/bin/touch /run/rm-android-btd.owner' "$bluetooth_bridge_unit"
grep -Fxq 'ExecStop=-/usr/lib/remarkable-android/bluetooth-quiesce' \
    "$bluetooth_bridge_unit"
grep -Fxq 'ExecStopPost=/bin/rm -f /run/rm-android-btd.owner' "$bluetooth_bridge_unit"
grep -Fq -- '--recovery-helper /usr/lib/remarkable-android/bluetooth-recover' \
    "$bluetooth_bridge_unit"
grep -Fxq 'TimeoutStartSec=60' "$bluetooth_bridge_unit"
grep -Fxq 'TimeoutStopSec=10' "$bluetooth_bridge_unit"
grep -Fxq 'ConditionPathExists=!/run/rm-android-btd.owner' "$bluetooth_owner_gate"
grep -qx 'Nice=-10' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-inkd.service"
grep -Fq -- '--pen-refresh-state /run/remarkable-android/pen-refresh-active' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-inkd.service"
grep -Fxq 'ProtectHome=yes' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-inkd.service"
session_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sessiond.service"
control_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
for legacy_boot_selector in \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-bootmenu.service" \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-stock-next.service" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/select-stock-next" \
    "$workspace_root/host/src/bootmenu.cpp"; do
    [[ ! -e "$legacy_boot_selector" ]] || {
        echo "INVALID  legacy boot selector remains: $legacy_boot_selector" >&2
        exit 1
    }
done
overlay_deployer="$workspace_root/scripts/deploy-overlay.sh"
grep -Fq '[ -S /run/remarkable-android-guest/display-snapshot.sock ]' \
    "$overlay_deployer" || {
    echo 'INVALID  hot-patch readiness does not attest the capture socket' >&2
    exit 1
}
grep -Fq 'Dropping stale ART overrides for replaced system artifacts' \
    "$overlay_deployer" || {
    echo 'INVALID  hot-patch does not remove stale data-side ART overrides' >&2
    exit 1
}
grep -Fq '/data/system/package_cache </dev/null' "$overlay_deployer" || {
    echo 'INVALID  parser-cache cleanup can consume the remaining deploy script' >&2
    exit 1
}
for retry_marker in reconcile_retry_dropin_backup preserve_first_dropin_backup; do
    grep -Fq "$retry_marker" "$overlay_deployer" || {
        echo "INVALID  hot-patch is not idempotent at drop-in backup step: $retry_marker" >&2
        exit 1
    }
done
grep -Fq "check 'canonical snapshot socket exists'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test" || {
    echo 'INVALID  device smoke test does not attest the capture socket' >&2
    exit 1
}
xovi_cleanup_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-xovi-overlay-cleanup.service"
xovi_appload_root="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/appload/switch-to-android"
xovi_appload_manifest="$xovi_appload_root/manifest.json"
xovi_appload_launcher="$xovi_appload_root/backend/entry"
xovi_appload_frontend="$xovi_appload_root/resources.rcc"
xovi_stock_menu="$workspace_root/$RM_STOCK_MENU_BUILD_DIR/usr/lib/remarkable-android/stock-menu"
xovi_menu_patch="$workspace_root/$RM_STOCK_MENU_PATCH"
xovi_menu_bridge="$xovi_stock_menu/extensions.d/rm-android-session-bridge.so"
xovi_resource_rebuilder="$xovi_stock_menu/extensions.d/qt-resource-rebuilder.so"
xochitl_guard="$workspace_root/packaging/rootfs/etc/systemd/system/xochitl.service.d/zz-rm-session.conf"
grep -Fxq 'ReadWritePaths=/run/systemd/system/xochitl.service.d' "$session_unit"
grep -Fxq 'ReadWritePaths=-/home/root/xovi/exthome/appload' "$session_unit"
grep -Fxq 'ReadWritePaths=-/home/root/xovi/extensions.d' "$session_unit"
grep -Fxq 'ReadWritePaths=-/home/root/xovi/exthome/qt-resource-rebuilder' "$session_unit"
grep -Fxq 'ReadWritePaths=/home/root/.local/share/remarkable-android' "$control_unit"
grep -Eq '^After=.*rm-android-displayd\.service' "$control_unit"
grep -Eq '^Wants=.*rm-android-displayd\.service' "$control_unit"
# These markers are intentionally literal source fragments; expanding them in
# the verifier would stop it from checking the variable-based build script.
# shellcheck disable=SC2016
for marker in 'runtime_dir="$workspace_root/$RM_ANDROID_RUNTIME_DIR"' \
              'target_stage="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"' \
              'broker="$target_stage/usr/sbin/rm-androidd"' \
              'displayd="$target_stage/usr/sbin/rm-android-displayd"' \
              'startup_gate="$target_stage/usr/sbin/rm-android-startup-gate"' \
              'startup_image_source="$target_stage/usr/share/remarkable-android/android-starting.jpg"' \
              'inkd="$target_stage/usr/sbin/rm-inkd"' \
              'sleepd="$target_stage/usr/sbin/rm-android-sleepd"' \
              'quill="$target_stage/usr/lib/libquill.so"' \
              'packaging/rootfs/usr/lib/remarkable-android/runtime-prepare' \
              'rm-androidd.sha256' \
              'rm-android-displayd.sha256' \
              'rm-android-startup-gate.sha256' \
              'rm-android-startup-gate.service.sha256' \
              'rm-android-ui-ready.service.sha256' \
              'ack-android-ui.sha256' \
              'android-starting.jpg.sha256' \
              'rm-inkd.sha256' \
              'rm-android-sleepd.sha256' \
              'rm-android-sleepd.service.sha256' \
              'libquill.so.sha256' \
              'rm-android-displayd-runtime-override.conf.sha256' \
              'rm-inkd-runtime-override.conf.sha256' \
              'runtime-prepare.sha256' \
              'runtime-assets.sha256.sha256' \
              'rm-android-container.service.sha256' \
              "'activity_generation=' 'cold_start=' 'activity_edge'" \
              "'component_generation=' 'component_edge'" \
              "'transition_generation=' 'transition_edge' 'reader_pages='" \
              '/run/systemd/system/rm-androidd.service' \
              '/run/systemd/system/rm-android-displayd.service' \
              '/run/systemd/system/rm-android-startup-gate.service' \
              '/run/systemd/system/rm-android-ui-ready.service' \
              '/run/systemd/system/rm-android-displayd.service.d' \
              '/run/systemd/system/rm-inkd.service' \
              '/run/systemd/system/rm-inkd.service.d' \
              '/run/systemd/system/rm-android-sleepd.service' \
              '/run/systemd/system/rm-android-sleepd.service.d' \
              '/run/remarkable-android/rm-inkd.hotpatch-' \
              '/run/remarkable-android/rm-android-startup-gate.hotpatch-' \
              'Runtime ink-daemon copy failed its checksum.' \
              'Paired sleep coordinator did not receive the current guest lease.' \
              '/run/systemd/system/rm-android-container.service' \
              'RM_ANDROID_ASSET_MANIFEST=' \
              'RM_ANDROID_CUSTOM_IMAGE=' \
              'runtime-only overlay' \
              'trusted_manifest_before=' \
              'canonical_overlay_before=' \
              'canonical_overlay_after' \
              'old_container_pid=' \
              'current_container_pid=' \
              'Display stack attested' \
              'Startup input shield did not complete the exact Home handoff.' \
              'DropInPaths' \
              'systemctl daemon-reload' \
              'activity_generation=0' \
              'cold_start=0' \
              'component_generation=0' \
              'transition_generation=[0-9]+' \
              'reader_pages=([0-9]|1[0-9]|20)' \
              'wc -l < /run/remarkable-android-guest/display-mode' \
              '" = 6 ]'; do
    grep -Fq "$marker" "$overlay_deployer" || {
        echo "INVALID  overlay deployer does not pair the activity-aware broker: $marker" >&2
        exit 1
    }
done
# shellcheck disable=SC2016 # Assert literal deploy-script diagnostics.
for target_guard in \
        'tr '\''\000'\'' '\'' '\'' < /proc/device-tree/compatible' \
        'scripts/resolve-device-target.sh' \
        'Refusing $requested_target hot-patch artifacts on connected $detected_target hardware.' \
        'Sleep-coordinator hot-patch does not match $RM_DEVICE_FAMILY panel hardware.'; do
    grep -Fq "$target_guard" "$overlay_deployer" || {
        echo "INVALID  overlay deployer lacks connected-target guard: $target_guard" >&2
        exit 1
    }
done
target_resolver="$workspace_root/scripts/resolve-device-target.sh"
[[ -x "$target_resolver" ]]
grep -Fq '*imx93*) detected_target=chiappa' "$target_resolver"
grep -Fq '*imx8mm*) detected_target=ferrari' "$target_resolver"
if grep -Eq 'mount[[:space:]]+-o[[:space:]]+remount|sed -i.*runtime-assets\.sha256' \
        "$overlay_deployer"; then
    echo 'INVALID  overlay hot-patch mutates the active root trust manifest' >&2
    exit 1
fi
grep -Fq 'systemctl --job-mode=ignore-dependencies restart rm-androidd' \
    "$overlay_deployer" || {
    echo 'INVALID  overlay deployer no longer rebinds the paired control broker' >&2
    exit 1
}
grep -Fq 'systemctl --job-mode=ignore-dependencies restart rm-android-displayd' \
    "$overlay_deployer" || {
    echo 'INVALID  overlay deployer no longer activates the paired display stack' >&2
    exit 1
}
grep -Fq 'systemctl --job-mode=ignore-dependencies restart rm-inkd' \
    "$overlay_deployer" || {
    echo 'INVALID  overlay deployer no longer activates the paired ink daemon' >&2
    exit 1
}
[[ -x "$xovi_appload_launcher" ]]
[[ -s "$xovi_appload_frontend" ]]
verify_aarch64 "$xovi_stock_menu/xovi.so"
verify_aarch64 "$xovi_resource_rebuilder"
verify_aarch64 "$xovi_menu_bridge"
readelf -S "$xovi_menu_bridge" | grep -F '.xovi' >/dev/null
for source_pin in \
    $'xovi\thttps://github.com/asivery/xovi.git\t0c8d5269b55c851901d4e4a754dc2d7deab40b17\tGPL-3.0-only' \
    $'rm-xovi-extensions\thttps://github.com/asivery/rm-xovi-extensions.git\t7874154dba6793cc68a15fae0fb9dd272c4ed20a\tGPL-3.0-only' \
    $'qmldiff\thttps://github.com/asivery/QMLDiff.git\t25681c3cc7addb93fdbb41ceac1f1bdce8b2625d\tGPL-3.0-only'; do
    grep -Fxq "$source_pin" "$workspace_root/manifests/stock-menu-sources.tsv"
done
for qmd_marker in \
    'AFFECT /qml/device/view/navigator/Sidebar.qml' \
    'IMPORT io.github.chalidm.RemarkableAndroid 1.0' \
    'TRAVERSE FocusScope#root > ColumnLayout#filterColumn' \
    'LOCATE AFTER ArkControls.SidebarItem#settingsButton' \
    'id: androidSessionButton' \
    'text: qsTr("Android")' \
    'androidSessionBridge.requestAndroid()'; do
    grep -Fq "$qmd_marker" "$xovi_menu_patch" || {
        echo "INVALID  direct Android menu patch lacks: $qmd_marker" >&2
        exit 1
    }
done
grep -Fq '/usr/lib/remarkable-android/appload/switch-to-android/backend/entry' \
    "$workspace_root/xovi/stock-menu/bridge/AndroidSessionBridge.cpp"
for bridge_marker in 'QQuickPaintedItem' 'session-switching.jpg' \
                     'QQuickWindow::frameSwapped' 'requestPending_'; do
    grep -Fq "$bridge_marker" \
        "$workspace_root/xovi/stock-menu/bridge/AndroidSessionBridge.cpp" \
        "$workspace_root/xovi/stock-menu/bridge/AndroidSessionBridge.hpp" || {
        echo "INVALID  direct Android menu lacks immediate feedback: $bridge_marker" >&2
        exit 1
    }
done
switch_backend="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/appload/switch-to-android/backend/entry"
sh -n "$switch_backend"
grep -Fq 'android|degraded-android|to-android|recovering' "$switch_backend" || {
    echo 'INVALID  stock switch helper does not wait for broker acknowledgement' >&2
    exit 1
}
if grep -RFiq 'qt-command-executor' "$workspace_root/xovi/stock-menu"; then
    echo 'INVALID  direct Android menu exposes the generic XOVI command executor' >&2
    exit 1
fi
python3 - "$xovi_appload_manifest" <<'PY'
import json
import pathlib
import sys

manifest = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
expected = {
    "name": "Switch to Android",
    "loadsBackend": True,
    "entry": "/ui/switch.qml",
    "canHaveMultipleFrontends": False,
}
for key, value in expected.items():
    if manifest.get(key) != value:
        raise SystemExit(f"AppLoad Android launcher has invalid {key!r}")
PY
grep -Fq "temporary=\$request_directory/.request-appload.\$\$" "$xovi_appload_launcher"
grep -Fq "printf 'android\\n' > \"\$temporary\"" "$xovi_appload_launcher"
grep -Fq "mv -f \"\$temporary\" \"\$request_file\"" "$xovi_appload_launcher"
# Exercise the shipped backend script itself against an isolated request
# directory. Only the path assignment is replaced; AppLoad invokes the exact
# same script as the application backend with its packaged default.
appload_test_root="$(mktemp -d)"
trap 'rm -rf "$appload_test_root"' EXIT
appload_test_directory="$appload_test_root/run/rm-session"
appload_test_launcher="$appload_test_root/switch-to-android"
mkdir -p "$appload_test_directory"
sed "s|^request_directory=/run/rm-session\$|request_directory=$appload_test_directory|" \
    "$xovi_appload_launcher" > "$appload_test_launcher"
chmod 0755 "$appload_test_launcher"
printf 'stock\n' > "$appload_test_directory/state"
"$appload_test_launcher" &
appload_test_pid=$!
for _ in {1..50}; do
    [[ -e "$appload_test_directory/request" ]] && break
    sleep 0.02
done
grep -Fxq android "$appload_test_directory/request"
printf 'to-android\n' > "$appload_test_directory/state"
wait "$appload_test_pid"
if find "$appload_test_directory" -maxdepth 1 -name '.request-appload.*' \
        -print -quit | grep -q .; then
    echo 'INVALID  AppLoad Android launcher left an incomplete request behind' >&2
    exit 1
fi
printf 'stock\n' > "$appload_test_directory/state"
rm -f "$appload_test_directory/request"
"$appload_test_launcher" &
appload_test_pid=$!
for _ in {1..50}; do
    [[ -e "$appload_test_directory/request" ]] && break
    sleep 0.02
done
grep -Fxq android "$appload_test_directory/request"
printf 'failed\n' > "$appload_test_directory/state"
if wait "$appload_test_pid"; then
    echo 'INVALID  AppLoad Android launcher ignores broker rejection' >&2
    exit 1
fi
printf 'android\n' > "$appload_test_directory/state"
rm -f "$appload_test_directory/request"
if "$appload_test_launcher"; then
    echo 'INVALID  AppLoad Android launcher accepts requests outside stock' >&2
    exit 1
fi
[[ ! -e "$appload_test_directory/request" ]]
rm -rf "$appload_test_root"
trap - EXIT
grep -Fxq 'ConditionPathExists=/run/rm-session/xovi-overlay-cleanup-allowed' \
    "$xovi_cleanup_unit"
grep -Fxq 'ConditionPathIsMountPoint=/etc/systemd/system/xochitl.service.d' \
    "$xovi_cleanup_unit"
grep -Fxq 'ExecStart=/bin/umount /etc/systemd/system/xochitl.service.d' \
    "$xovi_cleanup_unit"
grep -Fxq 'd /run/systemd/system/xochitl.service.d 0755 root root -' \
    "$workspace_root/packaging/rootfs/usr/lib/tmpfiles.d/remarkable-android.conf"
for guard_line in \
    'ConditionPathExists=/run/rm-session/xochitl-allowed' \
    'OnFailure=' \
    'Conflicts=rm-android-displayd.service' \
    'After=rm-android-displayd.service'; do
    grep -Fxq "$guard_line" "$xochitl_guard" || {
        echo "INVALID  xochitl session gate lacks: $guard_line" >&2
        exit 1
    }
done
sleep_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
grep -Fq 'ExecStart=/usr/sbin/rm-android-sleepd' "$sleep_unit"
grep -Fq -- '--hall-device /dev/remarkable-hall' "$sleep_unit"
grep -Fq -- '--marker-device /dev/remarkable-marker' "$sleep_unit"
grep -Fq -- '--display-tuning-file /run/remarkable-android/display-tuning' "$sleep_unit"
grep -Fq -- '--eink-tuning-preferences /var/lib/remarkable-android/data/android-data/data/com.remarkable.eink.center/shared_prefs/eink_tuning.xml' "$sleep_unit"
grep -Fq -- '--wifi-sleep-restore-marker /home/root/.local/share/remarkable-android/wifi-sleep-restore' "$sleep_unit"
grep -Fq 'remarkable-android-sleep > /sys/power/wake_lock' "$sleep_unit"
grep -Fxq 'ExecStartPre=/bin/mkdir -p /run/remarkable-android-guest' "$sleep_unit"
grep -Fxq 'ReadWritePaths=-/run/remarkable-android-guest' "$sleep_unit"
grep -Fxq 'ReadWritePaths=/home/root/.local/share/remarkable-android' "$sleep_unit"
sleepd_binary="$target_output/usr/sbin/rm-android-sleepd"
strings "$sleepd_binary" |
    grep -F '/sys/bus/i2c/devices/1-0048/vpdd_timeout_ms' >/dev/null || {
    echo 'INVALID  Paper Pro sleep coordinator lacks its panel PMIC path' >&2
    exit 1
}
strings "$sleepd_binary" | grep -Fx '1-0048' >/dev/null || {
    echo 'INVALID  Paper Pro sleep coordinator lacks its panel wake-source name' >&2
    exit 1
}
strings "$sleepd_binary" | grep -Fx 'gpio-hall-sensors' >/dev/null || {
    echo 'INVALID  sleep coordinator lacks the mandatory Hall wake source' >&2
    exit 1
}
if strings "$sleepd_binary" |
        grep -F '/sys/bus/i2c/devices/0-0048/vpdd_timeout_ms' >/dev/null; then
    echo 'INVALID  Paper Pro sleep coordinator retains the Move panel PMIC path' >&2
    exit 1
fi
if strings "$sleepd_binary" | grep -Fx '0-0048' >/dev/null; then
    echo 'INVALID  Paper Pro sleep coordinator retains the Move panel wake-source name' >&2
    exit 1
fi
host_payload_builder="$workspace_root/scripts/build-host-payload.sh"
# shellcheck disable=SC2016 # Assert literal build-script source markers.
for payload_sleep_guard in \
        '"$target_stage/usr/sbin/rm-android-sleepd.sha256"' \
        'sha256sum --strict -c rm-android-sleepd.sha256' \
        'Sleep coordinator in the host stage does not match $RM_DEVICE_FAMILY.'; do
    grep -Fq "$payload_sleep_guard" "$host_payload_builder" || {
        echo "INVALID  host payload lacks sleep target guard: $payload_sleep_guard" >&2
        exit 1
    }
done
for charger in max77963-charger max77818-charger; do
    grep -Fq "/sys/class/power_supply/$charger/charger_mode" "$sleep_unit" || {
        echo "INVALID  sleep coordinator sandbox omits $charger" >&2
        exit 1
    }
    grep -Fq "KERNEL==\"$charger\"" \
        "$workspace_root/packaging/rootfs/usr/lib/udev/rules.d/91-remarkable-android-usb-state.rules" || {
        echo "INVALID  USB state rule omits $charger" >&2
        exit 1
    }
done
grep -Fq 'network_manager_wake_lock_releases_' \
    "$workspace_root/host/src/sleepd.cpp"
for wifi_sleep_marker in keep_wifi_awake_during_sleep \
                         prepare_guest_wifi_for_standby \
                         restore_guest_wifi_after_wake; do
    grep -Fq "$wifi_sleep_marker" "$workspace_root/host/src/sleepd.cpp" || {
        echo "INVALID  sleep coordinator lacks guest Wi-Fi policy: $wifi_sleep_marker" >&2
        exit 1
    }
done
strings "$sleepd_binary" | grep -Fx 'keep_wifi_awake_during_sleep' >/dev/null || {
    echo 'INVALID  sleep coordinator binary lacks standby Wi-Fi policy' >&2
    exit 1
}
grep -Fq "check 'sleep coordinator executable matches the target panel PMIC'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "check 'sleep coordinator can resolve the target panel state'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "check 'sleep coordinator requires an enabled Hall wake source'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'background_rtc_candidate' "$workspace_root/host/src/sleepd.cpp"
grep -Fq 'sleep-wake-history.json' "$workspace_root/host/src/sleepd.cpp"
grep -Fq 'EVIOCGRAB' "$workspace_root/host/src/sleepd.cpp"
grep -Fq 'if (::ioctl(fd_, EVIOCGKEY(sizeof(keys)), keys.data()) < 0)' \
    "$workspace_root/host/src/sleepd.cpp"
grep -Fq 'repair_idle_android_transition_guard' \
    "$workspace_root/host/src/sessiond.cpp"
grep -Fq 'release_legacy_stock_sleep_masks' \
    "$workspace_root/host/src/sessiond.cpp"
if grep -Fq 'kernel_wake_lock_named(legacy_stock_session_lock, true)' \
        "$workspace_root/host/src/sessiond.cpp"; then
    echo 'INVALID  session broker still acquires the legacy stock wake lock' >&2
    exit 1
fi
stock_mask_block="$(awk '
    /stock_session_masks\{\{/ { capture = 1 }
    capture { print }
    capture && /\}\};/ { exit }
' "$workspace_root/host/src/sessiond.cpp")"
for obsolete_unit in sleep.target suspend.target; do
    if grep -Fq "\"$obsolete_unit\"" <<< "$stock_mask_block"; then
        echo "INVALID  stock session still masks $obsolete_unit" >&2
        exit 1
    fi
done
grep -Fq 'final BroadcastReceiver.PendingResult pending = goAsync()' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayModeService.java"
grep -Fq 'pending.finish()' \
    "$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/DisplayModeService.java"
wifi_handoff="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/wifi-handoff"
bash -n "$wifi_handoff"
for marker in 'nmcli device set wlan0 managed no' 'publish_owner guest' \
              'host_phy_ready' 'wlan0/phy80211' 'repair_split_radio' \
              'wifi-generation' 'wifi-split-recovery' \
              '/system/bin/stop wificond' 'exit 75'; do
    grep -Fq "$marker" "$wifi_handoff" || {
        echo "INVALID  Wi-Fi handoff lacks combo-radio recovery marker: $marker" >&2
        exit 1
    }
done
wifi_handoff_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-wifi-handoff.service"
grep -Fxq 'Restart=on-failure' "$wifi_handoff_unit"
grep -Fxq 'RestartSec=5' "$wifi_handoff_unit"
input_rules="$workspace_root/packaging/rootfs/usr/lib/udev/rules.d/90-remarkable-android-input.rules"
grep -Fq 'ATTRS{name}=="Hall effect sensors", SYMLINK+="remarkable-hall"' "$input_rules"
runtime_prepare="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq '/dev/remarkable-hall' "$runtime_prepare"
if grep -Fq 'remarkable-android-display' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"; then
    echo 'INVALID  display daemon still owns the lifetime suspend lock' >&2
    exit 1
fi
sleep_hook="$workspace_root/packaging/rootfs/usr/lib/systemd/system-sleep/remarkable-android"
# shellcheck disable=SC2016  # match the hook's literal $runtime variable too
if grep -Eq 'runc.*(pause|resume)|"\$runtime"[[:space:]]+(pause|resume)' "$sleep_hook"; then
    echo 'INVALID  system-sleep hook still freezes the Android guest' >&2
    exit 1
fi
# A resume from hibernation passes through U-Boot and counts as a boot attempt.
# Stock's own reset hook is masked on the Android slot, so the port must give an
# acknowledged boot its acknowledgement back, and may never select a slot there.
restore_ack="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/restore-boot-acknowledgement"
require_file "$restore_ack"
grep -Fq '/usr/lib/remarkable-android/restore-boot-acknowledgement' "$sleep_hook" || {
    echo 'INVALID  system-sleep hook does not restore the boot acknowledgement after a resume' >&2
    exit 1
}
grep -Fq 'acknowledged-boot' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-boot" || {
    echo 'INVALID  boot acknowledgement does not record the boot it belongs to' >&2
    exit 1
}
if grep -Eq -- '--execute|boot_flow|swu_status' "$restore_ack"; then
    echo 'INVALID  resume acknowledgement writes more than the Android failure counter' >&2
    exit 1
fi

echo 'Verifying the deployable host payload...'
require_file "$stock_writer_manifest"
require_file "$third_party_manifest"
python3 - "$stock_writer_manifest" <<'PY'
import pathlib
import re
import sys

manifest = pathlib.Path(sys.argv[1])
entries = []
for line in manifest.read_text(encoding="utf-8").splitlines():
    match = re.fullmatch(r"([0-9a-f]{64})  ([^/][^\0]*)", line)
    if not match:
        raise SystemExit(f"malformed stock boot-writer manifest line: {line!r}")
    path = pathlib.PurePosixPath(match.group(2))
    if ".." in path.parts or path.is_absolute():
        raise SystemExit(f"unsafe stock boot-writer path: {path}")
    entries.append(str(path))
if len(entries) != 9 or len(set(entries)) != len(entries):
    raise SystemExit("stock boot-writer manifest must contain nine unique reviewed paths")
print("OK       exact stock boot-writer baseline manifest")
PY
# The inherited third-party manifest may be empty - an OTA writes a fresh rootfs
# and removes owner-installed units - so what is verified is that every listed
# entry is well formed and that the builder still refuses any owner-installed
# unit reaching shared /home that is not listed.
python3 - "$third_party_manifest" <<'PY'
import pathlib
import re
import sys

manifest = pathlib.Path(sys.argv[1])
seen = set()
for line in manifest.read_text(encoding="utf-8").splitlines():
    if not line.strip():
        continue
    match = re.fullmatch(r"([0-9a-f]{64})  ([^/][^\0]*)", line)
    if not match:
        raise SystemExit(f"malformed inherited third-party manifest line: {line!r}")
    path = pathlib.PurePosixPath(match.group(2))
    if ".." in path.parts or path.is_absolute():
        raise SystemExit(f"unsafe inherited third-party path: {path}")
    if str(path) in seen:
        raise SystemExit(f"duplicate inherited third-party path: {path}")
    seen.add(str(path))
print(f"OK       inherited third-party manifest ({len(seen)} reviewed entries)")
PY
grep -Fq 'Unreviewed inherited third-party unit reaches shared /home' \
    "$workspace_root/scripts/build-android-host-image.sh"
# shellcheck disable=SC2016 # Match the builder's literal selected-profile variable.
grep -Fq 'writer_manifest="$workspace_root/$RM_STOCK_BOOT_WRITER_MANIFEST"' \
    "$workspace_root/scripts/build-android-host-image.sh"
# shellcheck disable=SC2016 # Match the builder's literal selected-profile variable.
grep -Fq 'third_party_manifest="$workspace_root/$RM_STOCK_THIRD_PARTY_MANIFEST"' \
    "$workspace_root/scripts/build-android-host-image.sh"
grep -Fq "usr/sbin/rm-slotctl\\n" \
    "$workspace_root/scripts/build-android-host-image.sh"
grep -Fq '@RM_BOOT_STATE_SYSFS_DIR@' \
    "$workspace_root/scripts/build-android-host-image.sh"
grep -Fq 'if (( enable_test_return ))' \
    "$workspace_root/scripts/build-android-host-image.sh"
grep -Fq "RM_ANDROID_DEVICE_NAME=\$android_device_name_q" \
    "$workspace_root/scripts/build-android-host-image.sh"
# Xochitl must be session-gated, not masked: the drop-in carries the
# ConditionPathExists gate and the OnFailure reset, and the builder must
# remove every stock enablement link (docs/SESSION_SWITCH.md).
grep -Fq 'xochitl.service.d/zz-rm-session.conf' \
    "$workspace_root/scripts/build-android-host-image.sh"
for android_slot_mask in boot-reason-check.service \
        boot-reason-check-shutdown.service rm-apply-ota.service \
        rm-emergency.service rm-reset-boot-count.service rm-sanity.service \
        rm-sanity.timer swupdate.service swupdate.socket \
        swupdate-progress.service update-engine.service xovi-boot.service \
        xovi-tripletap.service; do
    grep -Fq "$android_slot_mask" "$workspace_root/scripts/build-android-host-image.sh" || {
        echo "INVALID  offline image builder omits Android-slot mask $android_slot_mask" >&2
        exit 1
    }
done
# shellcheck disable=SC2016  # the $mountpoint below is a literal to match
if grep -Fq 'ln -s /dev/null "$mountpoint/etc/systemd/system/xochitl.service"' \
    "$workspace_root/scripts/build-android-host-image.sh"; then
    echo 'INVALID  offline image builder still masks xochitl; the session gate replaced the mask' >&2
    exit 1
fi
for artifact in remarkable-android-host-payload.tar redroid-rootfs.squashfs \
                remarkable-android-overlay.squashfs android-data.ext4; do
    verify_sidecar "$payload_output/$artifact"
done
(cd "$payload_output" && sha256sum --quiet --strict -c SHA256SUMS)
tar_listing="$(tar -tf "$payload_output/remarkable-android-host-payload.tar")"
for path in ./boot/fitImage ./usr/bin/runc ./usr/sbin/rm-slotctl \
            ./usr/sbin/rm-android-startup-gate \
            ./usr/sbin/rm-android-home-unlock \
            ./usr/sbin/rm-android-powerd \
            ./usr/sbin/rm-android-sessiond ./usr/sbin/rm-session-splash \
            ./usr/sbin/rm-android-sleepd ./usr/sbin/rm-android-sleepctl \
            ./usr/sbin/rm-android-usbd ./usr/sbin/rm-android-btd \
            ./usr/share/remarkable-android/session-switching.jpg \
            ./usr/share/remarkable-android/android-starting.jpg \
            ./usr/lib/remarkable-android/bin/ip \
            ./usr/lib/remarkable-android/gpu-prepare \
            ./usr/lib/remarkable-android/bluetooth-recover \
            ./usr/lib/remarkable-android/bluetooth-quiesce \
            ./usr/lib/remarkable-android/android-idle-policy \
            ./usr/lib/remarkable-android/android13-test-return \
            ./usr/lib/remarkable-android/restore-boot-acknowledgement \
            ./usr/lib/remarkable-android/ack-android-ui \
            ./usr/lib/remarkable-android/kernel-release \
            ./usr/lib/remarkable-android/runtime-assets.sha256 \
            ./usr/lib/systemd/system/rm-android-powerd.service \
            ./usr/lib/systemd/system/rm-android-sessiond.service \
            ./usr/lib/systemd/system/rm-xovi-overlay-cleanup.service \
            ./usr/lib/systemd/system/rm-android-sleepd.service \
            ./usr/lib/systemd/system/rm-android-idle-policy.service \
            ./usr/lib/systemd/system/rm-android-btd.service \
            ./usr/lib/systemd/system/bluetooth.service.d/90-rm-android-owner.conf \
            ./usr/lib/systemd/system/rm-android-usb-ffs.service \
            ./usr/lib/systemd/system/rm-android-usbd.service \
            ./usr/lib/systemd/system/rm-android-runtime-stage.service \
            ./usr/lib/systemd/system/rm-android-startup-gate.service \
            ./usr/lib/systemd/system/rm-android-home-unlock.service \
            ./usr/lib/systemd/system/rm-android-unlock-ui.service \
            ./usr/lib/systemd/system/rm-android-ui-ready.service \
            ./usr/lib/systemd/system/rm-android-test-return.timer \
            ./usr/sbin/rm-sync-fence-test \
            ./usr/lib/udev/rules.d/90-remarkable-android-input.rules \
            ./usr/lib/udev/rules.d/91-remarkable-android-usb-state.rules \
            ./usr/lib/remarkable-android/appload/switch-to-android/manifest.json \
            ./usr/lib/remarkable-android/appload/switch-to-android/resources.rcc \
            ./usr/lib/remarkable-android/appload/switch-to-android/backend/entry \
            ./usr/lib/remarkable-android/stock-menu/xovi.so \
            ./usr/lib/remarkable-android/stock-menu/extensions.d/qt-resource-rebuilder.so \
            ./usr/lib/remarkable-android/stock-menu/extensions.d/rm-android-session-bridge.so \
            ./usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd \
            ./usr/lib/remarkable-android/stock-menu/services/xochitl.service/extensions.d \
            ./usr/lib/remarkable-android/stock-menu/services/xochitl.service/exthome \
            ./usr/share/licenses/remarkable-android-stock-menu/NOTICE \
            ./usr/share/licenses/remarkable-android-stock-menu/XOVI-GPL-3.0.txt \
            ./usr/share/licenses/remarkable-android-stock-menu/rm-xovi-extensions-GPL-3.0.txt \
            ./usr/share/licenses/remarkable-android-stock-menu/QMLDiff-GPL-3.0.txt \
            ./usr/share/licenses/remarkable-android-stock-menu/RUST-DEPENDENCIES.tsv \
            ./etc/modprobe.d/remarkable-android-etnaviv.conf \
            ./etc/systemd/system/xochitl.service.d/zz-rm-session.conf; do
    grep -Fxq "$path" <<< "$tar_listing"
done
for legacy_path in ./usr/sbin/rm-android-bootmenu \
        ./usr/lib/remarkable-android/select-stock-next \
        ./usr/lib/systemd/system/rm-android-bootmenu.service \
        ./usr/lib/systemd/system/rm-stock-next.service; do
    if grep -Fxq "$legacy_path" <<< "$tar_listing"; then
        echo "INVALID  host payload still contains legacy boot selector: $legacy_path" >&2
        exit 1
    fi
done
verify_tar_member() {
    local member="$1" source="$2"
    tar -xOf "$payload_output/remarkable-android-host-payload.tar" "$member" |
        cmp -s "$source" - || {
        echo "INVALID  payload member differs from its authored/built source: $member" >&2
        exit 1
    }
}
verify_tar_member ./boot/fitImage "$kernel_output/fitImage"
verify_tar_member ./usr/sbin/rm-slotctl "$target_output/usr/sbin/rm-slotctl"
verify_tar_member ./usr/sbin/rm-android-startup-gate \
    "$target_output/usr/sbin/rm-android-startup-gate"
verify_tar_member ./usr/sbin/rm-android-home-unlock \
    "$target_output/usr/sbin/rm-android-home-unlock"
for unlock_unit in rm-android-home-unlock rm-android-unlock-ui \
        rm-android-startup-gate rm-android-displayd rm-android-sleepd \
        rm-androidd rm-inkd rm-android-container rm-android-sessiond; do
    verify_tar_member "./usr/lib/systemd/system/$unlock_unit.service" \
        "$workspace_root/packaging/rootfs/usr/lib/systemd/system/$unlock_unit.service"
done
verify_tar_member ./usr/lib/remarkable-android/bin/ip \
    "$target_output/usr/lib/remarkable-android/bin/ip"
for module_path in \
    drivers/bluetooth/btnxpuart.ko \
    drivers/input/touchscreen/elants_spi.ko \
    drivers/gpu/drm/etnaviv/etnaviv.ko \
    drivers/gpu/drm/scheduler/gpu-sched.ko \
    net/netfilter/nfnetlink.ko \
    net/netfilter/nfnetlink_log.ko; do
    verify_tar_member "./usr/lib/modules/$kernel_release/kernel/$module_path" \
        "$kernel_output/modules/lib/modules/$kernel_release/kernel/$module_path"
done
verify_tar_member "./usr/lib/modules/$kernel_release/extra/rm_sync_fence.ko" \
    "$kernel_output/modules/lib/modules/$kernel_release/extra/rm_sync_fence.ko"
verify_tar_member ./usr/lib/remarkable-android/runtime-prepare \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
verify_tar_member ./usr/lib/remarkable-android/sync-developer-password \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/sync-developer-password"
verify_tar_member ./usr/lib/remarkable-android/bluetooth-recover \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/bluetooth-recover"
verify_tar_member ./usr/lib/remarkable-android/bluetooth-quiesce \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/bluetooth-quiesce"

# The standby marker asset and its consumer must ship together: displayd only
# composites the transparent overlay when the binary carries the support, and
# the asset must be exactly one RGBA panel frame or displayd rejects it. The
# asset has to live under ./var/lib (the image lowerdir): the runtime overlay
# mount on /var/lib is volatile, so nothing placed there after boot survives.
standby_overlay_member=./var/lib/remarkable-android/standby-overlay.rgba
grep -Fxq "$standby_overlay_member" <<< "$tar_listing" || {
    echo "INVALID  payload lacks the standby overlay asset: $standby_overlay_member" >&2
    exit 1
}
standby_overlay_bytes="$(tar -xOf \
    "$payload_output/remarkable-android-host-payload.tar" \
    "$standby_overlay_member" | wc -c)"
[[ "$standby_overlay_bytes" == 13996800 ]] || {
    echo "INVALID  standby overlay is not one 1620x2160 RGBA frame: $standby_overlay_bytes bytes" >&2
    exit 1
}
# grep -c rather than -q: -q exits on the first match, the SIGPIPE kills tar,
# and pipefail turns that into a false failure. -c reads the stream to EOF.
standby_marker_count="$(tar -xOf \
    "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/sbin/rm-android-displayd | grep -ac standby-overlay || true)"
[[ "$standby_marker_count" -gt 0 ]] || {
    echo "INVALID  displayd in the payload lacks standby overlay support" >&2
    exit 1
}
verify_tar_member ./usr/lib/remarkable-android/gpu-prepare \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/gpu-prepare"
verify_tar_member ./etc/modprobe.d/remarkable-android-etnaviv.conf \
    "$workspace_root/packaging/rootfs/etc/modprobe.d/remarkable-android-etnaviv.conf"
verify_tar_member ./usr/lib/remarkable-android/device-smoke-test \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
verify_tar_member ./usr/lib/remarkable-android/appload/switch-to-android/manifest.json \
    "$xovi_appload_manifest"
verify_tar_member ./usr/lib/remarkable-android/appload/switch-to-android/resources.rcc \
    "$xovi_appload_frontend"
verify_tar_member ./usr/lib/remarkable-android/appload/switch-to-android/backend/entry \
    "$xovi_appload_launcher"
verify_tar_member ./usr/lib/remarkable-android/stock-menu/xovi.so \
    "$xovi_stock_menu/xovi.so"
verify_tar_member ./usr/lib/remarkable-android/stock-menu/extensions.d/qt-resource-rebuilder.so \
    "$xovi_resource_rebuilder"
verify_tar_member ./usr/lib/remarkable-android/stock-menu/extensions.d/rm-android-session-bridge.so \
    "$xovi_menu_bridge"
verify_tar_member ./usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd \
    "$xovi_menu_patch"
for target_name in \
    RM_ANDROID_RUNTIME_CHANNEL \
    RM_ANDROID_DATA_BYTES \
    RM_ANDROID_NETWORK \
    RM_ANDROID_HOST_ADDRESS \
    RM_ANDROID_GUEST_ADDRESS \
    RM_ANDROID_GATEWAY \
    RM_ANDROID_GPU_MODE; do
    grep -Fq "\$$target_name" \
        "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare" || {
        echo "INVALID  runtime preparation does not consume config value: $target_name" >&2
        exit 1
    }
    grep -Fq "$target_name=\$$target_name" \
        "$workspace_root/scripts/build-android-host-image.sh" || {
        echo "INVALID  offline image builder does not bake config value: $target_name" >&2
        exit 1
    }
done
# shellcheck disable=SC2016 # The smoke test expands target geometry on-device.
grep -Fq 'native logical resolution is ${RM_ANDROID_WIDTH}x${RM_ANDROID_HEIGHT}' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
# shellcheck disable=SC2016 # The smoke test expands target density on-device.
grep -Fq 'native display density is $RM_ANDROID_DPI dpi' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'for module in nfnetlink nfnetlink_log' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq 'for controller in memory cpuset cpu pids freezer' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq "cgroup_controller_mounted \"\$controller\"" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq 'Quarantined zero-length Android package state' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq 'stage() {' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
# shellcheck disable=SC2016  # the data_image reference is a literal contract
grep -Fq 'e2fsck -p "$data_image"' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
# shellcheck disable=SC2016  # match runtime-prepare's literal variable
grep -Fq '"$gpu_prepare" start' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
grep -Fq 'refusing software boot' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/gpu-prepare"
grep -Fq 'dmabuf-cache-sync-missing' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/gpu-prepare"
grep -Fq 'blacklist etnaviv' \
    "$workspace_root/packaging/rootfs/etc/modprobe.d/remarkable-android-etnaviv.conf"
grep -Fq 'd /run/remarkable-android/dri 0755 root root -' \
    "$workspace_root/packaging/rootfs/usr/lib/tmpfiles.d/remarkable-android.conf"
grep -Fq "Android netd remains running" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "does not advertise pressure" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "does not advertise hover distance" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "Hall switch exposes the pen-holder sensor" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "native Android folio sleep policy is enabled" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'discovered host boot-state attributes exist' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'remarkable_eink_ui' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'resident packages are trimmed one per boot' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'shipped precompiled code accepted for' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'android:color/system_accent1_600' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq '[x] com.android.systemui:neutral' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'resolves as HOME' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'supports_background_blur' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'low-RAM device profile enabled' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'frontlight lights HAL registered' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'functional power HAL registered' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'native Vivante GPU bound to etnaviv' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'etnaviv synchronizes cached DMA-BUF CPU reads' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display performance metrics published' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'SurfaceFlinger touch-rate boost timer enabled' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'SurfaceFlinger idle-rate decay timer enabled' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display metrics expose interaction-driven motion mode' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display metrics expose touch-driven motion entries' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display metrics expose terminal motion quality passes' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display metrics expose ghost-debt-gated motion flashes' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'display metrics expose the motion ghost-debt threshold' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'power-button broker active' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'session broker active' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'sleep coordinator active' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'sleep blocker bridge socket exists' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'sleep bridge was armed before container start' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'session state reports android' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'session transition splash installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'session handoff frame available' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'session switching artwork installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'runtime staging unit installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'xochitl gated off' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'stock xochitl WebUSB owner is absent' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'xochitl session gate installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'autonomous XOVI launchers masked' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'XOVI runtime injection absent from Android' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'direct Android stock-menu runtime installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'AppLoad Android launcher payload installed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'AppLoad Android launcher absent outside stock session' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'owner XOVI menu links absent outside stock session' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'uinput available for power-key replay' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'freezer cgroup controller mounted' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'Bluetooth controller lease held for Android' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'stock BlueZ excluded while Android owns the controller' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'Bluetooth Audio AIDL provider registered' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'audio HAL contains the Bluetooth AIDL provider loader' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'Bluetooth A2DP source profile enabled' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'Bluetooth media stays on software encoding' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'container freezer state is thawed' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'host-brokered USB product policy is active' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'USB broker preserves both SSH lifeline functions' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'USB broker has no unfinished topology transaction' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'guest UsbDeviceManager exists for MTP' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'broker-aware USB preferences package is active' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'com.android.settings com.android.systemui' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq '/run/remarkable-android/inhibit-test-return' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/android13-test-return"
# The new host services must be enabled by the offline image builder.
for service in rm-android-powerd rm-android-sessiond \
               rm-android-sleepd rm-android-usb-ffs rm-android-usbd; do
    grep -Fq "$service" \
        "$workspace_root/scripts/build-android-host-image.sh" || {
        echo "INVALID  offline image builder does not enable $service" >&2
        exit 1
    }
done
verify_tar_member ./usr/lib/systemd/system/rm-android-powerd.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-powerd.service"
verify_tar_member ./usr/sbin/rm-android-powerd \
    "$target_output/usr/sbin/rm-android-powerd"
verify_tar_member ./usr/lib/systemd/system/rm-android-sessiond.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sessiond.service"
verify_tar_member ./usr/lib/systemd/system/rm-xovi-overlay-cleanup.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-xovi-overlay-cleanup.service"
verify_tar_member ./usr/sbin/rm-android-sessiond \
    "$target_output/usr/sbin/rm-android-sessiond"
verify_tar_member ./usr/lib/systemd/system/rm-android-sleepd.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
verify_tar_member ./usr/lib/systemd/system/rm-android-idle-policy.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-idle-policy.service"
verify_tar_member ./usr/lib/remarkable-android/android-idle-policy \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/android-idle-policy"
verify_tar_member ./usr/lib/udev/rules.d/90-remarkable-android-input.rules \
    "$workspace_root/packaging/rootfs/usr/lib/udev/rules.d/90-remarkable-android-input.rules"
verify_tar_member ./usr/lib/udev/rules.d/91-remarkable-android-usb-state.rules \
    "$workspace_root/packaging/rootfs/usr/lib/udev/rules.d/91-remarkable-android-usb-state.rules"
verify_tar_member ./usr/sbin/rm-android-sleepd \
    "$target_output/usr/sbin/rm-android-sleepd"
verify_tar_member ./usr/lib/systemd/system/rm-android-btd.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-btd.service"
verify_tar_member ./usr/lib/systemd/system/bluetooth.service.d/90-rm-android-owner.conf \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/bluetooth.service.d/90-rm-android-owner.conf"
verify_tar_member ./usr/sbin/rm-android-btd \
    "$target_output/usr/sbin/rm-android-btd"
verify_tar_member ./usr/lib/systemd/system/rm-android-usbd.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-usbd.service"
verify_tar_member ./usr/lib/systemd/system/rm-android-usb-ffs.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-usb-ffs.service"
verify_tar_member ./usr/sbin/rm-android-usbd \
    "$target_output/usr/sbin/rm-android-usbd"
verify_tar_member ./usr/sbin/rm-android-sleepctl \
    "$workspace_root/packaging/rootfs/usr/sbin/rm-android-sleepctl"
verify_tar_member ./usr/sbin/rm-session-splash \
    "$target_output/usr/sbin/rm-session-splash"
verify_tar_member ./usr/share/remarkable-android/session-switching.jpg \
    "$switching_art"
verify_tar_member ./usr/share/remarkable-android/android-starting.jpg \
    "$workspace_root/assets/splashes/remarkable-android-boot.jpg"
verify_tar_member ./usr/lib/remarkable-android/ack-android-ui \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-ui"
verify_tar_member ./usr/lib/systemd/system/rm-android-startup-gate.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-startup-gate.service"
verify_tar_member ./usr/lib/systemd/system/rm-android-ui-ready.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-ui-ready.service"
verify_tar_member ./usr/lib/systemd/system/rm-android-runtime-stage.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-runtime-stage.service"
verify_tar_member ./etc/systemd/system/xochitl.service.d/zz-rm-session.conf \
    "$workspace_root/packaging/rootfs/etc/systemd/system/xochitl.service.d/zz-rm-session.conf"
# A warm switch stops the display bridges while the frozen container keeps
# running; a Requires= here would tear the frozen guest down with them.
container_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-container.service"
usb_ffs_unit="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-usb-ffs.service"
grep -Fxq 'ExecStart=/usr/sbin/rm-android-usbd --prepare --prepare-wait-ms 15000' \
    "$usb_ffs_unit"
grep -Fxq 'TimeoutStartSec=20' "$usb_ffs_unit"
if grep -Fq 'ConditionPathExists=/sys/kernel/config/usb_gadget' "$usb_ffs_unit"; then
    echo 'INVALID  USB preparation can still skip before g_ether exists' >&2
    exit 1
fi
grep -Eq '^Wants=.*rm-android-displayd\.service' "$container_unit" || {
    echo 'INVALID  container unit does not want the display bridge' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-startup-gate\.service' "$container_unit" || {
    echo 'INVALID  container unit does not start the current-boot input shield' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-ui-ready\.service' "$container_unit" || {
    echo 'INVALID  container unit does not start the exact Home readiness check' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-sleepd\.service' "$container_unit" || {
    echo 'INVALID  container unit does not start the sleep coordinator' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-idle-policy\.service' "$container_unit" || {
    echo 'INVALID  container does not start the Android idle policy' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-btd\.service' "$container_unit" || {
    echo 'INVALID  container unit does not start the Bluetooth controller bridge' >&2
    exit 1
}
grep -Eq '^Wants=.*rm-android-usb-ffs\.service' "$container_unit" || {
    echo 'INVALID  container unit does not prepare the MTP functionfs' >&2
    exit 1
}
if grep -Eq '^Requires=.*rm-android-displayd\.service' "$container_unit"; then
    echo 'INVALID  container still hard-requires the display bridge a warm switch stops' >&2
    exit 1
fi
grep -Fq 'session_state = android' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system-sleep/remarkable-android" ||
    grep -Fq 'session_state=android' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system-sleep/remarkable-android"
verify_tar_member ./usr/lib/systemd/system/rm-android-displayd.service \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
verify_tar_member ./usr/lib/tmpfiles.d/remarkable-android.conf \
    "$workspace_root/packaging/rootfs/usr/lib/tmpfiles.d/remarkable-android.conf"
verify_tar_member ./usr/lib/remarkable-android/ack-android-boot \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-boot"
verify_tar_member ./usr/lib/remarkable-android/restore-boot-acknowledgement \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/restore-boot-acknowledgement"
verify_tar_member ./usr/lib/remarkable-android/android13-test-return \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/android13-test-return"
verify_tar_member ./usr/lib/remarkable-android/check-host-app-auth \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/check-host-app-auth"
for helper in check-guest-interfaces optimize-host-apps device-smoke-test; do
    verify_tar_member "./usr/lib/remarkable-android/$helper" \
        "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/$helper"
done
verify_tar_member ./usr/share/remarkable-android/host-app-auth.tsv \
    "$workspace_root/packaging/rootfs/usr/share/remarkable-android/host-app-auth.tsv"
verify_tar_member ./usr/lib/systemd/system/rm-android-test-return.timer \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-test-return.timer"
tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/lib/remarkable-android/oci/config.json |
    python3 -c '
import json, pathlib, sys
template_path, width, height, dpi, fps, gpu = sys.argv[1:]
expected = json.loads(pathlib.Path(template_path).read_text(encoding="utf-8"))
values = {
    "androidboot.redroid_width": width,
    "androidboot.redroid_height": height,
    "androidboot.redroid_dpi": dpi,
    "androidboot.redroid_fps": fps,
    "androidboot.redroid_gpu_mode": gpu,
}
seen = set()
for index, argument in enumerate(expected["process"]["args"]):
    key, separator, _ = argument.partition("=")
    if separator and key in values:
        expected["process"]["args"][index] = f"{key}={values[key]}"
        seen.add(key)
if seen != set(values):
    raise SystemExit("OCI template lacks one or more target settings")
if json.load(sys.stdin) != expected:
    raise SystemExit("payload OCI config differs beyond selected target settings")
' "$workspace_root/runtime/oci/config.json" "$RM_ANDROID_WIDTH" \
      "$RM_ANDROID_HEIGHT" "$RM_ANDROID_DPI" "$RM_ANDROID_FPS" \
      "$RM_ANDROID_GPU_MODE"
[[ "$(tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/lib/remarkable-android/kernel-release)" == "$kernel_release" ]] || {
    echo 'INVALID  payload kernel release differs from its FIT/module artifacts' >&2
    exit 1
}
expected_asset_manifest="$(
    for name in redroid-rootfs.squashfs remarkable-android-overlay.squashfs; do
        read -r expected listed extra < "$runtime_output/$name.sha256"
        printf '%s  %s\n' "$expected" "$name"
    done
)"
actual_asset_manifest="$(tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/lib/remarkable-android/runtime-assets.sha256)"
[[ "$actual_asset_manifest" == "$expected_asset_manifest" ]] || {
    echo 'INVALID  trusted runtime asset manifest differs from built immutable layers' >&2
    exit 1
}
for artifact in redroid-rootfs.squashfs remarkable-android-overlay.squashfs android-data.ext4; do
    cmp -s "$runtime_output/$artifact" "$payload_output/$artifact" || {
        echo "INVALID  payload runtime asset is stale: $artifact" >&2
        exit 1
    }
done

bash "$workspace_root/scripts/verify-stock-base-payload.sh"

echo "All host-side Android $RM_ANDROID_VERSION build and recovery artifacts verified for stock $RM_STOCK_BASE_OS. No device was accessed."
