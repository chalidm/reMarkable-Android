#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Hot-installs a freshly built overlay squashfs and its matching display stack
# onto the running device.
#
# The full rmdeploy chain writes the inactive root and can only run from an
# untouched stock boot. Once the device is already running Android, a guest
# overlay can instead be selected for this boot from encrypted `/home`.
# Restarting the container also
# requires rm-androidd to rebind its socket, though, so an incremental deploy
# must pair that restart with the current broker, display daemon, ink daemon,
# and Quill shim. Otherwise a newer guest can silently lose RPC fields while
# an older host binary continues returning success, or expose an input/display
# action whose host actuator is absent.
#
# Invariants this script exists to keep:
#   * the versioned hot-patch overlay and its manifest live together under encrypted
#     /home; the canonical verified overlay and active root remain untouched;
#   * the host stack must understand every selectable render mode and protocol
#     field before Android is restarted;
#   * every runtime unit can be restored without writing the stock rootfs
#     if either new daemon fails its readiness probe.
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/lib/android-ssh.sh
source "$workspace_root/scripts/lib/android-ssh.sh"

# A hot-patch is inherently attached-device work. Resolve the hardware before
# selecting any local artifact so an omitted RM_TARGET can never silently turn
# into the historical Ferrari default on a Move. Device-tree compatibility is
# kernel-owned; device.env is checked as a second, installed-payload witness.
requested_target="${RM_TARGET:-}"
remote_identity="$(ssh "${ssh_options[@]}" "$host" /bin/sh -s <<'IDENTITY'
set -eu
family="$(sed -n "s/^RM_DEVICE_FAMILY=['\"]\{0,1\}\([^'\"]*\)['\"]\{0,1\}$/\1/p" \
    /etc/remarkable-android/device.env 2>/dev/null | sed -n '1p')"
compatible="$(tr '\000' ' ' < /proc/device-tree/compatible 2>/dev/null)"
printf '%s\t%s\n' "$family" "$compatible"
IDENTITY
)" || {
    echo 'Could not identify the connected tablet before selecting hot-patch artifacts.' >&2
    exit 1
}
IFS=$'\t' read -r installed_family device_compatible <<< "$remote_identity"
detected_target="$("$workspace_root/scripts/resolve-device-target.sh" \
    "$installed_family" "$device_compatible")" || exit 1
if [[ -n "$requested_target" && "$requested_target" != "$detected_target" ]]; then
    echo "Refusing $requested_target hot-patch artifacts on connected $detected_target hardware." >&2
    exit 1
fi
export RM_TARGET="$detected_target"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
[[ "$RM_DEVICE_FAMILY" == "$detected_target" ]] || {
    echo 'Resolved target configuration does not match the connected tablet.' >&2
    exit 1
}

# Current runtime units require the cold-boot home-unlock gate. This live
# overlay updater cannot safely introduce a new boot-authentication path on an
# older host. Reject that combination before copying or replacing anything.
ssh "${ssh_options[@]}" "$host" /bin/sh -s <<'UNLOCK_PREFLIGHT' || {
set -eu
test -x /usr/sbin/rm-android-home-unlock
for unit in rm-android-home-unlock.service rm-android-unlock-ui.service; do
    test "$(systemctl show "$unit" --property=LoadState --value)" = loaded
done
UNLOCK_PREFLIGHT
    echo 'This tablet needs the cold-boot unlock host update before this overlay hot-patch.' >&2
    echo 'Install the matching host payload into the inactive Android root; do not patch stock OS.' >&2
    exit 1
}

channel="${RM_ANDROID_CHANNEL:-$RM_ANDROID_RUNTIME_CHANNEL}"
runtime_dir="$workspace_root/$RM_ANDROID_RUNTIME_DIR"
android_output="$workspace_root/$RM_ANDROID_ARTIFACT_DIR"
overlay="$runtime_dir/remarkable-android-overlay.squashfs"
overlay_sidecar="$overlay.sha256"
rootfs="$runtime_dir/redroid-rootfs.squashfs"
rootfs_sidecar="$rootfs.sha256"
target_stage="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"
broker="$target_stage/usr/sbin/rm-androidd"
broker_sidecar="$broker.sha256"
broker_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-androidd.service"
displayd="$target_stage/usr/sbin/rm-android-displayd"
displayd_sidecar="$displayd.sha256"
displayd_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
startup_gate="$target_stage/usr/sbin/rm-android-startup-gate"
startup_gate_sidecar="$startup_gate.sha256"
startup_gate_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-startup-gate.service"
startup_image_source="$target_stage/usr/share/remarkable-android/android-starting.jpg"
ack_ui_source="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/ack-android-ui"
ui_ready_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-ui-ready.service"
inkd="$target_stage/usr/sbin/rm-inkd"
inkd_sidecar="$inkd.sha256"
inkd_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-inkd.service"
sleepd="$target_stage/usr/sbin/rm-android-sleepd"
sleepd_sidecar="$sleepd.sha256"
sleepd_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sleepd.service"
quill="$target_stage/usr/lib/libquill.so"
quill_sidecar="$quill.sha256"
runtime_prepare_source="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"
oci_device_policy_source="$workspace_root/packaging/rootfs/usr/lib/remarkable-android/oci-device-policy"
oci_policy_template_source="$workspace_root/runtime/oci/config.json"
container_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-container.service"
systemui_overlay_apk="$android_output/system/product/overlay/RemarkableEinkSystemUIOverlay.apk"
framework_resources="$android_output/system/framework/framework-res.apk"
aapt2="$workspace_root/$RM_ANDROID_WORKTREE/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2"

[[ "$channel" =~ ^[A-Za-z0-9._-]+$ ]] || {
    echo "Unsafe Android channel: $channel" >&2
    exit 1
}
for required in "$overlay" "$overlay_sidecar" "$rootfs" "$rootfs_sidecar" \
                "$broker" "$broker_sidecar" \
                "$broker_unit_source" "$displayd" "$displayd_sidecar" \
                "$displayd_unit_source" "$startup_gate" \
                "$startup_gate_sidecar" "$startup_gate_unit_source" \
                "$startup_image_source" "$ack_ui_source" \
                "$ui_ready_unit_source" "$inkd" "$inkd_sidecar" \
                "$inkd_unit_source" "$sleepd" "$sleepd_sidecar" \
                "$sleepd_unit_source" "$quill" "$quill_sidecar" \
                "$runtime_prepare_source" "$oci_device_policy_source" \
                "$oci_policy_template_source" \
                "$container_unit_source" "$systemui_overlay_apk" \
                "$framework_resources" "$aapt2"; do
    [[ -f "$required" ]] || {
        echo "Missing hot-patch input: $required" >&2
        exit 1
    }
done

read -r digest overlay_name overlay_extra < "$overlay_sidecar"
[[ -z "${overlay_extra:-}" &&
   "$overlay_name" == "$(basename "$overlay")" &&
   "$digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$overlay" | cut -d' ' -f1)" == "$digest" ]] || {
    echo "Overlay checksum sidecar is invalid: $overlay_sidecar" >&2
    exit 1
}
read -r rootfs_digest rootfs_name rootfs_extra < "$rootfs_sidecar"
[[ -z "${rootfs_extra:-}" &&
   "$rootfs_name" == "$(basename "$rootfs")" &&
   "$rootfs_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$rootfs" | cut -d' ' -f1)" == "$rootfs_digest" ]] || {
    echo "Base-rootfs checksum sidecar is invalid: $rootfs_sidecar" >&2
    exit 1
}
read -r broker_digest broker_name broker_extra < "$broker_sidecar"
[[ -z "${broker_extra:-}" &&
   "$broker_name" == "$(basename "$broker")" &&
   "$broker_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$broker" | cut -d' ' -f1)" == "$broker_digest" ]] || {
    echo "Control-broker checksum sidecar is invalid: $broker_sidecar" >&2
    exit 1
}
read -r displayd_digest displayd_name displayd_extra < "$displayd_sidecar"
[[ -z "${displayd_extra:-}" &&
   "$displayd_name" == "$(basename "$displayd")" &&
   "$displayd_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$displayd" | cut -d' ' -f1)" == "$displayd_digest" ]] || {
    echo "Display-daemon checksum sidecar is invalid: $displayd_sidecar" >&2
    exit 1
}
read -r inkd_digest inkd_name inkd_extra < "$inkd_sidecar"
[[ -z "${inkd_extra:-}" &&
   "$inkd_name" == "$(basename "$inkd")" &&
   "$inkd_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$inkd" | cut -d' ' -f1)" == "$inkd_digest" ]] || {
    echo "Ink-daemon checksum sidecar is invalid: $inkd_sidecar" >&2
    exit 1
}
read -r sleepd_digest sleepd_name sleepd_extra < "$sleepd_sidecar"
[[ -z "${sleepd_extra:-}" &&
   "$sleepd_name" == "$(basename "$sleepd")" &&
   "$sleepd_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$sleepd" | cut -d' ' -f1)" == "$sleepd_digest" ]] || {
    echo "Sleep coordinator checksum sidecar is invalid: $sleepd_sidecar" >&2
    exit 1
}
read -r startup_gate_digest startup_gate_name startup_gate_extra < "$startup_gate_sidecar"
[[ -z "${startup_gate_extra:-}" &&
   "$startup_gate_name" == "$(basename "$startup_gate")" &&
   "$startup_gate_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$startup_gate" | cut -d' ' -f1)" == "$startup_gate_digest" ]] || {
    echo "Startup-gate checksum sidecar is invalid: $startup_gate_sidecar" >&2
    exit 1
}
read -r quill_digest quill_name quill_extra < "$quill_sidecar"
[[ -z "${quill_extra:-}" &&
   "$quill_name" == "$(basename "$quill")" &&
   "$quill_digest" =~ ^[0-9a-f]{64}$ &&
   "$(sha256sum "$quill" | cut -d' ' -f1)" == "$quill_digest" ]] || {
    echo "Quill checksum sidecar is invalid: $quill_sidecar" >&2
    exit 1
}
readelf -h "$broker" | grep -Fq 'Machine:                           AArch64' || {
    echo "Control-broker hot-patch is not AArch64: $broker" >&2
    exit 1
}
readelf -h "$displayd" | grep -Fq 'Machine:                           AArch64' || {
    echo "Display-daemon hot-patch is not AArch64: $displayd" >&2
    exit 1
}
readelf -h "$startup_gate" | grep -Fq 'Machine:                           AArch64' || {
    echo "Startup-gate hot-patch is not AArch64: $startup_gate" >&2
    exit 1
}
readelf -h "$inkd" | grep -Fq 'Machine:                           AArch64' || {
    echo "Ink-daemon hot-patch is not AArch64: $inkd" >&2
    exit 1
}
readelf -h "$sleepd" | grep -Fq 'Machine:                           AArch64' || {
    echo "Sleep-coordinator hot-patch is not AArch64: $sleepd" >&2
    exit 1
}
readelf -h "$quill" | grep -Fq 'Machine:                           AArch64' || {
    echo "Quill hot-patch is not AArch64: $quill" >&2
    exit 1
}
for marker in 'activity_generation=' 'cold_start=' 'activity_edge' \
              'component_generation=' 'component_edge' \
              'transition_generation=' 'transition_edge' 'reader_pages=' \
              'color_full_gpu_ghost' 'full-region-endpoint' 'refreshAfterTaps' \
              'screenForwarded' 'standby.clearImage' 'system.homeSettled' \
              '/home/root/.local/share/remarkable-android/standby.raw'; do
    grep -aFq "$marker" "$broker" || {
        echo "Control-broker hot-patch lacks protocol marker: $marker" >&2
        exit 1
    }
