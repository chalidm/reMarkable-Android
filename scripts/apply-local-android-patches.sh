#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
mode=apply
if [[ "${1:-}" == --check ]]; then
    mode=check
    shift
fi
[[ "$#" -eq 0 ]] || { echo "usage: $0 [--check]" >&2; exit 2; }

# project|patch basename|space-separated paths owned by that patch
patches=(
    "packages/providers/DownloadProvider|download-provider-usb-apk-source.patch|src/com/android/providers/downloads/OpenHelper.java ui/tests/Android.bp ui/tests/AndroidManifest.xml ui/tests/src/com/android/providers/downloads/OpenHelperTest.java"
    "system/core|system-core-ashmem-size-seals.patch|libcutils/ashmem-dev.cpp libcutils/ashmem_test.cpp"
    "system/core|system-core-init-app-property-restrictions.patch|init/property_service.cpp rootdir/init.rc"
    "build/make|build-make-target-files-container-ramdisk.patch|core/Makefile"
    "build/soong|build-soong-bpf-path-privacy.patch|bpf/bpf.go bpf/bpf_test.go"
    "frameworks/base|frameworks-base-move-standby-boundary.patch|services/core/java/com/android/server/power/Notifier.java"
    "hardware/interfaces|hardware-interfaces-hwc-surface-damage.patch|graphics/composer/2.1/utils/hwc2on1adapter/HWC2On1Adapter.cpp graphics/composer/2.1/utils/hwc2on1adapter/include/hwc2on1adapter/HWC2On1Adapter.h"
    "hardware/interfaces|hardware-interfaces-health-nonwakeup-poll.patch|health/utils/libhealthloop/HealthLoop.cpp"
    "hardware/interfaces|hardware-interfaces-health-charge-termination.patch|health/aidl/default/main.cpp"
    "frameworks/native|frameworks-native-client-target-damage.patch|services/surfaceflinger/DisplayHardware/FramebufferSurface.cpp services/surfaceflinger/DisplayHardware/HWC2.cpp services/surfaceflinger/DisplayHardware/HWC2.h services/surfaceflinger/DisplayHardware/HWComposer.cpp services/surfaceflinger/DisplayHardware/HWComposer.h services/surfaceflinger/DisplayHardware/VirtualDisplaySurface.cpp services/surfaceflinger/fuzzer/surfaceflinger_displayhardware_fuzzer.cpp"
    "frameworks/native|frameworks-native-client-target-damage-test-mock.patch|services/surfaceflinger/CompositionEngine/tests/MockHWComposer.h"
    "frameworks/native|frameworks-native-damage-guided-composition.patch|services/surfaceflinger/CompositionEngine/include/compositionengine/Output.h services/surfaceflinger/CompositionEngine/include/compositionengine/impl/Output.h services/surfaceflinger/CompositionEngine/include/compositionengine/impl/OutputCompositionState.h services/surfaceflinger/CompositionEngine/include/compositionengine/mock/NativeWindow.h services/surfaceflinger/CompositionEngine/mock/NativeWindow.cpp services/surfaceflinger/CompositionEngine/src/Output.cpp services/surfaceflinger/CompositionEngine/src/OutputCompositionState.cpp services/surfaceflinger/CompositionEngine/src/RenderSurface.cpp services/surfaceflinger/CompositionEngine/tests/OutputTest.cpp services/surfaceflinger/CompositionEngine/tests/RenderSurfaceTest.cpp"
    "system/hardware/interfaces|hardware-interfaces-system-suspend-host-bridge.patch|suspend/1.0/default/SystemSuspend.cpp suspend/1.0/default/SystemSuspend.h"
    "device/redroid|device-redroid-cortex-a53.patch|redroid_arm64_only.mk redroid_arm64_only/BoardConfig.mk"
    "device/redroid|device-redroid-chiappa-product.patch|AndroidProducts.mk redroid_chiappa_arm64_only.mk redroid_chiappa_arm64_only/BoardConfig.mk"
    "vendor/redroid|vendor-redroid-buffer-metadata.patch|gralloc/framebuffer.cpp gralloc/gralloc.cpp gralloc/gralloc_priv.h"
    "vendor/redroid|vendor-redroid-etnaviv-auto.patch|gpu_config.sh redroid.common.rc"
    "frameworks/base|frameworks-base-scrim-surface-tint.patch|packages/SystemUI/src/com/android/systemui/statusbar/phone/ScrimState.java packages/SystemUI/src/com/android/systemui/statusbar/phone/ScrimController.java packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarInflaterView.java"
    "frameworks/base|frameworks-base-external-navigation-icons.patch|packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBar.java packages/SystemUI/src/com/android/systemui/navigationbar/NavigationBarTransitions.java packages/SystemUI/src/com/android/systemui/navigationbar/buttons/KeyButtonView.java|zero"
    "frameworks/base|frameworks-base-qs-tile-ink.patch|packages/SystemUI/src/com/android/systemui/qs/tileimpl/QSTileViewImpl.kt packages/SystemUI/src/com/android/systemui/qs/tileimpl/QSIconViewImpl.java"
    "frameworks/base|frameworks-base-paper-notification-cards.patch|packages/SystemUI/src/com/android/systemui/statusbar/notification/row/NotificationBackgroundView.java packages/SystemUI/src/com/android/systemui/statusbar/notification/row/wrapper/NotificationViewWrapper.java packages/SystemUI/tests/src/com/android/systemui/statusbar/notification/row/wrapper/NotificationViewWrapperTest.java"
    "frameworks/base|frameworks-base-standalone-wifi-tile.patch|packages/SystemUI/src/com/android/systemui/qs/QSTileHost.java packages/SystemUI/src/com/android/systemui/qs/tiles/InternetTile.java packages/SystemUI/tests/src/com/android/systemui/qs/QSTileHostTest.java"
    "frameworks/base|frameworks-base-binary-notification-shade.patch|packages/SystemUI/AndroidManifest.xml packages/SystemUI/res/values/config.xml packages/SystemUI/src/com/android/systemui/shade/NotificationPanelViewController.java packages/SystemUI/src/com/android/systemui/shade/QuickSettingsController.java packages/SystemUI/tests/src/com/android/systemui/shade/NotificationPanelViewControllerTest.java packages/SystemUI/tests/src/com/android/systemui/shade/QuickSettingsControllerTest.java"
    "frameworks/base|frameworks-base-large-collapsed-status-bar.patch|packages/SystemUI/res/layout/status_bar.xml packages/SystemUI/res/values/dimens.xml packages/SystemUI/src/com/android/systemui/statusbar/phone/PhoneStatusBarView.java"
    "frameworks/base|frameworks-base-opaque-status-bar.patch|packages/SystemUI/res/values/colors.xml packages/SystemUI/src/com/android/systemui/statusbar/phone/LightBarController.java packages/SystemUI/src/com/android/systemui/statusbar/phone/PhoneStatusBarTransitions.java packages/SystemUI/src/com/android/systemui/statusbar/window/StatusBarWindowController.java packages/SystemUI/tests/src/com/android/systemui/statusbar/phone/LightBarControllerTest.java"
    "frameworks/base|frameworks-base-usb-broker-watchdog.patch|services/java/com/android/server/SystemServer.java services/usb/java/com/android/server/usb/UsbDeviceManager.java services/usb/java/com/android/server/usb/UsbService.java"
    "frameworks/base|frameworks-base-redroid-resource-compat.patch|core/res/res/values/config.xml core/res/res/values/symbols.xml services/core/java/com/android/server/wm/DisplayRotation.java"
    "frameworks/base|frameworks-base-low-ram-activity-embedding.patch|services/core/java/com/android/server/wm/TaskFragment.java services/tests/wmtests/src/com/android/server/wm/TaskFragmentTest.java"
    "frameworks/base|frameworks-base-lmkd-deadlock-guard.patch|services/core/java/com/android/server/am/LmkdConnection.java services/core/java/com/android/server/am/LmkdProcCommandQueue.java services/core/java/com/android/server/am/ProcessList.java services/tests/servicestests/src/com/android/server/am/LmkdProcCommandQueueTest.java"
    "frameworks/base|frameworks-base-process-limit-caller-identity.patch|services/core/java/com/android/server/am/ActivityManagerService.java"
    "frameworks/base|frameworks-base-hwui-selected-double-buffer.patch|libs/hwui/renderthread/CanvasContext.cpp libs/hwui/renderthread/CacheManager.cpp"
    "frameworks/base|frameworks-base-minimal-eink-wallpaper.patch|packages/SystemUI/src/com/android/systemui/wallpapers/ImageWallpaper.java"
    "frameworks/base|frameworks-base-task-snapshot-memory.patch|services/core/java/com/android/server/wm/TaskSnapshotCache.java services/tests/wmtests/src/com/android/server/wm/TaskSnapshotCacheTest.java"
    "frameworks/base|frameworks-base-eink-battery-stable-redraw.patch|packages/SystemUI/src/com/android/systemui/battery/BatteryMeterViewController.java packages/SystemUI/tests/src/com/android/systemui/battery/BatteryMeterViewControllerTest.java packages/SystemUI/src/com/android/systemui/statusbar/phone/StatusBarSignalPolicy.java packages/SystemUI/tests/src/com/android/systemui/statusbar/phone/StatusBarSignalPolicyTest.java"
    "packages/apps/Launcher3|launcher3-taskbar-eink-buttons.patch|quickstep/AndroidManifest.xml quickstep/src/com/android/launcher3/taskbar/NavbarButtonsViewController.java quickstep/src/com/android/launcher3/taskbar/TaskbarBackgroundRenderer.kt quickstep/src/com/android/launcher3/taskbar/TaskbarView.java quickstep/res/layout/taskbar.xml quickstep/res/layout/transient_taskbar.xml quickstep/res/values/colors.xml src/com/android/launcher3/DeviceProfile.java res/values/config.xml"
    "packages/apps/Launcher3|launcher3-taskbar-opaque-window.patch|quickstep/src/com/android/launcher3/taskbar/TaskbarActivityContext.java"
    "packages/apps/Launcher3|launcher3-overview-clear-all.patch|quickstep/res/layout/overview_actions_container.xml quickstep/src/com/android/quickstep/views/OverviewActionsView.java quickstep/src/com/android/quickstep/views/RecentsView.java"
    "packages/apps/Launcher3|launcher3-taskbar-only-runtime.patch|quickstep/src/com/android/quickstep/TouchInteractionService.java quickstep/src/com/android/launcher3/taskbar/TaskbarViewController.java"
    "packages/apps/Settings|settings-usb-broker-functions.patch|AndroidManifest.xml src/com/android/settings/connecteddevice/usb/UsbBackend.java src/com/android/settings/connecteddevice/usb/UsbDetailsDataRoleController.java src/com/android/settings/connecteddevice/usb/UsbDetailsFunctionsController.java src/com/android/settings/connecteddevice/usb/UsbDetailsPowerRoleController.java tests/robotests/src/com/android/settings/connecteddevice/usb/UsbBackendTest.java"
    "packages/apps/Settings|settings-usb-broker-controller-tests.patch|tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsDataRoleControllerTest.java tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsFunctionsControllerTest.java tests/robotests/src/com/android/settings/connecteddevice/usb/UsbDetailsPowerRoleControllerTest.java"
    "packages/apps/Gallery2|gallery2-disable-camera-boot-receiver.patch|AndroidManifest.xml"
    "system/memory/lmkd|lmkd-cgroup-memsw-guard.patch|lmkd.cpp"
)

