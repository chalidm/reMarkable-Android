#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"

[[ "$RM_DEVICE_FAMILY" == chiappa ]] || {
    echo 'INVALID  Chiappa verifier invoked for another target' >&2
    exit 1
}
[[ "$RM_ANDROID_GPU_MODE" == software && "$RM_KERNEL_AHAB" == 1 &&
   "$RM_ANDROID_WIDTH" == 954 && "$RM_ANDROID_HEIGHT" == 1696 &&
   "$RM_ANDROID_DPI" == 264 && "$RM_PANEL_BUFFER_WIDTH" == 960 ]] || {
    echo 'INVALID  Paper Pro Move target contract changed unexpectedly' >&2
    exit 1
}

aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
android_output="$workspace_root/$RM_ANDROID_ARTIFACT_DIR"
kernel_output="$workspace_root/$RM_KERNEL_ARTIFACT_DIR"
target_output="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"
runtime_output="$workspace_root/$RM_ANDROID_RUNTIME_DIR"
payload_output="$workspace_root/$RM_ANDROID_PAYLOAD_DIR"
python3 "$workspace_root/scripts/host-payload-permissions.py" \
    --verify-archive "$payload_output/remarkable-android-host-payload.tar"

# Both standalone Move verification and verify-build's target dispatch must
# enforce the same production signing policy as Ferrari.
bash "$workspace_root/scripts/verify-production-android-runtime.sh"

require_file() {
    [[ -f "$1" ]] || { echo "MISSING  $1" >&2; exit 1; }
}