done
for marker in 'color_full_gpu_ghost' 'reader cleanup' \
              'ghost-bleach-now' 'ghost-bleach-then-color-full' \
              'RM_DISPLAYD_GPU_FULL_IDLE_MAX_CHANGED_PIXELS' \
              'RM_DISPLAYD_GPU_TRANSITION_DEPOSIT_MS' \
              'RM_DISPLAYD_GPU_TRANSITION_COMMIT_GUARD_MS' \
              'color #6 transition deposit armed' 'color #6 exact small partial' \
              'smallPartial' 'sceneGate' \
              'full-region-endpoint' 'tap-count endpoint' '"schemaVersion":13' \
              'standby: presenting selected image' \
              'requested ACEP2 PMode suppression is unavailable' \
              'Color clean exact-small app-content waveform=' \
              'settled Home refresh subsumed by startup clean' \
              'startup-gate: current-boot UI ready; input may release'; do
    grep -aFq "$marker" "$displayd" || {
        echo "Display-daemon hot-patch lacks feature marker: $marker" >&2
        exit 1
    }
done
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    grep -aFq 'Move standby preparation acknowledgement failed' "$sleepd" || {
        echo 'Move sleep coordinator lacks the framework preparation acknowledgement.' >&2
        exit 1
    }
    unzip -p "$android_output/system/framework/services.jar" 'classes*.dex' |
        grep -aF '/dev/remarkable/sleep-control.sock.prepare' >/dev/null || {
        echo 'Move Android framework lacks the early standby boundary.' >&2
        exit 1
    }
    for marker in 'Move panel base frozen before guest blank' \
                  'Move standby frame owns panel until screen-on' \
                  'no frozen panel frame is available for the standby overlay'; do
        grep -aFq "$marker" "$displayd" || {
            echo "Move display-daemon hot-patch lacks standby fix: $marker" >&2
            exit 1
        }
    done
    grep -aFq 'interactive edge could not freeze the Move standby base' \
        "$broker" || {
        echo 'Move control-broker hot-patch lacks the pre-blank latch.' >&2
        exit 1
    }
    grep -aFq 'released Move standby-base latch before display restart' \
        "$sleepd" || {
        echo 'Move sleep-coordinator hot-patch lacks wake-side latch release.' >&2
        exit 1
    }
    grep -aFq 'Move standby paint retained across temporary SystemSuspend blocker' \
        "$sleepd" || {
        echo 'Move sleep-coordinator hot-patch can replay standby on transient blockers.' >&2
        exit 1
    }
fi
for marker in 'startup gate: cannot secure ' \
              'startup gate: current Android Home is ready; input released'; do
    grep -aFq "$marker" "$startup_gate" || {
        echo "Startup-gate hot-patch lacks feature marker: $marker" >&2
        exit 1
    }
done
for marker in 'ink.penRefresh' 'short marker tap' 'long marker tap' \
              'com.remarkable.eink.center.action.SHOW_QUICK_MODE'; do
    grep -aFq "$marker" "$inkd" || {
        echo "Ink-daemon hot-patch lacks feature marker: $marker" >&2
        exit 1
    }
done
expected_panel_i2c=1-0048
other_panel_i2c=0-0048
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    expected_panel_i2c=0-0048
    other_panel_i2c=1-0048
fi
if ! {
    grep -aFxq "/sys/bus/i2c/devices/$expected_panel_i2c/vpdd_timeout_ms" \
        < <(strings "$sleepd") &&
        grep -aFxq "$expected_panel_i2c" < <(strings "$sleepd") &&
        ! grep -aFxq "/sys/bus/i2c/devices/$other_panel_i2c/vpdd_timeout_ms" \
            < <(strings "$sleepd") &&
        ! grep -aFxq "$other_panel_i2c" < <(strings "$sleepd")
}; then
    echo "Sleep-coordinator hot-patch does not match $RM_DEVICE_FAMILY panel hardware." >&2
    exit 1
fi
for symbol in quill_wait_idle quill_ghost_control_available \
              quill_ghost_bleach_now; do
    nm -D --defined-only "$quill" | grep -Eq "[[:space:]]${symbol}$" || {
        echo "Quill hot-patch lacks export: $symbol" >&2
        exit 1
    }
done
readelf -d "$quill" | grep -Fq 'Shared library: [libqsgepaper.so]' || {
    echo 'Quill hot-patch is not linked to the stock panel library.' >&2
    exit 1
}

# The hot-patch replaces both the guest overlay and the OCI policy. Prove that
# those exact two inputs can boot together before the first byte is sent to the
# tablet; the check derives capabilities from the packaged init RC files rather
# than from a hand-maintained approximation.
python3 "$workspace_root/scripts/verify-runtime-oci-contract.py" \
    --rootfs "$rootfs" --overlay "$overlay" --config "$oci_policy_template_source"

temporary="$(mktemp -d)"
trap 'rm -rf "$temporary"' EXIT
# A stale Android overlay image was previously able to reintroduce the private
# Ethernet `<...>!` icon even though the source tree contained the fix. Require
# the APK in the squashfs to be the exported artifact, then inspect the compiled
# resource table for the actual framework Ethernet slot.
unsquashfs -no-progress -no-xattrs -d "$temporary/android-overlay-audit" \
    "$overlay" system/product/overlay/RemarkableEinkSystemUIOverlay.apk >/dev/null
cmp -s \
    "$temporary/android-overlay-audit/system/product/overlay/RemarkableEinkSystemUIOverlay.apk" \
    "$systemui_overlay_apk" || {
    echo 'Runtime Android overlay contains a stale SystemUI RRO.' >&2
    exit 1
}
ethernet_slot_id="$("$aapt2" dump resources "$framework_resources" |
    awk '/string\/status_bar_ethernet/ && !seen {print $2; seen=1}')"
systemui_exclusions="$("$aapt2" dump resources "$systemui_overlay_apk" |
    awk '/array\/config_statusBarIconsToExclude/{found=1; next}
         found == 1 && /\(array\) size=/{print; getline; print; found=2}')"
if ! {
    [[ "$ethernet_slot_id" =~ ^0x[0-9a-f]{8}$ ]] &&
        grep -Fq '(array) size=3' <<< "$systemui_exclusions" &&
        grep -Fq "@$ethernet_slot_id" <<< "$systemui_exclusions"
}; then
    echo 'SystemUI RRO does not suppress the private Ethernet warning.' >&2
    exit 1
fi
runtime_prepare_digest="$(sha256sum "$runtime_prepare_source" | cut -d' ' -f1)"
oci_device_policy_digest="$(sha256sum "$oci_device_policy_source" | cut -d' ' -f1)"
oci_policy_template_digest="$(sha256sum "$oci_policy_template_source" | cut -d' ' -f1)"
hotpatch_name="overlay-host-stack-${digest:0:8}-${broker_digest:0:8}-${displayd_digest:0:8}-${startup_gate_digest:0:8}-${inkd_digest:0:8}-${sleepd_digest:0:8}-${quill_digest:0:8}-${runtime_prepare_digest:0:8}-${oci_device_policy_digest:0:8}-${oci_policy_template_digest:0:8}"
broker_remote_dir="/home/root/.local/share/remarkable-android/$channel/hotpatch/$hotpatch_name"
ink_runtime_path="/run/remarkable-android/rm-inkd.hotpatch-${inkd_digest:0:8}"
startup_gate_runtime_path="/run/remarkable-android/rm-android-startup-gate.hotpatch-${startup_gate_digest:0:8}"
broker_stage="$temporary/$hotpatch_name"
mkdir -p "$broker_stage"
install -m 0755 "$broker" "$broker_stage/rm-androidd"
cp "$broker_sidecar" "$broker_stage/rm-androidd.sha256"
install -m 0755 "$displayd" "$broker_stage/rm-android-displayd"
cp "$displayd_sidecar" "$broker_stage/rm-android-displayd.sha256"
install -m 0755 "$startup_gate" "$broker_stage/rm-android-startup-gate"
cp "$startup_gate_sidecar" "$broker_stage/rm-android-startup-gate.sha256"
install -m 0444 "$startup_image_source" "$broker_stage/android-starting.jpg"
install -m 0755 "$ack_ui_source" "$broker_stage/ack-android-ui"
install -m 0755 "$inkd" "$broker_stage/rm-inkd"
cp "$inkd_sidecar" "$broker_stage/rm-inkd.sha256"
install -m 0755 "$sleepd" "$broker_stage/rm-android-sleepd"
cp "$sleepd_sidecar" "$broker_stage/rm-android-sleepd.sha256"
install -m 0755 "$quill" "$broker_stage/libquill.so"
cp "$quill_sidecar" "$broker_stage/libquill.so.sha256"
install -m 0444 "$overlay" "$broker_stage/remarkable-android-overlay.squashfs"
cp "$overlay_sidecar" "$broker_stage/remarkable-android-overlay.squashfs.sha256"
install -m 0755 "$runtime_prepare_source" "$broker_stage/runtime-prepare"
install -m 0755 "$oci_device_policy_source" "$broker_stage/oci-device-policy"
install -m 0444 "$oci_policy_template_source" "$broker_stage/oci-config.json"
(
    cd "$broker_stage"
    sha256sum runtime-prepare > runtime-prepare.sha256
    sha256sum oci-device-policy > oci-device-policy.sha256
    sha256sum oci-config.json > oci-config.json.sha256
)
printf '%s  %s\n%s  %s\n' \
    "$rootfs_digest" "$(basename "$rootfs")" \
    "$digest" "$(basename "$overlay")" \
    > "$broker_stage/runtime-assets.sha256"
sed \
    -e "s|^ExecStart=/usr/sbin/rm-androidd |ExecStart=$broker_remote_dir/rm-androidd |" \
    -e 's/^StartLimitAction=reboot$/StartLimitAction=none/' \
    "$broker_unit_source" > "$broker_stage/rm-androidd.service"
expected_exec="ExecStart=$broker_remote_dir/rm-androidd --socket /run/remarkable-android-guest/control.sock --display-pid /run/remarkable-android/displayd.pid --display-mode-file /run/remarkable-android-guest/display-mode --display-tuning-file /run/remarkable-android/display-tuning --display-color-file /run/remarkable-android/display-color-adjustment --display-metrics-file /run/remarkable-android/display-metrics.json --settled-refresh-request /run/remarkable-android/settled-refresh-request --home-settled-file /run/remarkable-android/home-settled --sleep-control /run/remarkable-android-guest/sleep-control.sock --standby-image /home/root/.local/share/remarkable-android/standby.raw --legacy-standby-image /var/lib/remarkable-android/standby.raw --standby-upload /var/lib/remarkable-android/data/android-data/data/com.remarkable.eink.center/files/standby.raw --standby-preview-upload /var/lib/remarkable-android/data/android-data/data/com.remarkable.eink.center/files/standby-preview.raw --standby-freeze /run/remarkable-android/standby-base-frozen --allow-power"
grep -Fqx "$expected_exec" "$broker_stage/rm-androidd.service" || {
    echo 'Generated runtime broker unit has an unexpected ExecStart.' >&2
    exit 1
}
sed \
    -e "s|^ExecStart=/usr/sbin/rm-android-displayd |ExecStart=$broker_remote_dir/rm-android-displayd |" \
    -e "s|--quill-library /usr/lib/libquill.so|--quill-library $broker_remote_dir/libquill.so|" \
    -e "s|--startup-image /usr/share/remarkable-android/android-starting.jpg|--startup-image $broker_remote_dir/android-starting.jpg|" \
    -e 's/^StartLimitAction=reboot$/StartLimitAction=none/' \
    "$displayd_unit_source" > "$broker_stage/rm-android-displayd.service"