# `git diff` deliberately omits untracked files, but a local patch may introduce a new source or
# test. Render tracked changes first and append each new file as a normal /dev/null diff so the
# authored-patch hash remains an exact, reproducible gate after `git apply` creates it.
render_project_diff() {
    local project="$1" diff_style="$2"
    shift 2
    local path status
    local -a diff_args=(--binary)
    local -a tracked_paths=()
    local -a new_paths=()
    [[ -z "$diff_style" || "$diff_style" == zero ]] || {
        echo "Unsupported local patch diff style: $diff_style" >&2
        return 2
    }
    [[ "$diff_style" != zero ]] || diff_args+=(--unified=0)
    for path in "$@"; do
        if git -C "$project" ls-files --error-unmatch -- "$path" >/dev/null 2>&1; then
            tracked_paths+=("$path")
        elif [[ -e "$project/$path" ]]; then
            new_paths+=("$path")
        fi
    done
    if ((${#tracked_paths[@]})); then
        git -C "$project" diff "${diff_args[@]}" -- "${tracked_paths[@]}"
    fi
    for path in "${new_paths[@]}"; do
        git -C "$project" diff "${diff_args[@]}" --no-index -- /dev/null "$path" || {
            status=$?
            [[ "$status" -eq 1 ]] || return "$status"
        }
    done
}

for specification in "${patches[@]}"; do
    IFS='|' read -r project_name patch_name path_text diff_style <<< "$specification"
    project="$aosp_root/$project_name"
    patch_file="$workspace_root/android/patches/$RM_ANDROID_PATCH_TAG/$patch_name"
    read -r -a paths <<< "$path_text"
    [[ -d "$project/.git" || -f "$project/.git" ]] || {
        echo "Missing Android project checkout: $project_name" >&2
        exit 1
    }
    [[ -f "$patch_file" ]] || {
        echo "Missing local Android patch: $patch_file" >&2
        exit 1
    }

    patch_hash="$(sha256sum "$patch_file" | cut -d' ' -f1)"
    actual_hash="$(render_project_diff "$project" "$diff_style" "${paths[@]}" |
        sha256sum | cut -d' ' -f1)"
    if [[ "$actual_hash" == "$patch_hash" ]]; then
        echo "Local Android patch is applied exactly: $patch_name"
        continue
    fi
    if [[ "$mode" == check ]]; then
        echo "Local Android patch is missing or differs: $patch_name" >&2
        exit 1
    fi
    if ! git -C "$project" diff --quiet -- "${paths[@]}"; then
        echo "Refusing to overwrite locally modified patch paths for $patch_name" >&2
        git -C "$project" status --short -- "${paths[@]}" >&2
        exit 1
    fi
    for path in "${paths[@]}"; do
        if [[ -e "$project/$path" ]] &&
           ! git -C "$project" ls-files --error-unmatch -- "$path" >/dev/null 2>&1; then
            echo "Refusing to overwrite untracked patch path for $patch_name: $path" >&2
            exit 1
        fi
    done
    git -C "$project" apply --check "$patch_file"
    git -C "$project" apply "$patch_file"
    actual_hash="$(render_project_diff "$project" "$diff_style" "${paths[@]}" |
        sha256sum | cut -d' ' -f1)"
    [[ "$actual_hash" == "$patch_hash" ]] || {
        echo "Applied local Android patch does not reproduce its authored diff: $patch_name" >&2
        exit 1
    }
    echo "Applied local Android patch exactly: $patch_name"
done
