#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

# Prove that a built host payload belongs to exactly the stock base selected by
# RM_TARGET and RM_STOCK_BASE. The kernel, the panel-library shim and the
# stock-release overlays are built once per base; a payload assembled from
# another base's outputs would pass every generic check and then fail on the
# tablet, so the binding is verified here for both tablets.

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
payload="$workspace_root/$RM_ANDROID_PAYLOAD_DIR/remarkable-android-host-payload.tar"
kernel_output="$workspace_root/$RM_KERNEL_ARTIFACT_DIR"
target_output="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"

fail() {
    echo "INVALID  $1" >&2
    exit 1
}
[[ -f "$payload" ]] || fail "missing host payload for stock $RM_STOCK_BASE_OS: $payload"
listing="$(tar -tf "$payload")"
member() {
    tar -xOf "$payload" "./$1"
}
has_member() {
    grep -Fxq "./$1" <<< "$listing"
}
# Count matches instead of stopping at the first one: a reader that exits early
# closes the pipe on tar, and under pipefail that reads as a missing marker.
member_has() {
    local count
    count="$(member "$1" | grep -aFc -- "$2" || true)"
    [[ "$count" =~ ^[0-9]+$ ]] && ((count > 0))
}
member_has_line() {
    local count
    count="$(member "$1" | grep -Fxc -- "$2" || true)"
    [[ "$count" =~ ^[0-9]+$ ]] && ((count > 0))
}

# Kernel: the payload boots this base's Android kernel and nothing else.
[[ "$(member usr/lib/remarkable-android/kernel-release)" == "$RM_ANDROID_KERNEL_RELEASE" ]] ||
    fail "payload kernel release is not the stock $RM_STOCK_BASE_OS Android kernel"
mapfile -t module_releases < <(sed -n 's|^\./usr/lib/modules/\([^/]*\)/$|\1|p' <<< "$listing")
[[ "${#module_releases[@]}" == 1 && "${module_releases[0]}" == "$RM_ANDROID_KERNEL_RELEASE" ]] ||
    fail "payload module tree does not match $RM_ANDROID_KERNEL_RELEASE"
member "$RM_KERNEL_BOOT_PATH" | cmp -s "$kernel_output/$RM_KERNEL_FIT_OUTPUT" - ||
    fail "payload boot image differs from the stock $RM_STOCK_BASE_OS kernel build"
grep -Fxq "CONFIG_LOCALVERSION=\"+${RM_ANDROID_KERNEL_RELEASE#*+}\"" "$kernel_output/kernel.config" ||
    fail "kernel configuration was not built from the stock $RM_STOCK_BASE_OS source"
grep -Fxq 'CONFIG_MODULE_SIG_ALL=y' "$kernel_output/kernel.config" ||
    fail "kernel modules are not signed during the build"
# The stock bootloader selects a boot configuration by name for the board
# revision it runs on. Every name this stock release uses must be offered.
mapfile -t offered_configurations < <(
    "$workspace_root/scripts/fit-configurations.py" "$kernel_output/$RM_KERNEL_FIT_OUTPUT")