if ! {
    [[ "$(grep -c '^ExecStart=' "$broker_stage/rm-android-displayd.service")" == 1 ]] &&
        grep -Fq "ExecStart=$broker_remote_dir/rm-android-displayd " \
            "$broker_stage/rm-android-displayd.service" &&
        grep -Fq -- "--quill-library $broker_remote_dir/libquill.so" \
            "$broker_stage/rm-android-displayd.service" &&
        grep -Fq -- "--startup-image $broker_remote_dir/android-starting.jpg" \
            "$broker_stage/rm-android-displayd.service" &&
        grep -Fxq 'Environment=RM_DISPLAYD_DISABLE_VENDOR_AUTO_PMODE=1' \
            "$broker_stage/rm-android-displayd.service" &&
        grep -Fxq 'Environment=RM_DISPLAYD_COLOR_CLEAN_SMALL_WAVEFORM=pen' \
            "$broker_stage/rm-android-displayd.service" &&
        ! grep -Fq 'ExecStart=/usr/sbin/rm-android-displayd ' \
            "$broker_stage/rm-android-displayd.service" &&
        ! grep -Fq -- '--quill-library /usr/lib/libquill.so' \
            "$broker_stage/rm-android-displayd.service"
}; then
    echo 'Generated runtime display unit has an unexpected ExecStart.' >&2
    exit 1
fi
sed \
    -e "s|^ExecStart=/usr/sbin/rm-android-startup-gate |ExecStart=$startup_gate_runtime_path |" \
    "$startup_gate_unit_source" > "$broker_stage/rm-android-startup-gate.service"
if ! {
    [[ "$(grep -c '^ExecStart=' "$broker_stage/rm-android-startup-gate.service")" == 1 ]] &&
        grep -Fq "ExecStart=$startup_gate_runtime_path " \
            "$broker_stage/rm-android-startup-gate.service" &&
        ! grep -Fq 'ExecStart=/usr/sbin/rm-android-startup-gate ' \
            "$broker_stage/rm-android-startup-gate.service"
}; then
    echo 'Generated runtime startup-gate unit has an unexpected ExecStart.' >&2
    exit 1
fi
sed \
    -e "s|^ExecStart=/usr/lib/remarkable-android/ack-android-ui$|ExecStart=$broker_remote_dir/ack-android-ui|" \
    "$ui_ready_unit_source" > "$broker_stage/rm-android-ui-ready.service"
grep -Fqx "ExecStart=$broker_remote_dir/ack-android-ui" \
    "$broker_stage/rm-android-ui-ready.service" || {
    echo 'Generated runtime UI-ready unit has an unexpected ExecStart.' >&2
    exit 1
}
sed \
    -e "s|^ExecStart=/usr/sbin/rm-inkd |ExecStart=$ink_runtime_path |" \
    -e 's/^StartLimitAction=reboot$/StartLimitAction=none/' \
    "$inkd_unit_source" > "$broker_stage/rm-inkd.service"
if ! {
    [[ "$(grep -c '^ExecStart=' "$broker_stage/rm-inkd.service")" == 1 ]] &&
        grep -Fq "ExecStart=$ink_runtime_path " \
            "$broker_stage/rm-inkd.service" &&
        ! grep -Fq 'ExecStart=/usr/sbin/rm-inkd ' \
            "$broker_stage/rm-inkd.service"
}; then
    echo 'Generated runtime ink unit has an unexpected ExecStart.' >&2
    exit 1
fi
ink_exec_line="$(grep '^ExecStart=' "$broker_stage/rm-inkd.service")"
printf '[Unit]\nStartLimitAction=none\n\n[Service]\nExecStart=\n%s\n' \
    "$ink_exec_line" > "$broker_stage/rm-inkd-runtime-override.conf"
grep -Fqx "$ink_exec_line" "$broker_stage/rm-inkd-runtime-override.conf" || {
    echo 'Generated runtime ink override has an unexpected ExecStart.' >&2
    exit 1
}
sed \
    -e "s|^ExecStart=/usr/sbin/rm-android-sleepd |ExecStart=$broker_remote_dir/rm-android-sleepd |" \
    -e "/^ExecStart=.*rm-android-sleepd /s|$| --vpdd-timeout /sys/bus/i2c/devices/$expected_panel_i2c/vpdd_timeout_ms --panel-wakeup-name $expected_panel_i2c|" \
    "$sleepd_unit_source" > "$broker_stage/rm-android-sleepd.service"
if ! {
    [[ "$(grep -c '^ExecStart=' "$broker_stage/rm-android-sleepd.service")" == 1 ]] &&
        grep -Fq "ExecStart=$broker_remote_dir/rm-android-sleepd " \
            "$broker_stage/rm-android-sleepd.service" &&
        grep -Fq -- "--socket /run/remarkable-android-guest/sleep-control.sock" \
            "$broker_stage/rm-android-sleepd.service" &&
        grep -Fq -- "--standby-freeze /run/remarkable-android/standby-base-frozen" \
            "$broker_stage/rm-android-sleepd.service" &&
        grep -Fq -- "--vpdd-timeout /sys/bus/i2c/devices/$expected_panel_i2c/vpdd_timeout_ms --panel-wakeup-name $expected_panel_i2c" \
            "$broker_stage/rm-android-sleepd.service" &&
        ! grep -Fq "$other_panel_i2c" "$broker_stage/rm-android-sleepd.service" &&
        ! grep -Fq 'ExecStart=/usr/sbin/rm-android-sleepd ' \
            "$broker_stage/rm-android-sleepd.service"
}; then
    echo 'Generated runtime sleep-coordinator unit has an unexpected target or ExecStart.' >&2
    exit 1
fi
# Older attended hot-patches may have left one or more runtime drop-ins which
# clear and replace ExecStart. A replacement main unit alone cannot outrank a
# drop-in, so publish a paired override of our own. The activation transaction
# quarantines the complete old drop-in directory first; otherwise an unknown
# historical filename can silently win the ExecStart reset order.
display_exec_line="$(grep '^ExecStart=' "$broker_stage/rm-android-displayd.service")"
printf '[Unit]\nStartLimitAction=none\n\n[Service]\nExecStart=\n%s\n' \
    "$display_exec_line" \
    > "$broker_stage/rm-android-displayd-runtime-override.conf"
grep -Fqx "$display_exec_line" \
    "$broker_stage/rm-android-displayd-runtime-override.conf" || {
    echo 'Generated runtime display override has an unexpected ExecStart.' >&2
    exit 1
}
sed \
    -e "s|^ExecStartPre=/usr/lib/remarkable-android/runtime-prepare start$|ExecStartPre=$broker_remote_dir/runtime-prepare start|" \
    -e "s|^ExecStopPost=/usr/lib/remarkable-android/runtime-prepare stop$|ExecStopPost=$broker_remote_dir/runtime-prepare stop|" \
    -e 's/^StartLimitAction=reboot$/StartLimitAction=none/' \
    "$container_unit_source" > "$broker_stage/rm-android-container.service"
sed -i \
    "/^\[Service\]$/a Environment=RM_ANDROID_ASSET_MANIFEST=$broker_remote_dir/runtime-assets.sha256\nEnvironment=RM_ANDROID_CUSTOM_IMAGE=$broker_remote_dir/remarkable-android-overlay.squashfs" \
    "$broker_stage/rm-android-container.service"
if ! {
    grep -Fqx "ExecStartPre=$broker_remote_dir/runtime-prepare start" \
        "$broker_stage/rm-android-container.service" &&
        grep -Fqx "ExecStopPost=$broker_remote_dir/runtime-prepare stop" \
            "$broker_stage/rm-android-container.service" &&
        grep -Fqx "Environment=RM_ANDROID_ASSET_MANIFEST=$broker_remote_dir/runtime-assets.sha256" \
            "$broker_stage/rm-android-container.service" &&
        grep -Fqx "Environment=RM_ANDROID_CUSTOM_IMAGE=$broker_remote_dir/remarkable-android-overlay.squashfs" \
            "$broker_stage/rm-android-container.service" &&
        ! grep -Fq 'ExecStartPre=/usr/lib/remarkable-android/runtime-prepare start' \
            "$broker_stage/rm-android-container.service" &&
        ! grep -Fq 'ExecStopPost=/usr/lib/remarkable-android/runtime-prepare stop' \
            "$broker_stage/rm-android-container.service"
}; then
    echo 'Generated runtime container unit has unexpected preparation hooks.' >&2
    exit 1
fi
(
    cd "$broker_stage"
    sha256sum rm-androidd.service > rm-androidd.service.sha256
    sha256sum rm-android-displayd.service > rm-android-displayd.service.sha256
    sha256sum rm-android-displayd-runtime-override.conf \
        > rm-android-displayd-runtime-override.conf.sha256
    sha256sum rm-android-startup-gate.service \
        > rm-android-startup-gate.service.sha256
    sha256sum rm-android-ui-ready.service > rm-android-ui-ready.service.sha256
    sha256sum android-starting.jpg > android-starting.jpg.sha256
    sha256sum ack-android-ui > ack-android-ui.sha256
    sha256sum rm-inkd.service > rm-inkd.service.sha256
    sha256sum rm-inkd-runtime-override.conf \
        > rm-inkd-runtime-override.conf.sha256
    sha256sum rm-android-sleepd.service > rm-android-sleepd.service.sha256
    sha256sum rm-android-container.service > rm-android-container.service.sha256
    sha256sum runtime-assets.sha256 > runtime-assets.sha256.sha256
)
unit_digest="$(sha256sum "$broker_stage/rm-androidd.service" | cut -d' ' -f1)"
display_unit_digest="$(sha256sum "$broker_stage/rm-android-displayd.service" | cut -d' ' -f1)"
startup_gate_unit_digest="$(sha256sum "$broker_stage/rm-android-startup-gate.service" | cut -d' ' -f1)"
ui_ready_unit_digest="$(sha256sum "$broker_stage/rm-android-ui-ready.service" | cut -d' ' -f1)"
ink_unit_digest="$(sha256sum "$broker_stage/rm-inkd.service" | cut -d' ' -f1)"
sleepd_unit_digest="$(sha256sum "$broker_stage/rm-android-sleepd.service" | cut -d' ' -f1)"
container_unit_digest="$(sha256sum "$broker_stage/rm-android-container.service" | cut -d' ' -f1)"
incoming_broker_dir="/home/root/.rm-android-stack-incoming-${digest:0:8}-${displayd_digest:0:8}-${runtime_prepare_digest:0:8}-${oci_policy_template_digest:0:8}"
old_container_pid="$(ssh "${ssh_options[@]}" "$host" \
    'systemctl show rm-android-container -p MainPID --value')"
trusted_manifest_remote=/usr/lib/remarkable-android/runtime-assets.sha256
canonical_overlay_remote="/home/root/.local/share/remarkable-android/$channel/remarkable-android-overlay.squashfs"
# Both remote paths are locally constructed from fixed roots and the validated
# runtime channel; the client-side expansion is deliberate.
# shellcheck disable=SC2029
trusted_manifest_before="$(ssh "${ssh_options[@]}" "$host" \
    "sha256sum '$trusted_manifest_remote'" | cut -d' ' -f1)"
# shellcheck disable=SC2029
canonical_overlay_before="$(ssh "${ssh_options[@]}" "$host" \
    "sha256sum '$canonical_overlay_remote'" | cut -d' ' -f1)"