verify_aarch64() {
    require_file "$1"
    readelf -h "$1" | grep 'Machine:.*AArch64' >/dev/null || {
        echo "INVALID  target artifact is not AArch64: $1" >&2
        exit 1
    }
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

echo 'Verifying the pinned Chiappa source and target selection...'
"$workspace_root/scripts/apply-local-android-patches.sh" --check
diff -qr --exclude=selected-target.mk \
    "$workspace_root/android/vendor/remarkable/ferrari" \
    "$aosp_root/vendor/remarkable/ferrari" >/dev/null || {
    echo 'INVALID  AOSP target overlay differs from the reviewed source tree' >&2
    exit 1
}
grep -Fqx 'RM_ANDROID_TARGET_FAMILY := chiappa' \
    "$aosp_root/vendor/remarkable/ferrari/selected-target.mk"
grep -Fq 'redroid_chiappa_arm64_only' \
    "$aosp_root/device/redroid/AndroidProducts.mk"
grep -Fq 'TARGET_CPU_VARIANT := cortex-a55' \
    "$aosp_root/device/redroid/redroid_chiappa_arm64_only/BoardConfig.mk"
grep -Fq 'RM_HWC_CPU_ONLY=1' \
    "$workspace_root/android/vendor/remarkable/ferrari/hwcomposer/Android.bp"
grep -Fq 'RM_ANDROID_CPU_RENDER_LANES=3' \
    "$workspace_root/config/targets/chiappa.env"

sdk_installer="$workspace_root/$RM_TARGET_SDK_INSTALLER"
require_file "$sdk_installer"
[[ "$(sha256sum "$sdk_installer" | cut -d' ' -f1)" == \
   "$RM_TARGET_SDK_SHA256" ]] || {
    echo 'INVALID  official Chiappa SDK checksum mismatch' >&2
    exit 1
}
vendor_library="$workspace_root/$RM_DEVICE_SNAPSHOT_DIR/$RM_QUILL_LIBRARY_PATH"
require_file "$vendor_library"
[[ "$(sha256sum "$vendor_library" | cut -d' ' -f1)" == \
   "$RM_STOCK_QUILL_SHA256" ]] || {
    echo 'INVALID  Chiappa vendor display ABI snapshot checksum mismatch' >&2
    exit 1
}

echo 'Verifying the Chiappa Android-enabled AHAB kernel...'
require_file "$kernel_output/$RM_KERNEL_FIT_OUTPUT"
require_file "$kernel_output/kernel.config"
require_file "$kernel_output/SHA256SUMS"
(cd "$kernel_output" && sha256sum --strict -c SHA256SUMS >/dev/null)
grep -Fqx 'CONFIG_ARCH_MXC=y' "$kernel_output/kernel.config"
grep -Fqx 'CONFIG_ANDROID_BINDER_IPC=y' "$kernel_output/kernel.config"
grep -Fqx 'CONFIG_MEMCG=y' "$kernel_output/kernel.config"
grep -Fqx '# CONFIG_DRM_ETNAVIV is not set' "$kernel_output/kernel.config"
grep -Fqx 'CONFIG_USB_CHIPIDEA_IMX=m' "$kernel_output/kernel.config"
grep -Fqx 'CONFIG_USB_CONFIGFS_NCM=y' "$kernel_output/kernel.config"
grep -aFq "Linux version $RM_ANDROID_KERNEL_RELEASE" \
    "$kernel_output/$RM_KERNEL_FIT_OUTPUT"
[[ "$(xxd -p -l 4 "$kernel_output/$RM_KERNEL_FIT_OUTPUT")" == 00a00087 ]] || {
    echo 'INVALID  Move boot image lacks the expected NXP AHAB container header' >&2
    exit 1
}
read -r -a dtb_names <<< "$RM_KERNEL_DTB_NAMES"
for dtb in "${dtb_names[@]}"; do
    require_file "$kernel_output/$dtb"
    [[ "$(sha256sum "$kernel_output/$dtb" | cut -d' ' -f1)" == \
       "$RM_KERNEL_DTB_SHA256" ]] || {
        echo "INVALID  $dtb does not match the pinned $RM_STOCK_BASE_OS Move DTB" >&2
        exit 1
    }
done
verify_aarch64 "$kernel_output/modules/lib/modules/$RM_ANDROID_KERNEL_RELEASE/extra/rm_sync_fence.ko"
module_root="$kernel_output/modules/lib/modules/$RM_ANDROID_KERNEL_RELEASE"
expected_vermagic="$RM_ANDROID_KERNEL_RELEASE SMP preempt mod_unload modversions aarch64"
for module_path in \
        kernel/drivers/usb/core/usbcore.ko \
        kernel/drivers/usb/chipidea/ci_hdrc.ko \
        kernel/drivers/usb/chipidea/ci_hdrc_imx.ko \
        kernel/drivers/usb/chipidea/usbmisc_imx.ko \
        kernel/drivers/usb/typec/fusb303b.ko; do
    module="$module_root/$module_path"
    verify_aarch64 "$module"
    [[ "$(modinfo -F vermagic "$module")" == "$expected_vermagic" ]] || {
        echo "INVALID  Move kernel/module ABI mismatch: $module_path" >&2
        exit 1
    }
done
modprobe --show-depends --set-version "$RM_ANDROID_KERNEL_RELEASE" \
    --dirname "$kernel_output/modules" ci_hdrc_imx |
    grep -Fq '/ci_hdrc_imx.ko ' || {
        echo 'INVALID  Move USB device-controller dependency closure is unusable' >&2
        exit 1
    }

echo 'Verifying the Cortex-A55 host/display stack...'
for binary in rm-slotctl rm-androidd rm-android-displayd \
        rm-android-startup-gate rm-android-home-unlock rm-inkd rm-android-sleepd \
        rm-android-sessiond rm-android-usbd rm-android-btd rm-android-powerd \
        rm-session-splash rm-frame-demo rm-sync-fence-test; do
    verify_aarch64 "$target_output/usr/sbin/$binary"
    verify_sidecar "$target_output/usr/sbin/$binary"
done
verify_aarch64 "$target_output/usr/lib/libquill.so"
verify_sidecar "$target_output/usr/lib/libquill.so"
verify_aarch64 "$target_output/usr/lib/remarkable-android/bin/ip"
verify_sidecar "$target_output/usr/lib/remarkable-android/bin/ip"
verify_aarch64 "$target_output/usr/sbin/xtables-legacy-multi"
verify_sidecar "$target_output/usr/sbin/xtables-legacy-multi"
for binary in rm-android-usbd rm-android-sleepd; do
    strings "$target_output/usr/sbin/$binary" |
        grep -F '/sys/class/power_supply/max77818-charger/' >/dev/null || {
        echo "INVALID  Move $binary does not use the max77818 cable signal" >&2
        exit 1
    }
    if strings "$target_output/usr/sbin/$binary" |
            grep -F '/sys/class/power_supply/max77963-charger/' >/dev/null; then
        echo "INVALID  Move $binary retains a Paper Pro charger path" >&2
        exit 1
    fi
done
strings "$target_output/usr/sbin/rm-android-sleepd" |
    grep -F '/sys/bus/i2c/devices/0-0048/vpdd_timeout_ms' >/dev/null || {
    echo 'INVALID  Move sleep coordinator lacks its panel PMIC path' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-sleepd" |
    grep -Fx '0-0048' >/dev/null || {
    echo 'INVALID  Move sleep coordinator lacks its panel wake-source name' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-sleepd" |
    grep -Fx 'gpio-hall-sensors' >/dev/null || {
    echo 'INVALID  Move sleep coordinator lacks the mandatory Hall wake source' >&2
    exit 1
}
if strings "$target_output/usr/sbin/rm-android-sleepd" |
        grep -F '/sys/bus/i2c/devices/1-0048/vpdd_timeout_ms' >/dev/null; then
    echo 'INVALID  Move sleep coordinator retains the Paper Pro panel PMIC path' >&2
    exit 1
fi
if strings "$target_output/usr/sbin/rm-android-sleepd" |
        grep -Fx '1-0048' >/dev/null; then
    echo 'INVALID  Move sleep coordinator retains the Paper Pro panel wake-source name' >&2
    exit 1
fi
grep -Fq "check 'sleep coordinator executable matches the target panel PMIC'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "check 'sleep coordinator can resolve the target panel state'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq "check 'sleep coordinator requires an enabled Hall wake source'" \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/device-smoke-test"
grep -Fq 'max77818-charger/charger_mode' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
grep -Fxq 'ExecStartPre=/bin/mkdir -p /run/remarkable-android-guest' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
grep -Fxq 'ReadWritePaths=-/run/remarkable-android-guest' \
    "$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
# shellcheck disable=SC2016 # Assert a literal build-script diagnostic.
grep -Fq 'Sleep coordinator in the host stage does not match $RM_DEVICE_FAMILY.' \
    "$workspace_root/scripts/build-host-payload.sh"
grep -Fq 'KERNEL=="max77818-charger"' \
    "$workspace_root/packaging/rootfs/usr/lib/udev/rules.d/91-remarkable-android-usb-state.rules"
strings "$target_output/usr/sbin/rm-slotctl" | grep -F 'chiappa:a->b' >/dev/null
strings "$target_output/usr/sbin/rm-android-displayd" |
    grep -F 'Quill initialized with incompatible framebuffer geometry' >/dev/null
strings "$target_output/usr/sbin/rm-android-displayd" |
    grep -F 'Move panel base frozen before guest blank' >/dev/null || {
    echo 'INVALID  Move display daemon lacks the pre-blank standby shadow' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-displayd" |
    grep -F 'Move standby frame owns panel until screen-on' >/dev/null || {
    echo 'INVALID  Move display daemon can admit frames over parked standby' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-androidd" |
    grep -F 'interactive edge could not freeze the Move standby base' >/dev/null || {
    echo 'INVALID  Move control broker lacks the native power-edge latch' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-sleepd" |
    grep -F 'released Move standby-base latch before display restart' >/dev/null || {
    echo 'INVALID  Move sleep coordinator lacks wake-side latch release' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-sleepd" |
    grep -F 'Move standby paint retained across temporary SystemSuspend blocker' >/dev/null || {
    echo 'INVALID  Move sleep coordinator can replay standby on transient blockers' >&2
    exit 1
}
strings "$target_output/usr/sbin/rm-android-displayd" |
    grep -F 'image cannot be fitted into the panel framebuffer' >/dev/null
if strings "$target_output/usr/sbin/rm-android-displayd" |
        grep -F 'image aspect ratio does not match the panel' >/dev/null; then
    echo 'INVALID  Move display daemon still rejects the shared 3:4 startup artwork' >&2
    exit 1
fi
if strings "$target_output/usr/sbin/rm-slotctl" |
        grep -F 'ferrari:a->b' >/dev/null; then
    echo 'INVALID  Move slot selector accepts the Paper Pro family token' >&2
    exit 1
fi
readelf -d "$target_output/usr/lib/libquill.so" |
    grep -F 'libqsgepaper.so' >/dev/null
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

echo 'Verifying the CPU-only Android product...'
require_file "$android_output/SHA256SUMS"
(cd "$android_output" && sha256sum --strict -c SHA256SUMS >/dev/null)
grep -Fqx 'target=chiappa' "$android_output/BUILD-METADATA"
grep -Fqx 'cpu_variant=cortex-a55' "$android_output/BUILD-METADATA"
grep -Fqx 'resolution=954x1696' "$android_output/BUILD-METADATA"
grep -Fqx 'dpi=264' "$android_output/BUILD-METADATA"
grep -Fqx 'ro.hardware.hwcomposer=chiappa' "$android_output/vendor/build.prop"
grep -Fqx 'ro.sf.lcd_density=264' "$android_output/vendor/build.prop"
grep -Fqx 'ro.remarkable.device_family=chiappa' \
    "$android_output/system/build.prop"

# The generic verifier dispatches to this target-specific script before its
# Ferrari Android artifact checks. Keep the status-bar RRO gate here as well,
# otherwise a stale Move overlay can pass while the shared source is correct.
aapt2="$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2"
framework_resources="$android_output/system/framework/framework-res.apk"
systemui_overlay_apk="$android_output/system/product/overlay/RemarkableEinkSystemUIOverlay.apk"
require_file "$aapt2"
bash "$workspace_root/scripts/verify-eink-center-apk.sh" \
    "$aapt2" "$android_output/system/priv-app/EinkCenter/EinkCenter.apk"
python3 "$workspace_root/scripts/verify-host-app-auth.py" \
    --aapt2 "$aapt2" --android-output "$android_output"
require_file "$framework_resources"
require_file "$systemui_overlay_apk"
systemui_overlay_badging="$($aapt2 dump badging "$systemui_overlay_apk")"
grep -Fq "package: name='com.remarkable.eink.systemui' versionCode='40'" \
    <<< "$systemui_overlay_badging" || {
    echo 'INVALID  Move SystemUI RRO package identity/version is stale' >&2
    exit 1
}
ethernet_slot_id="$($aapt2 dump resources "$framework_resources" |
    awk '/string\/status_bar_ethernet/ && !seen {print $2; seen=1}')"
systemui_exclusions="$($aapt2 dump resources "$systemui_overlay_apk" |
    awk '/array\/config_statusBarIconsToExclude/{found=1; next}
         found == 1 && /\(array\) size=/{print; getline; print; found=2}')"
if ! {
    [[ "$ethernet_slot_id" =~ ^0x[0-9a-f]{8}$ ]] &&
        grep -Fq '(array) size=3' <<< "$systemui_exclusions" &&
        grep -Fq "@$ethernet_slot_id" <<< "$systemui_exclusions"
}; then
    echo 'INVALID  Move SystemUI RRO does not suppress the private Ethernet warning' >&2
    exit 1
fi
verify_aarch64 "$android_output/vendor/lib64/hw/hwcomposer.chiappa.so"
verify_aarch64 \
    "$android_output/vendor/lib64/libremarkable_frame_client_chiappa.so"
verify_aarch64 "$android_output/system/bin/surfaceflinger"
grep -Fq 'guest|software)' "$android_output/vendor/bin/gpu_config.sh"
strings "$android_output/vendor/lib64/hw/hwcomposer.chiappa.so" |
    grep -F 'Paper Pro Move' >/dev/null
strings "$android_output/vendor/lib64/hw/hwcomposer.chiappa.so" |
    grep -F '%s HWC 1.5' >/dev/null
for forbidden in \
        vendor/lib64/hw/gralloc.ferrari_gbm.so \
        vendor/lib64/egl/libEGL_mesa_rm_preserved.so \
        vendor/lib64/dri/libgallium_dri_rm_preserved.so \
        vendor/lib64/libremarkable_frame_client.so; do
    [[ ! -e "$android_output/$forbidden" ]] || {
        echo "INVALID  GPU/Ferrari-only artifact leaked into Move: $forbidden" >&2
        exit 1
    }
done
grep -Fq 'androidboot.redroid_gpu_mode' \
    "$workspace_root/runtime/oci/config.json"

echo 'Verifying target runtime images and install payload...'
unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
    grep -aF '/dev/remarkable/sleep-control.sock.prepare' >/dev/null || {
    echo 'INVALID  Move framework lacks the acknowledged early standby boundary' >&2
    exit 1
}
grep -aFq 'Move standby preparation acknowledgement failed' \
    "$target_output/usr/sbin/rm-android-sleepd" || {
    echo 'INVALID  Move sleep coordinator lacks the connected preparation reply' >&2
    exit 1
}
runtime_android_layer="$runtime_output/remarkable-android-overlay.squashfs"
if [[ "$(unsquashfs -cat "$runtime_android_layer" \
        .remarkable-android-release 2>/dev/null || true)" == production-signed-full-rootfs ]]; then
    runtime_android_layer="$runtime_output/redroid-rootfs.squashfs"
fi
unsquashfs -cat "$runtime_android_layer" \
    system/etc/permissions/remarkable-host-control.xml |
    cmp -s "$workspace_root/android/vendor/remarkable/ferrari/permissions/remarkable-host-control.xml" - || {
    echo 'INVALID  Move overlay lacks the Android host permission group mapping' >&2
    exit 1
}
for name in redroid-rootfs.squashfs remarkable-android-overlay.squashfs \
        android-data.ext4; do
    verify_sidecar "$runtime_output/$name"
    verify_sidecar "$payload_output/$name"
done
embedded_systemui_overlay_digest="$(
    unsquashfs -cat "$runtime_android_layer" \
        system/product/overlay/RemarkableEinkSystemUIOverlay.apk 2>/dev/null |
        sha256sum | cut -d' ' -f1
)"
expected_systemui_overlay_digest="$(sha256sum "$systemui_overlay_apk" | cut -d' ' -f1)"
if [[ "$runtime_android_layer" == "$runtime_output/redroid-rootfs.squashfs" ]]; then
    # Re-signing changes APK bytes. Compare the shipped RRO to the actual
    # signed container, never to the unsigned PRODUCT_OUT copy.
    signed_android_root="${RM_ANDROID_SIGNED_ROOT:-$aosp_root/$RM_ANDROID_OUT_DIR/target/product/$RM_ANDROID_PRODUCT/release-signed}"
    expected_systemui_overlay_digest="$(unzip -p "$signed_android_root/signed-target-files.zip" \
        SYSTEM/product/overlay/RemarkableEinkSystemUIOverlay.apk | sha256sum | cut -d' ' -f1)"
fi
[[ "$embedded_systemui_overlay_digest" == "$expected_systemui_overlay_digest" ]] || {
    echo 'INVALID  Move runtime image contains a stale SystemUI RRO' >&2
    exit 1
}
verify_sidecar "$payload_output/remarkable-android-host-payload.tar"
tar -xOf "$payload_output/remarkable-android-host-payload.tar" ./usr/sbin/rm-android-home-unlock |
    cmp -s "$target_output/usr/sbin/rm-android-home-unlock" - || {
    echo 'INVALID  Move payload encrypted-home coordinator is missing or stale' >&2
    exit 1
}
for unlock_unit in rm-android-home-unlock rm-android-unlock-ui \
        rm-android-startup-gate rm-android-displayd rm-android-sleepd \
        rm-androidd rm-inkd rm-android-container rm-android-sessiond; do
    tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
        "./usr/lib/systemd/system/$unlock_unit.service" |
        cmp -s "$workspace_root/packaging/rootfs/usr/lib/systemd/system/$unlock_unit.service" - || {
        echo "INVALID  Move payload encrypted-home ordering is missing or stale: $unlock_unit" >&2
        exit 1
    }
done
for auth_member in usr/lib/remarkable-android/check-host-app-auth \
        usr/lib/remarkable-android/check-guest-interfaces \
        usr/lib/remarkable-android/optimize-host-apps \
        usr/lib/remarkable-android/device-smoke-test \
        usr/lib/remarkable-android/ack-android-ui \
        usr/share/remarkable-android/host-app-auth.tsv; do
    tar -xOf "$payload_output/remarkable-android-host-payload.tar" "./$auth_member" |
        cmp -s "$workspace_root/packaging/rootfs/$auth_member" - || {
        echo "INVALID  Move payload authentication audit is missing or stale: $auth_member" >&2
        exit 1
    }
done
tar -tf "$payload_output/remarkable-android-host-payload.tar" |
    grep -Fx './boot/fitImage.ahab' >/dev/null
if tar -tf "$payload_output/remarkable-android-host-payload.tar" |
        grep -Fx './boot/fitImage' >/dev/null; then
    echo 'INVALID  Ferrari boot image path leaked into Move payload' >&2
    exit 1
fi
tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/lib/remarkable-android/kernel-release |
    grep -Fx "$RM_ANDROID_KERNEL_RELEASE" >/dev/null
tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
    ./usr/lib/remarkable-android/oci/config.json |
    python3 -c 'import json,sys; a=json.load(sys.stdin)["process"]["args"]; required={"androidboot.redroid_width=954","androidboot.redroid_height=1696","androidboot.redroid_dpi=264","androidboot.redroid_gpu_mode=software"}; assert required <= set(a)'
for splash in android-starting.jpg session-switching.jpg; do
    tar -xOf "$payload_output/remarkable-android-host-payload.tar" \
        "./usr/share/remarkable-android/$splash" |
        python3 -c 'import sys; data=sys.stdin.buffer.read(); assert data[:2] == b"\xff\xd8" and len(data) > 1024'
done

grep -Fq '428b0000.mmc' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/bluetooth-recover"
grep -Fq '44360000.spi' \
    "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"

bash "$workspace_root/scripts/verify-stock-base-payload.sh"

echo "Paper Pro Move build verification passed for stock $RM_STOCK_BASE_OS"