IFS=, read -r -a stock_configurations <<< "$RM_STOCK_FIT_CONFIGURATIONS"
((${#stock_configurations[@]})) ||
    fail "stock $RM_STOCK_BASE_OS does not record its boot configurations"
for stock_configuration in "${stock_configurations[@]}"; do
    grep -Fxq -- "$stock_configuration" < <(printf '%s\n' "${offered_configurations[@]}") ||
        fail "Android boot image lacks the stock $RM_STOCK_BASE_OS boot configuration $stock_configuration"
done
source_archive="$workspace_root/$RM_KERNEL_SOURCE_ARCHIVE"
expected_archive="$(awk -v path="$RM_KERNEL_SOURCE_ARCHIVE" '$2 == path { print $1 }' \
    "$workspace_root/manifests/downloads.sha256")"
[[ "$expected_archive" =~ ^[0-9a-f]{64}$ && -f "$source_archive" &&
   "$(sha256sum "$source_archive" | cut -d' ' -f1)" == "$expected_archive" ]] ||
    fail "kernel source archive for stock $RM_STOCK_BASE_OS is missing or unpinned"

# Panel library: the shim is linked against, and laid out for, this base's
# checksum-pinned vendor library.
vendor_library="$workspace_root/$RM_DEVICE_SNAPSHOT_DIR/$RM_QUILL_LIBRARY_PATH"
[[ -f "$vendor_library" &&
   "$(sha256sum "$vendor_library" | cut -d' ' -f1)" == "$RM_STOCK_QUILL_SHA256" ]] ||
    fail "panel-library snapshot does not match the stock $RM_STOCK_BASE_OS pin"
layout_marker="quill-acep2-pmode-layout invoker=$RM_QUILL_PMODE_INVOKER_OFFSET timer=$RM_QUILL_PMODE_TIMER_OFFSET"
member usr/lib/libquill.so | cmp -s "$target_output/usr/lib/libquill.so" - ||
    fail "payload libquill.so differs from the stock $RM_STOCK_BASE_OS host build"
if [[ "$(member usr/lib/libquill.so | grep -ac 'quill-acep2-pmode-layout invoker=' || true)" != 1 ]] ||
        ! member_has usr/lib/libquill.so "$layout_marker"; then
    fail "payload libquill.so was not built for the stock $RM_STOCK_BASE_OS panel-library layout"
fi
snapshot_release="$(sed -n 's/^IMG_VERSION="\(.*\)"$/\1/p' \
    "$workspace_root/$RM_DEVICE_SNAPSHOT_DIR/rootfs/etc/os-release")"
[[ "$snapshot_release" == "$RM_STOCK_BASE_OS" ]] ||
    fail "device snapshot describes stock $snapshot_release, not $RM_STOCK_BASE_OS"
grep -Fq "Linux version $RM_STOCK_KERNEL_RELEASE " \
    "$workspace_root/$RM_DEVICE_SNAPSHOT_DIR/rootfs/proc/version" ||
    fail "device snapshot kernel banner does not match $RM_STOCK_KERNEL_RELEASE"

# Stock-release overlays: every file of an overlay is present, byte-identical,
# exactly when the base selects it, and absent otherwise.
overlay_root="$workspace_root/packaging/stock-overlays/cgroup-unified"
mapfile -t overlay_files < <(cd "$overlay_root" && find . -type f -printf '%P\n' | LC_ALL=C sort)
((${#overlay_files[@]})) || fail "the unified-cgroup overlay is empty"
delegation=usr/lib/systemd/system/rm-android-container.service.d/10-delegated-cgroup.conf
case "$RM_STOCK_CGROUP_HIERARCHY" in
    unified)
        for overlay_file in "${overlay_files[@]}"; do
            has_member "$overlay_file" ||
                fail "unified-cgroup payload lacks the overlay file $overlay_file"
            member "$overlay_file" | cmp -s "$overlay_root/$overlay_file" - ||
                fail "payload overlay file differs from its authored source: $overlay_file"
        done
        for directive in 'Delegate=yes' 'DelegateSubgroup=supervisor' 'CPUWeight=50'; do
            member_has_line "$delegation" "$directive" ||
                fail "delegation drop-in lacks $directive"
        done
        ;;
    hybrid)
        for overlay_file in "${overlay_files[@]}"; do
            if has_member "$overlay_file"; then
                fail "hybrid-cgroup payload must not carry the unified overlay file $overlay_file"
            fi
        done
        ;;
    *) fail "stock base $RM_STOCK_BASE_OS does not declare its cgroup hierarchy" ;;
esac
# On the unified layout a nice value no longer sets a service's priority over
# other services, so every unit that asks for priority through Nice= must have
# the equivalent CPUWeight= drop-in in the overlay (docs/PERFORMANCE.md).
declare -A nice_load=([-1]=1277 [-2]=1586 [-3]=1991 [-4]=2501 [-5]=3121 [-6]=3906 [-7]=4904
                      [-8]=6100 [-9]=7620 [-10]=9548 [-11]=11916 [-12]=14949 [-13]=18705
                      [-14]=23254 [-15]=29154 [-16]=36291 [-17]=46273 [-18]=56483 [-19]=71755
                      [-20]=88761)
while IFS=: read -r unit_path nice_line; do
    unit="$(basename "$unit_path")"
    nice="${nice_line#Nice=}"
    [[ "$nice" =~ ^-[0-9]+$ ]] || continue
    load="${nice_load[$nice]:-}"
    [[ -n "$load" ]] || fail "$unit uses an unsupported Nice=$nice"
    expected_weight=$(((load * 100 + 512) / 1024))
    weight_file="$overlay_root/usr/lib/systemd/system/$unit.d/10-cpu-weight.conf"
    if [[ ! -f "$weight_file" ]] || ! grep -Fxq "CPUWeight=$expected_weight" "$weight_file"; then
        fail "$unit asks for Nice=$nice but the unified overlay lacks CPUWeight=$expected_weight for it"
    fi
done < <(grep -H '^Nice=-' "$workspace_root"/packaging/rootfs/usr/lib/systemd/system/*.service || true)

# The runtime itself decides by the live host layout, so every payload carries
# both code paths regardless of the base it was built for.
runtime_prepare="$(member usr/lib/remarkable-android/runtime-prepare)"
# shellcheck disable=SC2016
for marker in 'host_cgroups_unified()' '[[ -f /sys/fs/cgroup/cgroup.controllers ]]' \
        'unified_container_cgroup="$unified_service_cgroup/rm-android"' \
        'for controller in memory cpuset cpu pids freezer; do'; do
    grep -Fq -- "$marker" <<< "$runtime_prepare" ||
        fail "runtime-prepare lacks a host cgroup layout path: $marker"
done
oci_policy="$(member usr/lib/remarkable-android/oci-device-policy)"
for marker in 'cgroup_layout=unified' 'cgroup_layout=legacy' \
        '/system.slice/rm-android-container.service/rm-android' \
        '"reservation": [0-9]+,$/d'; do
    grep -Fq -- "$marker" <<< "$oci_policy" ||
        fail "oci-device-policy lacks a host cgroup layout path: $marker"
done
for marker in '/sys/fs/cgroup/system.slice/rm-android-container.service/rm-android' \
        '/cgroup.events' '/freezer.state'; do
    member_has usr/sbin/rm-android-sessiond "$marker" ||
        fail "rm-android-sessiond cannot confirm a freeze on every host cgroup layout: $marker"
done
if member_has usr/lib/remarkable-android/oci/config.json '"cgroupsPath"'; then
    fail "the packaged OCI template must stay layout-neutral; the path is rendered on the tablet"
fi
# Android's init creates a process group for each service in the v2 cgroup tree.
# On a unified host that tree is the mount the template declares read-only, so
# the policy has to render it writable and confine it with a cgroup namespace;
# a payload without both cannot start a single Android service there.
for marker in "/^        \"ro\"\$/d" "{ \"type\": \"cgroup\" }," \
        'could not render the writable namespaced cgroup mount'; do
    grep -Fq -- "$marker" <<< "$oci_policy" ||
        fail "oci-device-policy cannot give Android a writable, confined cgroup tree on a unified host: $marker"
done
# The writable tree is only acceptable behind a delegation boundary, which the
# start-up script must establish and insist on.
for marker in 'mount -o remount,nsdelegate /sys/fs/cgroup' \
        'refusing to hand Android a writable cgroup tree'; do
    grep -Fq -- "$marker" <<< "$runtime_prepare" ||
        fail "runtime-prepare does not make the cgroup hierarchy a delegation boundary: $marker"
done
oci_template="$(member usr/lib/remarkable-android/oci/config.json)"
[[ "$(grep -Fxc '      "destination": "/sys/fs/cgroup",' <<< "$oci_template" || true)" == 1 &&
   "$(grep -Fxc '    "namespaces": [' <<< "$oci_template" || true)" == 1 ]] ||
    fail "the packaged OCI template lacks the cgroup mount or namespace list the policy rewrites"
if grep -Fq '{ "type": "cgroup" }' <<< "$oci_template"; then
    fail "the packaged OCI template must stay layout-neutral; the cgroup namespace is rendered on the tablet"
fi

# The menu patch installed for the stock session is the one this base selects.
member usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd |
    cmp -s "$workspace_root/$RM_STOCK_MENU_PATCH" - ||
    fail "payload sidebar menu patch is not the stock $RM_STOCK_BASE_OS patch"

echo "OK       host payload is bound to stock $RM_STOCK_BASE_OS ($RM_DEVICE_FAMILY, $RM_STOCK_CGROUP_HIERARCHY cgroups, kernel $RM_ANDROID_KERNEL_RELEASE)"