echo "Overlay $digest"
echo "Control broker $broker_digest"
echo "Display daemon $displayd_digest"
echo "Startup gate $startup_gate_digest"
echo "Ink daemon $inkd_digest"
echo "Sleep coordinator $sleepd_digest ($RM_DEVICE_FAMILY/$expected_panel_i2c)"
echo "Quill shim $quill_digest"
echo "Runtime prepare $runtime_prepare_digest"
echo "OCI device policy $oci_device_policy_digest"
echo "OCI policy template $oci_policy_template_digest"
echo "Copying to the device ..."
# The directory suffix contains only locally computed hexadecimal digests.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" "mkdir -p '$incoming_broker_dir'"
scp "${ssh_options[@]}" -q \
    "$broker_stage/rm-androidd" \
    "$broker_stage/rm-androidd.sha256" \
    "$broker_stage/rm-androidd.service" \
    "$broker_stage/rm-androidd.service.sha256" \
    "$broker_stage/rm-android-displayd" \
    "$broker_stage/rm-android-displayd.sha256" \
    "$broker_stage/rm-android-displayd.service" \
    "$broker_stage/rm-android-displayd.service.sha256" \
    "$broker_stage/rm-android-displayd-runtime-override.conf" \
    "$broker_stage/rm-android-displayd-runtime-override.conf.sha256" \
    "$broker_stage/rm-android-startup-gate" \
    "$broker_stage/rm-android-startup-gate.sha256" \
    "$broker_stage/rm-android-startup-gate.service" \
    "$broker_stage/rm-android-startup-gate.service.sha256" \
    "$broker_stage/rm-android-ui-ready.service" \
    "$broker_stage/rm-android-ui-ready.service.sha256" \
    "$broker_stage/android-starting.jpg" \
    "$broker_stage/android-starting.jpg.sha256" \
    "$broker_stage/ack-android-ui" \
    "$broker_stage/ack-android-ui.sha256" \
    "$broker_stage/rm-inkd" \
    "$broker_stage/rm-inkd.sha256" \
    "$broker_stage/rm-inkd.service" \
    "$broker_stage/rm-inkd.service.sha256" \
    "$broker_stage/rm-inkd-runtime-override.conf" \
    "$broker_stage/rm-inkd-runtime-override.conf.sha256" \
    "$broker_stage/rm-android-sleepd" \
    "$broker_stage/rm-android-sleepd.sha256" \
    "$broker_stage/rm-android-sleepd.service" \
    "$broker_stage/rm-android-sleepd.service.sha256" \
    "$broker_stage/libquill.so" \
    "$broker_stage/libquill.so.sha256" \
    "$broker_stage/remarkable-android-overlay.squashfs" \
    "$broker_stage/remarkable-android-overlay.squashfs.sha256" \
    "$broker_stage/runtime-prepare" \
    "$broker_stage/runtime-prepare.sha256" \
    "$broker_stage/oci-device-policy" \
    "$broker_stage/oci-device-policy.sha256" \
    "$broker_stage/oci-config.json" \
    "$broker_stage/oci-config.json.sha256" \
    "$broker_stage/runtime-assets.sha256" \
    "$broker_stage/runtime-assets.sha256.sha256" \
    "$broker_stage/rm-android-container.service" \
    "$broker_stage/rm-android-container.service.sha256" \
    "$host:$incoming_broker_dir/"

# The OCI guest-directory binding and all of its providers are one contract.
# Validate/stage providers before changing any live display/container units.
interface_bundle="$(bash "$workspace_root/scripts/deploy-host-interfaces.sh" --stage-only)"
recover_interfaces_on_exit() {
    local result=$?
    if [[ "$result" != 0 ]]; then
        # shellcheck disable=SC2029
        ssh "${ssh_options[@]}" "$host" "/bin/bash '$interface_bundle/guest-interface-transaction.sh' rollback '$interface_bundle'" || true
    fi
}
trap recover_interfaces_on_exit EXIT
ssh "${ssh_options[@]}" "$host" /bin/sh -s -- \
    "$digest" "$broker_digest" "$displayd_digest" "$startup_gate_digest" \
    "$inkd_digest" "$quill_digest" "$unit_digest" "$display_unit_digest" \
    "$startup_gate_unit_digest" "$ui_ready_unit_digest" "$ink_unit_digest" \
    "$container_unit_digest" "$incoming_broker_dir" "$broker_remote_dir" \
    "$ink_runtime_path" "$startup_gate_runtime_path" "$sleepd_digest" \
    "$sleepd_unit_digest" <<'REMOTE'
set -eu
digest="$1"
broker_digest="$2"
displayd_digest="$3"
startup_gate_digest="$4"
inkd_digest="$5"
quill_digest="$6"
unit_digest="$7"
display_unit_digest="$8"
startup_gate_unit_digest="$9"
ui_ready_unit_digest="${10}"
ink_unit_digest="${11}"
container_unit_digest="${12}"
incoming_broker_dir="${13}"
broker_dir="${14}"
ink_runtime_path="${15}"
startup_gate_runtime_path="${16}"
sleepd_digest="${17}"
sleepd_unit_digest="${18}"
broker_runtime_unit=/run/systemd/system/rm-androidd.service
display_runtime_unit=/run/systemd/system/rm-android-displayd.service
startup_gate_runtime_unit=/run/systemd/system/rm-android-startup-gate.service
ui_ready_runtime_unit=/run/systemd/system/rm-android-ui-ready.service
ink_runtime_unit=/run/systemd/system/rm-inkd.service
sleep_runtime_unit=/run/systemd/system/rm-android-sleepd.service
ink_override_dir=/run/systemd/system/rm-inkd.service.d
ink_override_name=zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz-runtime-stack.conf
ink_override_unit="$ink_override_dir/$ink_override_name"
display_override_dir=/run/systemd/system/rm-android-displayd.service.d
display_override_name=zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz-runtime-stack.conf
display_override_unit="$display_override_dir/$display_override_name"
sleep_override_dir=/run/systemd/system/rm-android-sleepd.service.d
container_runtime_unit=/run/systemd/system/rm-android-container.service
boot_success_override_dir=/run/systemd/system/rm-android-boot-success.service.d
boot_success_safety_unit="$boot_success_override_dir/90-attended-hotpatch-no-reboot.conf"
previous_broker_runtime_unit=/run/rm-androidd.service.before-hotpatch
previous_display_runtime_unit=/run/rm-android-displayd.service.before-hotpatch
previous_startup_gate_runtime_unit=/run/rm-android-startup-gate.service.before-hotpatch
previous_ui_ready_runtime_unit=/run/rm-android-ui-ready.service.before-hotpatch
previous_ink_runtime_unit=/run/rm-inkd.service.before-hotpatch
previous_sleep_runtime_unit=/run/rm-android-sleepd.service.before-hotpatch
previous_ink_override_dir=/run/rm-inkd.service.d.before-hotpatch
previous_display_override_dir=/run/rm-android-displayd.service.d.before-hotpatch
previous_sleep_override_dir=/run/rm-android-sleepd.service.d.before-hotpatch
previous_container_runtime_unit=/run/rm-android-container.service.before-hotpatch
had_previous_broker_runtime_unit=0
had_previous_display_runtime_unit=0
had_previous_startup_gate_runtime_unit=0
had_previous_ui_ready_runtime_unit=0
had_previous_ink_runtime_unit=0
had_previous_sleep_runtime_unit=0
had_previous_ink_override_dir=0
had_previous_display_override_dir=0
had_previous_sleep_override_dir=0
had_previous_container_runtime_unit=0

got="$(sha256sum "$incoming_broker_dir/remarkable-android-overlay.squashfs" | cut -d' ' -f1)"
[ "$got" = "$digest" ] || {
    echo "Overlay transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-androidd" | cut -d' ' -f1)"
[ "$got" = "$broker_digest" ] || {
    echo "Broker transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-androidd.service" | cut -d' ' -f1)"
[ "$got" = "$unit_digest" ] || {
    echo "Broker-unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-displayd" | cut -d' ' -f1)"
[ "$got" = "$displayd_digest" ] || {
    echo "Display-daemon transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-inkd" | cut -d' ' -f1)"
[ "$got" = "$inkd_digest" ] || {
    echo "Ink-daemon transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-sleepd" | cut -d' ' -f1)"
[ "$got" = "$sleepd_digest" ] || {
    echo "Sleep-coordinator transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-sleepd.service" | cut -d' ' -f1)"
[ "$got" = "$sleepd_unit_digest" ] || {
    echo "Sleep-coordinator unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/libquill.so" | cut -d' ' -f1)"
[ "$got" = "$quill_digest" ] || {
    echo "Quill transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-displayd.service" | cut -d' ' -f1)"
[ "$got" = "$display_unit_digest" ] || {
    echo "Display-unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-startup-gate" | cut -d' ' -f1)"
[ "$got" = "$startup_gate_digest" ] || {
    echo "Startup-gate transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-startup-gate.service" | cut -d' ' -f1)"
[ "$got" = "$startup_gate_unit_digest" ] || {
    echo "Startup-gate unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-ui-ready.service" | cut -d' ' -f1)"
[ "$got" = "$ui_ready_unit_digest" ] || {
    echo "UI-ready unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-inkd.service" | cut -d' ' -f1)"
[ "$got" = "$ink_unit_digest" ] || {
    echo "Ink-unit transfer corrupt: $got" >&2
    exit 1
}
got="$(sha256sum "$incoming_broker_dir/rm-android-container.service" | cut -d' ' -f1)"
[ "$got" = "$container_unit_digest" ] || {
    echo "Container-unit transfer corrupt: $got" >&2
    exit 1
}
(
    cd "$incoming_broker_dir"
    sha256sum -c rm-androidd.sha256
    sha256sum -c rm-androidd.service.sha256
    sha256sum -c rm-android-displayd.sha256
    sha256sum -c rm-android-displayd.service.sha256
    sha256sum -c rm-android-displayd-runtime-override.conf.sha256
    sha256sum -c rm-android-startup-gate.sha256
    sha256sum -c rm-android-startup-gate.service.sha256
    sha256sum -c rm-android-ui-ready.service.sha256
    sha256sum -c android-starting.jpg.sha256
    sha256sum -c ack-android-ui.sha256
    sha256sum -c rm-inkd.sha256
    sha256sum -c rm-inkd.service.sha256
    sha256sum -c rm-inkd-runtime-override.conf.sha256
    sha256sum -c rm-android-sleepd.sha256
    sha256sum -c rm-android-sleepd.service.sha256
    sha256sum -c libquill.so.sha256
    sha256sum -c remarkable-android-overlay.squashfs.sha256
    sha256sum -c runtime-prepare.sha256
    sha256sum -c oci-device-policy.sha256
    sha256sum -c oci-config.json.sha256
    sha256sum -c runtime-assets.sha256.sha256
    sha256sum -c rm-android-container.service.sha256
)
for marker in 'activity_generation=' 'cold_start=' 'activity_edge' \
              'component_generation=' 'component_edge' \
              'transition_generation=' 'transition_edge' 'reader_pages=' \
              'system.homeSettled' \
              'color_full_gpu_ghost' 'full-region-endpoint' 'refreshAfterTaps'; do
    strings "$incoming_broker_dir/rm-androidd" | grep -Fq "$marker" || {
        echo "Transferred broker lacks protocol marker: $marker" >&2
        exit 1
    }
done
for marker in 'startup gate: cannot secure ' \
              'startup gate: current Android Home is ready; input released'; do
    strings "$incoming_broker_dir/rm-android-startup-gate" | grep -Fq "$marker" || {
        echo "Transferred startup gate lacks feature marker: $marker" >&2
        exit 1
    }
done
for marker in 'ink.penRefresh' 'short marker tap' 'long marker tap' \
              'com.remarkable.eink.center.action.SHOW_QUICK_MODE'; do
    strings "$incoming_broker_dir/rm-inkd" | grep -Fq "$marker" || {
        echo "Transferred ink daemon lacks feature marker: $marker" >&2
        exit 1
    }
done
strings "$incoming_broker_dir/rm-android-sleepd" | \
    grep -Fq '/sys/bus/i2c/devices/' || {
    echo 'Transferred sleep coordinator lacks its target panel contract.' >&2
    exit 1
}
for marker in 'color_full_gpu_ghost' 'reader cleanup' \
              'ghost-bleach-now' 'ghost-bleach-then-color-full' \
              'RM_DISPLAYD_GPU_FULL_IDLE_MAX_CHANGED_PIXELS' \
              'RM_DISPLAYD_GPU_TRANSITION_DEPOSIT_MS' \
              'RM_DISPLAYD_GPU_TRANSITION_COMMIT_GUARD_MS' \
              'color #6 transition deposit armed' 'color #6 exact small partial' \
              'smallPartial' 'sceneGate' \
              'full-region-endpoint' 'tap-count endpoint' '"schemaVersion":13' \
              'settled Home refresh subsumed by startup clean' \
              'startup-gate: current-boot UI ready; input may release'; do
    strings "$incoming_broker_dir/rm-android-displayd" | grep -Fq "$marker" || {
        echo "Transferred display daemon lacks feature marker: $marker" >&2
        exit 1
    }
done
for marker in quill_wait_idle quill_ghost_control_available \
              quill_ghost_bleach_now; do
    strings "$incoming_broker_dir/libquill.so" | grep -Fq "$marker" || {
        echo "Transferred Quill shim lacks export marker: $marker" >&2
        exit 1
    }
done

mkdir -p "$broker_dir"
for name in rm-androidd rm-androidd.sha256 rm-androidd.service \
            rm-androidd.service.sha256 rm-android-displayd \
            rm-android-displayd.sha256 rm-android-displayd.service \
            rm-android-displayd.service.sha256 \
            rm-android-displayd-runtime-override.conf \
            rm-android-displayd-runtime-override.conf.sha256 \
            rm-android-startup-gate rm-android-startup-gate.sha256 \
            rm-android-startup-gate.service \
            rm-android-startup-gate.service.sha256 \
            rm-android-ui-ready.service rm-android-ui-ready.service.sha256 \
            android-starting.jpg android-starting.jpg.sha256 \
            ack-android-ui ack-android-ui.sha256 rm-inkd \
            rm-inkd.sha256 rm-inkd.service rm-inkd.service.sha256 libquill.so \
            rm-inkd-runtime-override.conf \
            rm-inkd-runtime-override.conf.sha256 \
            rm-android-sleepd rm-android-sleepd.sha256 \
            rm-android-sleepd.service rm-android-sleepd.service.sha256 \
            libquill.so.sha256 remarkable-android-overlay.squashfs \
            remarkable-android-overlay.squashfs.sha256 runtime-prepare \
            runtime-prepare.sha256 oci-device-policy \
            oci-device-policy.sha256 oci-config.json \
            oci-config.json.sha256 runtime-assets.sha256 \
            runtime-assets.sha256.sha256 rm-android-container.service \
            rm-android-container.service.sha256; do
    mv -f "$incoming_broker_dir/$name" "$broker_dir/$name"
done
rmdir "$incoming_broker_dir"
chmod 0755 "$broker_dir/rm-androidd"
chmod 0755 "$broker_dir/rm-android-displayd"
chmod 0755 "$broker_dir/rm-android-startup-gate"
chmod 0755 "$broker_dir/ack-android-ui"
chmod 0755 "$broker_dir/rm-inkd"
chmod 0755 "$broker_dir/rm-android-sleepd"
chmod 0755 "$broker_dir/libquill.so"
chmod 0755 "$broker_dir/runtime-prepare"
chmod 0755 "$broker_dir/oci-device-policy"
chmod 0444 "$broker_dir/oci-config.json"
chmod 0444 "$broker_dir/remarkable-android-overlay.squashfs"
chmod 0444 "$broker_dir/android-starting.jpg"
(
    cd "$broker_dir"
    sha256sum -c rm-androidd.sha256
    sha256sum -c rm-androidd.service.sha256
    sha256sum -c rm-android-displayd.sha256
    sha256sum -c rm-android-displayd.service.sha256
    sha256sum -c rm-android-displayd-runtime-override.conf.sha256
    sha256sum -c rm-android-startup-gate.sha256
    sha256sum -c rm-android-startup-gate.service.sha256
    sha256sum -c rm-android-ui-ready.service.sha256
    sha256sum -c android-starting.jpg.sha256
    sha256sum -c ack-android-ui.sha256
    sha256sum -c rm-inkd.sha256
    sha256sum -c rm-inkd.service.sha256
    sha256sum -c rm-inkd-runtime-override.conf.sha256
    sha256sum -c rm-android-sleepd.sha256
    sha256sum -c rm-android-sleepd.service.sha256
    sha256sum -c libquill.so.sha256
    sha256sum -c remarkable-android-overlay.squashfs.sha256
    sha256sum -c runtime-prepare.sha256
    sha256sum -c oci-device-policy.sha256
    sha256sum -c oci-config.json.sha256
    sha256sum -c runtime-assets.sha256.sha256
    sha256sum -c rm-android-container.service.sha256
)

# rm-inkd deliberately keeps ProtectHome=yes because it owns the raw marker
# device. Execute a checksum-addressed runtime copy instead of weakening that
# sandbox merely to reach the persistent, verified source under /home.
mkdir -p /run/remarkable-android /run/remarkable-android-guest
cp -f "$broker_dir/rm-inkd" "$ink_runtime_path.next"
chmod 0755 "$ink_runtime_path.next"
mv -f "$ink_runtime_path.next" "$ink_runtime_path"
[ "$(sha256sum "$ink_runtime_path" | cut -d' ' -f1)" = "$inkd_digest" ] || {
    echo 'Runtime ink-daemon copy failed its checksum.' >&2
    exit 1
}
cp -f "$broker_dir/rm-android-startup-gate" "$startup_gate_runtime_path.next"
chmod 0755 "$startup_gate_runtime_path.next"
mv -f "$startup_gate_runtime_path.next" "$startup_gate_runtime_path"
[ "$(sha256sum "$startup_gate_runtime_path" | cut -d' ' -f1)" = \
    "$startup_gate_digest" ] || {
    echo 'Runtime startup-gate copy failed its checksum.' >&2
    exit 1
}

mkdir -p /run/systemd/system
rm -f "$previous_broker_runtime_unit" "$previous_display_runtime_unit" \
    "$previous_startup_gate_runtime_unit" "$previous_ui_ready_runtime_unit" \
    "$previous_ink_runtime_unit" "$previous_sleep_runtime_unit" \
    "$previous_container_runtime_unit" \
    /run/rm-android-displayd-runtime-override.before-hotpatch
# A same-digest retry may have completed activation and boot attestation before
# losing its SSH session during final housekeeping. When the content-addressed
# directory already holds the first rollback copy, a leftover /run copy is
# redundant, not an ambiguous recovery source. Preserve the first copy and
# discard only that precisely named retry residue.
reconcile_retry_dropin_backup() {
    pending="$1"
    preserved="$2"
    if [ -e "$pending" ]; then
        if [ ! -d "$preserved" ]; then
            echo "Stale drop-in backup has no preserved rollback: $pending" >&2
            exit 1
        fi
        rm -rf "$preserved/$(basename "$pending")"
        rm -rf "$pending"
    fi
}
reconcile_retry_dropin_backup "$previous_display_override_dir" \
    "$broker_dir/previous-rm-android-displayd.service.d"
reconcile_retry_dropin_backup "$previous_ink_override_dir" \
    "$broker_dir/previous-rm-inkd.service.d"
reconcile_retry_dropin_backup "$previous_sleep_override_dir" \
    "$broker_dir/previous-rm-android-sleepd.service.d"
[ ! -e "$previous_display_override_dir" ] || {
    echo "Stale display drop-in backup exists: $previous_display_override_dir" >&2
    exit 1
}
[ ! -e "$previous_ink_override_dir" ] || {
    echo "Stale ink drop-in backup exists: $previous_ink_override_dir" >&2
    exit 1
}
[ ! -e "$previous_sleep_override_dir" ] || {
    echo "Stale sleep-coordinator drop-in backup exists: $previous_sleep_override_dir" >&2
    exit 1
}
if [ -f "$broker_runtime_unit" ]; then
    cp -f "$broker_runtime_unit" "$previous_broker_runtime_unit"
    had_previous_broker_runtime_unit=1
fi
if [ -f "$display_runtime_unit" ]; then
    cp -f "$display_runtime_unit" "$previous_display_runtime_unit"
    had_previous_display_runtime_unit=1
fi
if [ -f "$startup_gate_runtime_unit" ]; then
    cp -f "$startup_gate_runtime_unit" "$previous_startup_gate_runtime_unit"
    had_previous_startup_gate_runtime_unit=1
fi
if [ -f "$ui_ready_runtime_unit" ]; then
    cp -f "$ui_ready_runtime_unit" "$previous_ui_ready_runtime_unit"
    had_previous_ui_ready_runtime_unit=1
fi
if [ -f "$ink_runtime_unit" ]; then
    cp -f "$ink_runtime_unit" "$previous_ink_runtime_unit"
    had_previous_ink_runtime_unit=1
fi
if [ -f "$sleep_runtime_unit" ]; then
    cp -f "$sleep_runtime_unit" "$previous_sleep_runtime_unit"
    had_previous_sleep_runtime_unit=1
fi
if [ -d "$ink_override_dir" ]; then
    mv "$ink_override_dir" "$previous_ink_override_dir"
    had_previous_ink_override_dir=1
fi
if [ -d "$display_override_dir" ]; then
    mv "$display_override_dir" "$previous_display_override_dir"
    had_previous_display_override_dir=1
fi
if [ -d "$sleep_override_dir" ]; then
    mv "$sleep_override_dir" "$previous_sleep_override_dir"
    had_previous_sleep_override_dir=1
fi
if [ -f "$container_runtime_unit" ]; then
    cp -f "$container_runtime_unit" "$previous_container_runtime_unit"
    had_previous_container_runtime_unit=1
fi
mkdir -p "$display_override_dir"
mkdir -p "$ink_override_dir"
cp -f "$broker_dir/rm-androidd.service" "$broker_runtime_unit.next"
mv -f "$broker_runtime_unit.next" "$broker_runtime_unit"
cp -f "$broker_dir/rm-android-displayd.service" "$display_runtime_unit.next"
mv -f "$display_runtime_unit.next" "$display_runtime_unit"
cp -f "$broker_dir/rm-android-startup-gate.service" \
    "$startup_gate_runtime_unit.next"
mv -f "$startup_gate_runtime_unit.next" "$startup_gate_runtime_unit"
cp -f "$broker_dir/rm-android-ui-ready.service" "$ui_ready_runtime_unit.next"
mv -f "$ui_ready_runtime_unit.next" "$ui_ready_runtime_unit"
cp -f "$broker_dir/rm-android-displayd-runtime-override.conf" \
    "$display_override_unit.next"
mv -f "$display_override_unit.next" "$display_override_unit"
cp -f "$broker_dir/rm-inkd.service" "$ink_runtime_unit.next"
mv -f "$ink_runtime_unit.next" "$ink_runtime_unit"
cp -f "$broker_dir/rm-inkd-runtime-override.conf" "$ink_override_unit.next"
mv -f "$ink_override_unit.next" "$ink_override_unit"
cp -f "$broker_dir/rm-android-sleepd.service" "$sleep_runtime_unit.next"
mv -f "$sleep_runtime_unit.next" "$sleep_runtime_unit"
cp -f "$broker_dir/rm-android-container.service" "$container_runtime_unit.next"
mv -f "$container_runtime_unit.next" "$container_runtime_unit"
# A failed test guest must return control to this attended transaction so it
# can restore the previous runtime. The installed boot-success unit normally
# reboots the host on a 240-second readiness failure; that is correct for an
# unattended production boot but races (and defeats) hot-patch rollback.
mkdir -p "$boot_success_override_dir"
printf '[Unit]\nFailureAction=none\n' > "$boot_success_safety_unit.next"
mv -f "$boot_success_safety_unit.next" "$boot_success_safety_unit"
systemctl daemon-reload

rollback_runtime_units() {
    if [ "$had_previous_broker_runtime_unit" = 1 ]; then
        cp -f "$previous_broker_runtime_unit" "$broker_runtime_unit"
    else
        rm -f "$broker_runtime_unit"
    fi
    if [ "$had_previous_display_runtime_unit" = 1 ]; then
        cp -f "$previous_display_runtime_unit" "$display_runtime_unit"
    else
        rm -f "$display_runtime_unit"
    fi
    if [ "$had_previous_startup_gate_runtime_unit" = 1 ]; then
        cp -f "$previous_startup_gate_runtime_unit" "$startup_gate_runtime_unit"
    else
        rm -f "$startup_gate_runtime_unit"
    fi
    if [ "$had_previous_ui_ready_runtime_unit" = 1 ]; then
        cp -f "$previous_ui_ready_runtime_unit" "$ui_ready_runtime_unit"
    else
        rm -f "$ui_ready_runtime_unit"
    fi
    rm -rf "$display_override_dir"
    if [ "$had_previous_display_override_dir" = 1 ]; then
        mv "$previous_display_override_dir" "$display_override_dir"
    else
        mkdir -p "$display_override_dir"
    fi
    if [ "$had_previous_ink_runtime_unit" = 1 ]; then
        cp -f "$previous_ink_runtime_unit" "$ink_runtime_unit"
    else
        rm -f "$ink_runtime_unit"
    fi
    if [ "$had_previous_sleep_runtime_unit" = 1 ]; then
        cp -f "$previous_sleep_runtime_unit" "$sleep_runtime_unit"
    else
        rm -f "$sleep_runtime_unit"
    fi
    rm -rf "$ink_override_dir"
    if [ "$had_previous_ink_override_dir" = 1 ]; then
        mv "$previous_ink_override_dir" "$ink_override_dir"
    else
        mkdir -p "$ink_override_dir"
    fi
    rm -rf "$sleep_override_dir"
    if [ "$had_previous_sleep_override_dir" = 1 ]; then
        mv "$previous_sleep_override_dir" "$sleep_override_dir"
    fi
    if [ "$had_previous_container_runtime_unit" = 1 ]; then
        cp -f "$previous_container_runtime_unit" "$container_runtime_unit"
    else
        rm -f "$container_runtime_unit"
    fi
    rm -f "$boot_success_safety_unit"
    rmdir "$boot_success_override_dir" 2>/dev/null || true
    systemctl daemon-reload
    systemctl reset-failed rm-android-sleepd rm-android-displayd rm-inkd rm-androidd 2>/dev/null || true
    systemctl restart rm-android-sleepd 2>/dev/null || true
    systemctl restart rm-android-displayd 2>/dev/null || true
    systemctl --job-mode=ignore-dependencies restart rm-inkd 2>/dev/null || true
    systemctl --job-mode=ignore-dependencies restart rm-androidd 2>/dev/null || true
}

if [ "$(systemctl show rm-android-boot-success -p FailureAction --value)" != none ]; then
    rollback_runtime_units
    echo 'Could not disarm the production reboot action for attended rollback.' >&2
    exit 1
fi

# Activate and verify the complete host stack before touching the container.
# Restarting displayd disconnects the current HWC client, so the caller always
# restarts Android after this block. The USB network may then re-enumerate; no
# correctness-critical host activation step may live after that boundary.
if ! systemctl restart rm-android-sleepd; then
    rollback_runtime_units
    echo 'Current sleep coordinator failed; restored the previous runtime units.' >&2
    exit 1
fi
attempt=0
while [ "$attempt" -lt 10 ]; do
    sleep_pid="$(systemctl show rm-android-sleepd -p MainPID --value)"
    if systemctl -q is-active rm-android-sleepd &&
            [ -S /run/remarkable-android-guest/sleep-control.sock ] &&
            [ -n "$sleep_pid" ] && [ "$sleep_pid" != 0 ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
sleep_pid="$(systemctl show rm-android-sleepd -p MainPID --value)"
if ! systemctl -q is-active rm-android-sleepd ||
        [ ! -S /run/remarkable-android-guest/sleep-control.sock ] ||
        [ -z "$sleep_pid" ] || [ "$sleep_pid" = 0 ] ||
        [ "$(sha256sum "/proc/$sleep_pid/exe" | cut -d' ' -f1)" != "$sleepd_digest" ] ||
        ! systemctl show rm-android-sleepd -p ExecStart | grep -Fq "$broker_dir/rm-android-sleepd"; then
    rollback_runtime_units
    echo 'Running sleep coordinator does not match the paired target artifact.' >&2
    exit 1
fi
if ! systemctl --job-mode=ignore-dependencies restart rm-android-displayd; then
    rollback_runtime_units
    echo 'Current display daemon failed; restored both previous runtime units.' >&2
    exit 1
fi
attempt=0
while [ "$attempt" -lt 30 ]; do
    display_pid="$(systemctl show rm-android-displayd -p MainPID --value)"
    if systemctl -q is-active rm-android-displayd && \
            [ -S /run/remarkable-android-guest/frame.sock ] && \
            [ -S /run/remarkable-android-guest/display-snapshot.sock ] && \
            [ -S /run/remarkable-android/ink-render.sock ] && \
            [ -r /run/remarkable-android/displayd.pid ] && \
            [ -n "$display_pid" ] && [ "$display_pid" != 0 ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
display_pid="$(systemctl show rm-android-displayd -p MainPID --value)"
if ! systemctl -q is-active rm-android-displayd || \
        [ ! -S /run/remarkable-android-guest/frame.sock ] || \
        [ ! -S /run/remarkable-android-guest/display-snapshot.sock ] || \
        [ ! -S /run/remarkable-android/ink-render.sock ] || \
        [ ! -r /run/remarkable-android/displayd.pid ] || \
        [ -z "$display_pid" ] || [ "$display_pid" = 0 ]; then
    rollback_runtime_units
    echo 'Current display daemon did not become ready; restored both previous runtime units.' >&2
    exit 1
fi
running_digest="$(sha256sum "/proc/$display_pid/exe" | cut -d' ' -f1)"
if [ "$running_digest" != "$displayd_digest" ] || \
        ! grep -Fq "$broker_dir/libquill.so" "/proc/$display_pid/maps"; then
    rollback_runtime_units
    echo 'Running display stack does not match the staged binary and Quill shim.' >&2
    exit 1
fi
systemctl show rm-android-displayd -p ExecStart | \
        grep -Fq "$broker_dir/rm-android-displayd" &&
    systemctl show rm-android-displayd -p ExecStart | \
        grep -Fq "$broker_dir/libquill.so" &&
    systemctl show rm-android-displayd -p DropInPaths | \
        grep -Fq "$display_override_unit" &&
    systemctl show rm-android-displayd -p Environment | \
        grep -Fq 'RM_DISPLAYD_DISABLE_VENDOR_AUTO_PMODE=1' &&
    systemctl show rm-android-displayd -p Environment | \
        grep -Fq 'RM_DISPLAYD_COLOR_CLEAN_SMALL_WAVEFORM=pen' || {
    rollback_runtime_units
    echo 'Runtime unit did not select the paired display stack and PMode policy.' >&2
    exit 1
}

if ! systemctl --job-mode=ignore-dependencies restart rm-inkd; then
    rollback_runtime_units
    echo 'Current ink daemon failed; restored the previous runtime units.' >&2
    exit 1
fi
attempt=0
while [ "$attempt" -lt 30 ]; do
    ink_pid="$(systemctl show rm-inkd -p MainPID --value)"
    if systemctl -q is-active rm-inkd && \
            [ -S /run/remarkable-android-guest/ink-control.sock ] && \
            [ -n "$ink_pid" ] && [ "$ink_pid" != 0 ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
ink_pid="$(systemctl show rm-inkd -p MainPID --value)"
if ! systemctl -q is-active rm-inkd || \
        [ ! -S /run/remarkable-android-guest/ink-control.sock ] || \
        [ -z "$ink_pid" ] || [ "$ink_pid" = 0 ]; then
    rollback_runtime_units
    echo 'Current ink daemon did not become ready; restored the previous runtime units.' >&2
    exit 1
fi
running_digest="$(sha256sum "/proc/$ink_pid/exe" | cut -d' ' -f1)"
if [ "$running_digest" != "$inkd_digest" ]; then
    rollback_runtime_units
    echo "Running ink daemon has unexpected hash: $running_digest" >&2
    exit 1
fi
systemctl show rm-inkd -p ExecStart | grep -Fq "$ink_runtime_path" &&
    systemctl show rm-inkd -p DropInPaths | grep -Fq "$ink_override_unit" || {
    rollback_runtime_units
    echo 'Runtime unit did not select the paired ink daemon.' >&2
    exit 1
}

if ! systemctl --job-mode=ignore-dependencies restart rm-androidd; then
    rollback_runtime_units
    echo 'Current control broker failed; restored both previous runtime units.' >&2
    exit 1
fi
attempt=0
while [ "$attempt" -lt 10 ]; do
    main_pid="$(systemctl show rm-androidd -p MainPID --value)"
    if systemctl -q is-active rm-androidd && \
            [ -S /run/remarkable-android-guest/control.sock ] && \
            [ -n "$main_pid" ] && [ "$main_pid" != 0 ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
main_pid="$(systemctl show rm-androidd -p MainPID --value)"
if ! systemctl -q is-active rm-androidd || \
        [ ! -S /run/remarkable-android-guest/control.sock ] || \
        [ -z "$main_pid" ] || [ "$main_pid" = 0 ]; then
    rollback_runtime_units
    echo 'Current control broker did not become ready; restored both previous runtime units.' >&2
    exit 1
fi
running_digest="$(sha256sum "/proc/$main_pid/exe" | cut -d' ' -f1)"
if [ "$running_digest" != "$broker_digest" ]; then
    rollback_runtime_units
    echo "Running control broker has unexpected hash: $running_digest" >&2
    exit 1
fi
systemctl show rm-androidd -p ExecStart | grep -Fq "$broker_dir/rm-androidd" || {
    rollback_runtime_units
    echo 'Runtime unit did not select the paired control broker.' >&2
    exit 1
}
echo "Display, ink, and control stack active from $broker_dir"

# The canonical overlay and trusted manifest remain untouched. The runtime-only
# container unit points this one boot at the checksum-paired layer under /home.
grep -Fqx "$digest  remarkable-android-overlay.squashfs" \
    "$broker_dir/runtime-assets.sha256" || {
    rollback_runtime_units
    echo 'Runtime-only manifest does not trust the staged overlay.' >&2
    exit 1
}
systemctl show rm-android-container -p FragmentPath | \
    grep -Fq "$container_runtime_unit" || {
    rollback_runtime_units
    echo 'Runtime container unit was not selected.' >&2
    exit 1
}
# All overlay mtimes are the epoch, so PackageManager's newer parser cache
# never invalidates itself even though code/resources changed.
echo 'Dropping the PackageManager parse cache ...'
runc exec rm-android /system/bin/rm -rf /data/system/package_cache </dev/null || true
# A data-side dexopt from an older overlay takes precedence over the shipped
# system oat directory. ART rejects it safely when the APK CRC changes, but it
# still logs and maps the stale file before falling back; on this 2 GiB device
# that defeats the reason every replaced APK carries a matching odex/vdex.
# Remove only the fully enumerated cache entries for artifacts this overlay
# replaces. The next boot consumes their already-verified system preopt files;
# no broad dalvik-cache wipe or first-boot dex2oat storm is permitted.
echo 'Dropping stale ART overrides for replaced system artifacts ...'
runc exec rm-android /system/bin/rm -f \
    /data/dalvik-cache/arm64/system@framework@services.jar@classes.art \
    /data/dalvik-cache/arm64/system@framework@services.jar@classes.dex \
    /data/dalvik-cache/arm64/system@framework@services.jar@classes.vdex \
    /data/dalvik-cache/arm64/system@app@EinkProvision@EinkProvision.apk@classes.art \
    /data/dalvik-cache/arm64/system@app@EinkProvision@EinkProvision.apk@classes.dex \
    /data/dalvik-cache/arm64/system@app@EinkProvision@EinkProvision.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@priv-app@RemarkableAndroidCompanion@RemarkableAndroidCompanion.apk@classes.art \
    /data/dalvik-cache/arm64/system@priv-app@RemarkableAndroidCompanion@RemarkableAndroidCompanion.apk@classes.dex \
    /data/dalvik-cache/arm64/system@priv-app@RemarkableAndroidCompanion@RemarkableAndroidCompanion.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@priv-app@EinkCenter@EinkCenter.apk@classes.art \
    /data/dalvik-cache/arm64/system@priv-app@EinkCenter@EinkCenter.apk@classes.dex \
    /data/dalvik-cache/arm64/system@priv-app@EinkCenter@EinkCenter.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@priv-app@EinkMetricsHud@EinkMetricsHud.apk@classes.art \
    /data/dalvik-cache/arm64/system@priv-app@EinkMetricsHud@EinkMetricsHud.apk@classes.dex \
    /data/dalvik-cache/arm64/system@priv-app@EinkMetricsHud@EinkMetricsHud.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@priv-app@InkPad@InkPad.apk@classes.art \
    /data/dalvik-cache/arm64/system@priv-app@InkPad@InkPad.apk@classes.dex \
    /data/dalvik-cache/arm64/system@priv-app@InkPad@InkPad.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@priv-app@MarginNotes@MarginNotes.apk@classes.art \
    /data/dalvik-cache/arm64/system@priv-app@MarginNotes@MarginNotes.apk@classes.dex \
    /data/dalvik-cache/arm64/system@priv-app@MarginNotes@MarginNotes.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@product@app@Gallery2@Gallery2.apk@classes.art \
    /data/dalvik-cache/arm64/system@product@app@Gallery2@Gallery2.apk@classes.dex \
    /data/dalvik-cache/arm64/system@product@app@Gallery2@Gallery2.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@product@priv-app@InkLauncher@InkLauncher.apk@classes.art \
    /data/dalvik-cache/arm64/system@product@priv-app@InkLauncher@InkLauncher.apk@classes.dex \
    /data/dalvik-cache/arm64/system@product@priv-app@InkLauncher@InkLauncher.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@SystemUI@SystemUI.apk@classes.art \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@SystemUI@SystemUI.apk@classes.dex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@SystemUI@SystemUI.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Launcher3QuickStep@Launcher3QuickStep.apk@classes.art \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Launcher3QuickStep@Launcher3QuickStep.apk@classes.dex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Launcher3QuickStep@Launcher3QuickStep.apk@classes.vdex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Settings@Settings.apk@classes.art \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Settings@Settings.apk@classes.dex \
    /data/dalvik-cache/arm64/system@system_ext@priv-app@Settings@Settings.apk@classes.vdex \
    </dev/null || true
sync
echo "Runtime-only overlay staged at $broker_dir"
REMOTE

echo 'Restarting the container for the new display and interface connections ...'
# Android can re-enumerate the USB network before ssh receives the remote exit
# status. Readiness below proves both a new container PID and a completed boot,
# so a lost connection is not mistaken for success. A restart is required even
# when the squashfs is unchanged: HWC must reconnect to the replaced displayd.
# Stop both persistent input readers in the same remote transaction first.
# Pen Refresh or the standby coordinator may own EVIOCGRAB across a direct
# container restart; the gate must acquire both devices before either reader
# returns. The container's Wants=/ordering starts both after the gate.
# Independent of SSH, which may disconnect when MTP re-enumerates USB.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" \
    "systemd-run --unit=rm-android-interface-activate --collect /bin/bash -c 'systemctl stop rm-android-sleepd rm-inkd rm-android-container && /bin/bash $interface_bundle/guest-interface-transaction.sh apply $interface_bundle && systemctl start rm-android-container'" || true

echo "Waiting for Android to finish booting ..."
booted=0
for _ in $(seq 1 24); do
    # Container restart can briefly re-enumerate the USB network path. Treat a
    # failed readiness probe as "not ready yet" after the swap has succeeded.
    if ! state="$(ssh "${ssh_options[@]}" -o ConnectTimeout=8 "$host" \
        'runc exec rm-android /system/bin/getprop sys.boot_completed 2>/dev/null' \
        2>/dev/null | tr -d '\r\n')"; then
        state=""
    fi
    if [[ "$state" == "1" ]]; then
        ui_ready="$(ssh "${ssh_options[@]}" -o ConnectTimeout=8 "$host" \
            'test -f /run/remarkable-android/ui-ready && printf ready' \
            2>/dev/null || true)"
        current_container_pid="$(ssh "${ssh_options[@]}" \
            -o ConnectTimeout=8 "$host" \
            'systemctl show rm-android-container -p MainPID --value' \
            2>/dev/null || true)"
        if [[ "$ui_ready" == ready && -n "$current_container_pid" &&
              "$current_container_pid" != 0 &&
              "$current_container_pid" != "$old_container_pid" ]]; then
            booted=1
            break
        fi
    fi
    sleep 10
done
if [[ "$booted" != 1 ]]; then
    echo 'Android did not become ready; attempting the runtime-only rollback ...' >&2
    ssh "${ssh_options[@]}" -o ConnectTimeout=8 "$host" /bin/sh -s -- "$interface_bundle" <<'ROLLBACK' || true
set -eu
restore_unit() {
    service="$1"
    backup="/run/${service}.service.before-hotpatch"
    runtime="/run/systemd/system/${service}.service"
    if [ -f "$backup" ]; then
        cp -f "$backup" "$runtime"
    else
        rm -f "$runtime"
    fi
}
restore_unit rm-android-container
restore_unit rm-android-displayd
restore_unit rm-android-startup-gate
restore_unit rm-android-ui-ready
restore_unit rm-inkd
restore_unit rm-android-sleepd
restore_unit rm-androidd
rm -rf /run/systemd/system/rm-android-displayd.service.d
if [ -d /run/rm-android-displayd.service.d.before-hotpatch ]; then
    mv /run/rm-android-displayd.service.d.before-hotpatch \
        /run/systemd/system/rm-android-displayd.service.d
fi
rm -rf /run/systemd/system/rm-inkd.service.d
if [ -d /run/rm-inkd.service.d.before-hotpatch ]; then
    mv /run/rm-inkd.service.d.before-hotpatch \
        /run/systemd/system/rm-inkd.service.d
fi
rm -rf /run/systemd/system/rm-android-sleepd.service.d
if [ -d /run/rm-android-sleepd.service.d.before-hotpatch ]; then
    mv /run/rm-android-sleepd.service.d.before-hotpatch \
        /run/systemd/system/rm-android-sleepd.service.d
fi
systemctl daemon-reload
/bin/bash "$1/guest-interface-transaction.sh" rollback "$1"
systemctl restart rm-android-sleepd || true
systemctl --job-mode=ignore-dependencies restart rm-android-displayd || true
systemctl --job-mode=ignore-dependencies restart rm-inkd || true
systemctl --job-mode=ignore-dependencies restart rm-androidd || true
systemctl restart rm-android-container || true
ROLLBACK
    # Keep FailureAction=none across the recovery boot itself. Restoring the
    # production reboot action while the failed candidate's boot-success unit
    # is still transitioning can immediately reboot the host and erase /run,
    # defeating the rollback. Re-arm it only after the previous Android Home
    # has reached the panel again; if recovery also fails, leave the device
    # reachable for diagnosis instead of creating a reboot loop.
    rollback_ready=0
    for _ in $(seq 1 24); do
        if recovered="$(ssh "${ssh_options[@]}" -o ConnectTimeout=8 "$host" \
            'test "$(runc exec rm-android /system/bin/getprop sys.boot_completed 2>/dev/null)" = 1 && test -f /run/remarkable-android/ui-ready && printf ready' \
            2>/dev/null || true)" && [[ "$recovered" == ready ]]; then
            rollback_ready=1
            break
        fi
        sleep 10
    done
    if [[ "$rollback_ready" == 1 ]]; then
        ssh "${ssh_options[@]}" -o ConnectTimeout=8 "$host" \
            'rm -f /run/systemd/system/rm-android-boot-success.service.d/90-attended-hotpatch-no-reboot.conf; rmdir /run/systemd/system/rm-android-boot-success.service.d 2>/dev/null || true; systemctl daemon-reload; test "$(systemctl show rm-android-boot-success -p FailureAction --value)" = reboot' || true
        echo 'Previous Android runtime recovered after rollback.' >&2
    else
        echo 'Previous Android runtime did not recover; host reboot remains disarmed for diagnosis.' >&2
    fi
    echo "Android did not report boot_completed; check the device before deploying again." >&2
    exit 1
fi

# runtime-prepare may recreate the socket directory during the container
# restart. Rebind the already-verified broker and re-attest the display stack
# from a fresh SSH connection, after USB networking and Android are both back.
ssh "${ssh_options[@]}" "$host" /bin/sh -s -- \
    "$broker_digest" "$displayd_digest" "$startup_gate_digest" \
    "$inkd_digest" "$digest" "$broker_remote_dir" "$ink_runtime_path" \
    "$startup_gate_runtime_path" "$sleepd_digest" <<'REBIND'
set -eu
broker_digest="$1"
displayd_digest="$2"
startup_gate_digest="$3"
inkd_digest="$4"
overlay_digest="$5"
broker_dir="$6"
ink_runtime_path="$7"
startup_gate_runtime_path="$8"
sleepd_digest="$9"
display_pid="$(systemctl show rm-android-displayd -p MainPID --value)"
[ -n "$display_pid" ] && [ "$display_pid" != 0 ] && \
    systemctl -q is-active rm-android-displayd && \
    [ -S /run/remarkable-android-guest/frame.sock ] && \
    [ -S /run/remarkable-android-guest/display-snapshot.sock ] && \
    [ -S /run/remarkable-android/ink-render.sock ] && \
    [ "$(sha256sum "/proc/$display_pid/exe" | cut -d' ' -f1)" = \
        "$displayd_digest" ] && \
    grep -Fq "$broker_dir/libquill.so" "/proc/$display_pid/maps" || {
        echo 'Paired display stack did not survive Android restart.' >&2
        exit 1
    }
startup_gate_pid="$(systemctl show rm-android-startup-gate -p MainPID --value)"
[ -n "$startup_gate_pid" ] && [ "$startup_gate_pid" != 0 ] && \
    systemctl -q is-active rm-android-startup-gate && \
    [ -f /run/remarkable-android/ui-ready ] && \
    [ ! -e /run/remarkable-android/startup-gate-active ] && \
    [ "$(sha256sum "/proc/$startup_gate_pid/exe" | cut -d' ' -f1)" = \
        "$startup_gate_digest" ] && \
    systemctl show rm-android-startup-gate -p ExecStart | \
        grep -Fq "$startup_gate_runtime_path" && \
    systemctl -q is-active rm-android-ui-ready || {
        echo 'Startup input shield did not complete the exact Home handoff.' >&2
        exit 1
    }
ink_pid="$(systemctl show rm-inkd -p MainPID --value)"
[ -n "$ink_pid" ] && [ "$ink_pid" != 0 ] && \
    systemctl -q is-active rm-inkd && \
    [ -S /run/remarkable-android-guest/ink-control.sock ] && \
    [ "$(sha256sum "/proc/$ink_pid/exe" | cut -d' ' -f1)" = "$inkd_digest" ] && \
    systemctl show rm-inkd -p ExecStart | grep -Fq "$ink_runtime_path" || {
        echo 'Paired ink daemon did not survive Android restart.' >&2
        exit 1
    }
[ "$(sha256sum "$broker_dir/remarkable-android-overlay.squashfs" | cut -d' ' -f1)" = \
    "$overlay_digest" ] || {
    echo 'Runtime-only Android overlay hash changed after restart.' >&2
    exit 1
}
sleep_pid="$(systemctl show rm-android-sleepd -p MainPID --value)"
[ -n "$sleep_pid" ] && [ "$sleep_pid" != 0 ] && \
    systemctl -q is-active rm-android-sleepd && \
    [ -S /run/remarkable-android-guest/sleep-control.sock ] && \
    [ "$(sha256sum "/proc/$sleep_pid/exe" | cut -d' ' -f1)" = \
        "$sleepd_digest" ] && \
    systemctl show rm-android-sleepd -p ExecStart | \
        grep -Fq "$broker_dir/rm-android-sleepd" && \
    grep -Eq '"screen":"(on|off)"' \
        /run/remarkable-android/sleep-state.json && \
    grep -Fq '"heartbeatFresh":true' \
        /run/remarkable-android/sleep-state.json || {
        echo 'Paired sleep coordinator did not receive the current guest lease.' >&2
        exit 1
    }
systemctl show rm-android-container -p ExecStartPre | \
    grep -Fq "$broker_dir/runtime-prepare" &&
    systemctl show rm-android-container -p Environment | \
        grep -Fq "RM_ANDROID_CUSTOM_IMAGE=$broker_dir/remarkable-android-overlay.squashfs" || {
    echo 'Android did not boot through the runtime-only overlay unit.' >&2
    exit 1
}
systemctl --job-mode=ignore-dependencies restart rm-androidd
attempt=0
while [ "$attempt" -lt 10 ]; do
    pid="$(systemctl show rm-androidd -p MainPID --value)"
    if systemctl -q is-active rm-androidd && \
            [ -S /run/remarkable-android-guest/control.sock ] && \
            [ -n "$pid" ] && [ "$pid" != 0 ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
pid="$(systemctl show rm-androidd -p MainPID --value)"
[ -n "$pid" ] && [ "$pid" != 0 ] && \
    systemctl -q is-active rm-androidd && \
    [ -S /run/remarkable-android-guest/control.sock ] || {
        echo 'Paired control broker did not rebind after Android restart.' >&2
        exit 1
    }
running="$(sha256sum "/proc/$pid/exe" | cut -d' ' -f1)"
[ "$running" = "$broker_digest" ] || {
    echo "Rebound control broker has unexpected hash: $running" >&2
    exit 1
}
systemctl show rm-androidd -p ExecStart | grep -Fq "$broker_dir/rm-androidd" || {
    echo 'Rebound control broker does not use the paired runtime unit.' >&2
    exit 1
}
# The candidate boot has passed every readiness and binary attestation. Restore
# the production failure action for future unattended boots; it was suppressed
# only while this process still had a complete rollback transaction available.
rm -f /run/systemd/system/rm-android-boot-success.service.d/90-attended-hotpatch-no-reboot.conf
rmdir /run/systemd/system/rm-android-boot-success.service.d 2>/dev/null || true
systemctl daemon-reload
# The paired interface transaction keeps its own guard until its guest-side
# checks also pass; commit below restores the original effective action.
echo "Display stack attested (pid $display_pid); startup gate released (pid $startup_gate_pid); ink daemon attested (pid $ink_pid); sleep coordinator attested (pid $sleep_pid); control broker rebound (pid $pid)"
preserve_first_dropin_backup() {
    pending="$1"
    preserved="$2"
    if [ ! -d "$pending" ]; then
        return
    fi
    if [ -e "$preserved" ]; then
        # The digest directory already carries the rollback from its first
        # activation. A retry's backup describes the same active hot-patch and
        # must not be nested over that older recovery point.
        rm -rf "$preserved/$(basename "$pending")"
        rm -rf "$pending"
    else
        mv "$pending" "$preserved"
    fi
}
preserve_first_dropin_backup \
    /run/rm-android-displayd.service.d.before-hotpatch \
    "$broker_dir/previous-rm-android-displayd.service.d"
preserve_first_dropin_backup /run/rm-inkd.service.d.before-hotpatch \
    "$broker_dir/previous-rm-inkd.service.d"
preserve_first_dropin_backup /run/rm-android-sleepd.service.d.before-hotpatch \
    "$broker_dir/previous-rm-android-sleepd.service.d"
rm -f /run/rm-android-container.service.before-hotpatch \
    /run/rm-android-displayd.service.before-hotpatch \
    /run/rm-android-startup-gate.service.before-hotpatch \
    /run/rm-android-ui-ready.service.before-hotpatch \
    /run/rm-inkd.service.before-hotpatch \
    /run/rm-android-sleepd.service.before-hotpatch \
    /run/rm-android-displayd-runtime-override.before-hotpatch \
    /run/rm-androidd.service.before-hotpatch
REBIND

# Verify every host-role app, not only the always-running E-Ink Center. A
# synthetic authorized probe cannot prove that an app left its legacy UID.
auth_contract="$(base64 -w 0 "$workspace_root/packaging/rootfs/usr/share/remarkable-android/host-app-auth.tsv")"
# Intentional client-side expansion of a base64-encoded, non-secret data file.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" \
    "/bin/bash -s -- --contract-base64 '$auth_contract'" \
    < "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/check-host-app-auth"

# Prove the actual running broker preserves the modern wire fields. Generation
# zero is explicitly a picker/non-activity write, so this cannot earn or queue
# a launch refresh and does not depend on an app identity.
ssh "${ssh_options[@]}" "$host" /bin/sh -s <<'PROBE'
set -eu
mode="$(sed -n '1p' /run/remarkable-android-guest/display-mode)"
# A synthetic protocol probe alone can pass while the actual app is denied
# (legacy data images retain android.uid.system despite sharedUserMaxSdkVersion).
# Prove the running app has the same isolated identity and permission groups.
eink_pid="$(runc exec rm-android /system/bin/pidof com.remarkable.eink.center </dev/null | awk '{print $1}')"
case "$eink_pid" in ''|*[!0-9]*) echo 'E-Ink Center is not running after hot-patch.' >&2; exit 1 ;; esac
eink_identity="$(runc exec rm-android /system/bin/cat "/proc/$eink_pid/status" </dev/null)"
printf '%s\n' "$eink_identity" | awk '
    /^Uid:/ { uid = ($2 >= 10000 && $2 < 20000) }
    /^Groups:/ { for (i=2; i<=NF; ++i) groups[$i]=1 }
    END { exit !(uid && groups[2900] && groups[2901] && groups[2905]) }
' || {
    echo 'E-Ink Center retains an incompatible legacy identity or lacks host permissions; app data needs a backed-up migration.' >&2
    exit 1
}
case "$mode" in
    auto|mono_fast|mono_quality|color|color_full_gpu_ghost)
        ;;
    *)
        echo "Cannot probe invalid current display mode: $mode" >&2
        exit 1
        ;;
esac
request="{\"jsonrpc\":\"2.0\",\"id\":902,\"method\":\"eink.setPolicy\",\"params\":{\"mode\":\"$mode\",\"cold_start\":0,\"activity_edge\":0,\"component_edge\":0,\"transition_edge\":0}}"
# Use a synthetic, non-system app UID with exactly the two permission groups
# held by E-Ink Center.  UID 1000 is deliberately restricted to native HAL
# methods by the broker, so probing as android.uid.system would test the denied
# legacy path instead of the production E-Ink authorization contract.
response="$(printf '%s\n' "$request" | runc exec --user 10123:10123 \
    --additional-gids 2900 --additional-gids 2901 rm-android \
    /system/bin/toybox netcat -q 1 -U /dev/remarkable/control.sock)"
case "$response" in
    *'"result"'*) ;;
    *)
        echo "Control-broker protocol probe failed: $response" >&2
        exit 1
        ;;
esac
grep -Fxq "$mode" /run/remarkable-android-guest/display-mode
grep -Fxq 'activity_generation=0' /run/remarkable-android-guest/display-mode
grep -Fxq 'cold_start=0' /run/remarkable-android-guest/display-mode
grep -Fxq 'component_generation=0' /run/remarkable-android-guest/display-mode
grep -Eq '^transition_generation=[0-9]+$' /run/remarkable-android-guest/display-mode
grep -Eq '^reader_pages=([0-9]|1[0-9]|20)$' /run/remarkable-android-guest/display-mode
[ "$(wc -l < /run/remarkable-android-guest/display-mode | tr -d ' ')" = 6 ]
PROBE

# See the corresponding pre-deployment checks above: these paths are fixed or
# derived from the validated runtime channel.
# shellcheck disable=SC2029
trusted_manifest_after="$(ssh "${ssh_options[@]}" "$host" \
    "sha256sum '$trusted_manifest_remote'" | cut -d' ' -f1)"
# shellcheck disable=SC2029
canonical_overlay_after="$(ssh "${ssh_options[@]}" "$host" \
    "sha256sum '$canonical_overlay_remote'" | cut -d' ' -f1)"
[[ "$trusted_manifest_after" == "$trusted_manifest_before" &&
   "$canonical_overlay_after" == "$canonical_overlay_before" ]] || {
    echo 'Runtime-only hot-patch unexpectedly changed a canonical trusted asset.' >&2
    exit 1
}

# Verify/finish the same interface transaction only after every host and guest
# check above. This restores the original unattended boot failure action.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" "/bin/bash '$interface_bundle/guest-interface-transaction.sh' commit '$interface_bundle'"
trap - EXIT
ssh "${ssh_options[@]}" "$host" /usr/lib/remarkable-android/optimize-host-apps
echo "Android booted with overlay $digest, displayd $displayd_digest, inkd $inkd_digest, sleepd $sleepd_digest, Quill $quill_digest, and broker $broker_digest"
