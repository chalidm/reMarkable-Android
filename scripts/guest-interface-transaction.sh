#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Runs on the tablet. Only runtime units/mounts change; the stock root stays RO.
set -Eeuo pipefail
umask 077
action=${1:-}
bundle=${2:-}
case "$action" in prepare|apply|verify|commit|rollback|restore) ;;
    *) echo 'Usage: guest-interface-transaction.sh prepare|apply|verify|commit|rollback|restore BUNDLE' >&2; exit 2 ;;
esac
[[ $# == 2 && $(id -u) == 0 ]] || exit 2
case "$bundle" in /home/root/.local/share/remarkable-android/interface-hotpatch/*) ;; *) exit 2 ;; esac
name=${bundle##*/}
[[ "$name" =~ ^(chiappa|ferrari)-[0-9]{8}T[0-9]{6}-[a-f0-9]{12}$ &&
   $(readlink -f "$bundle") == "$bundle" &&
   $(stat -c %u:%a "$bundle") == 0:700 ]] || {
    echo 'Unsafe interface transaction directory' >&2; exit 2;
}
exec 9>/run/rm-android-interface-hotpatch.lock
flock -n 9 || { echo 'Another interface transaction is active' >&2; exit 1; }
run_dir=/run/remarkable-android-interfaces/$name
timer=rm-android-interfaces-${name}
tools_target=/usr/lib/remarkable-android
units=(rm-android-usbd rm-android-btd rm-android-usb-ffs rm-android-ui-ready)
active=/run/rm-android-interface-hotpatch.active
boot_guard=/run/systemd/system/rm-android-boot-success.service.d/95-interface-hotpatch.conf
copy_file() {
    # Stock has BusyBox cp/chmod, but no install(1).
    local mode=$1 source=$2 destination=$3
    cp -f "$source" "$destination"
    chmod "$mode" "$destination"
}

verify_bundle() {
    [[ -f "$bundle/SHA256SUMS" && ! -L "$bundle/SHA256SUMS" ]]
    # The caller checks this manifest against its locally computed digest
    # before executing this script. Reject path traversal in subsequent reads.
    awk 'NF != 2 || $1 !~ /^[a-f0-9]+$/ || length($1) != 64 ||
         $2 !~ /^[a-zA-Z0-9_.-]+$/ { bad=1 } END { exit bad }' "$bundle/SHA256SUMS"
    # Stock ships BusyBox sha256sum: validate syntax above, then verify every
    # digest using the portable -c interface (GNU --strict is unavailable).
    (cd "$bundle"; sha256sum -cw SHA256SUMS >/dev/null)
    local target
    target=$(sed -n 's/^RM_DEVICE_FAMILY=//p' /etc/remarkable-android/device.env | tr -d "\"'")
    [[ $(<"$bundle/target") == "$target" && "$name" == "$target-"* ]]
    case "$target" in
        chiappa) grep -aq imx93 /proc/device-tree/compatible ;;
        ferrari) grep -aq imx8mm /proc/device-tree/compatible ;;
        *) return 1 ;;
    esac
}
restore_path() {
    local path=$1 key=$2
    if [[ -e "$path" || -L "$path" ]]; then
        if [[ ! -e "$bundle/failed/$key" && ! -L "$bundle/failed/$key" ]]; then
            mv "$path" "$bundle/failed/$key"
        else
            # On a retried recovery keep the first failed candidate intact.
            mv "$path" "$bundle/failed/$key.retry-$(date +%s%N)"
        fi
    fi
    if [[ -e "$bundle/before/$key" || -L "$bundle/before/$key" ]]; then
        cp -a "$bundle/before/$key" "$path"
    fi
}
restore_boot_guard() {
    if [[ -f "$bundle/before/boot-guard" ]]; then
        cp -a "$bundle/before/boot-guard" "$boot_guard"
    else
        # This transaction owns only this one drop-in, not any other guard.
        rm -f "$boot_guard"
    fi
    systemctl daemon-reload
}
fail_apply() {
    local result=$1
    trap - ERR
    rollback || true
    exit "$result"
}
rollback() {
    [[ -f "$bundle/prepared" && ! -e "$bundle/rolled-back" ]] || return 0
    [[ ! -e "$bundle/committed" || "$action" == restore ]] || return 0
    [[ -f "$active" && $(<"$active") == "$bundle" ]] || {
        echo 'Not rolling back a different active transaction' >&2; return 1;
    }
    systemctl stop "$timer.timer" 2>/dev/null || true
    if [[ -e "$bundle/applying" ]]; then
        systemctl stop rm-android-sleepd rm-inkd rm-android-container
        systemctl stop rm-android-usbd rm-android-btd
        mkdir -p "$bundle/failed"
        if [[ -r "$tools_target/.interface-hotpatch" ]] &&
                [[ $(<"$tools_target/.interface-hotpatch") == "$name" ]]; then
            umount "$tools_target"
        elif [[ -e "$bundle/tools-mounted" ]]; then
            echo 'Refusing to unmount an unrecognized host-tools layer' >&2; return 1
        fi
        for unit in "${units[@]}"; do
            restore_path "/run/systemd/system/$unit.service" "$unit.service"
            restore_path "/run/systemd/system/$unit.service.d" "$unit.service.d"
        done
        restore_path /run/tmpfiles.d/remarkable-android.conf remarkable-android.conf
        systemctl daemon-reload
        systemctl reset-failed rm-android-container "${units[@]}" 2>/dev/null || true
        systemctl start rm-android-usbd rm-android-btd
        if [[ -f "$bundle/container-was-active" ]]; then
            systemctl start rm-android-container
        fi
        # Do not restore a reboot-on-failure action until the previous Android
        # session has actually recovered. A failed recovery stays SSH-reachable.
        for _ in {1..24}; do
            if [[ $(runc exec rm-android getprop sys.boot_completed </dev/null 2>/dev/null) == 1 &&
                    -f /run/remarkable-android/ui-ready ]]; then
                restore_boot_guard
                break
            fi
            sleep 5
        done
    fi
    touch "$bundle/rolled-back"
    echo "Restored previous interface deployment; backup retained at $bundle"
}
case "$action" in
prepare)
    verify_bundle
    [[ ! -e "$bundle/prepared" ]] || { echo 'Transaction already prepared' >&2; exit 1; }
    if [[ -r "$active" ]]; then
        previous=$(<"$active")
        [[ -f "$previous/committed" || -f "$previous/rolled-back" ]] || {
            echo 'Resolve the previous interface transaction first' >&2; exit 1;
        }
    fi
    mkdir -p "$bundle/before"
    [[ ! -f "$boot_guard" ]] || cp -a "$boot_guard" "$bundle/before/boot-guard"
    for unit in "${units[@]}"; do
        for suffix in service service.d; do
            path=/run/systemd/system/$unit.$suffix
            [[ ! -e "$path" && ! -L "$path" ]] || cp -a "$path" "$bundle/before/$unit.$suffix"
        done
        systemctl cat "$unit" > "$bundle/before/$unit.effective.txt"
    done
    if [[ -e /run/tmpfiles.d/remarkable-android.conf ]]; then
        cp -a /run/tmpfiles.d/remarkable-android.conf "$bundle/before/remarkable-android.conf"
    fi
    # Preserve every unrelated helper, including this tablet's existing
    # runtime-assets manifest and recovery tooling. Only listed files differ.
    cp -a "$tools_target" "$bundle/tools"
    for file in check-host-app-auth check-guest-interfaces device-smoke-test optimize-host-apps ack-android-ui; do
        copy_file 0755 "$bundle/$file" "$bundle/tools/$file"
    done
    copy_file 0644 "$bundle/host-app-auth.tsv" "$bundle/tools/host-app-auth.tsv"
    printf '%s\n' "$name" > "$bundle/tools/.interface-hotpatch"
    chmod 0755 "$bundle/tools"
    systemctl -q is-active rm-android-container && touch "$bundle/container-was-active"
    touch "$bundle/prepared"
    printf '%s\n' "$bundle" > "$active"
    if ! systemd-run --unit="$timer" --on-active=15m --timer-property=AccuracySec=1s \
            /bin/bash "$bundle/guest-interface-transaction.sh" rollback "$bundle"; then
        touch "$bundle/rolled-back"
        exit 1
    fi
    ;;
apply)
    verify_bundle
    [[ -f "$bundle/prepared" && ! -e "$bundle/applying" && $(<"$active") == "$bundle" ]]
    if systemctl -q is-active rm-android-container; then
        echo 'Stop Android before changing its interface providers' >&2; exit 1
    fi
    touch "$bundle/applying"
    trap 'fail_apply "$?"' ERR
    mkdir -p "${boot_guard%/*}"
    printf '[Unit]\nFailureAction=none\n' > "$boot_guard"
    chmod 0644 "$boot_guard"
    systemctl stop rm-android-usbd rm-android-btd
    mkdir -p "$run_dir" /run/tmpfiles.d /run/systemd/system "$bundle/quarantined"
    for daemon in rm-android-usbd rm-android-btd; do
        copy_file 0755 "$bundle/$daemon" "$run_dir/$daemon"
        cmp "$bundle/$daemon" "$run_dir/$daemon"
    done
    chmod 0755 /run/remarkable-android-interfaces "$run_dir"
    mount --bind "$bundle/tools" "$tools_target"
    touch "$bundle/tools-mounted"
    mount -o remount,bind,ro "$tools_target"
    for unit in "${units[@]}"; do
        if [[ -e /run/systemd/system/$unit.service.d ]]; then
            mv "/run/systemd/system/$unit.service.d" "$bundle/quarantined/$unit.service.d"
        fi
        sed "s|@INTERFACE_BIN@|$run_dir|g" "$bundle/$unit.service" > "/run/systemd/system/$unit.service"
        chmod 0644 "/run/systemd/system/$unit.service"
    done
    copy_file 0644 "$bundle/remarkable-android.conf" /run/tmpfiles.d/remarkable-android.conf
    systemd-tmpfiles --create --prefix=/run/remarkable-android-guest \
        /run/tmpfiles.d/remarkable-android.conf
    systemctl daemon-reload
    systemctl show rm-android-ui-ready -p ExecStart |
        grep -F "$tools_target/ack-android-ui" >/dev/null
    systemctl restart rm-android-usb-ffs
    systemctl start rm-android-usbd rm-android-btd
    for unit in rm-android-usbd rm-android-btd; do
        pid=$(systemctl show "$unit" -p MainPID --value)
        [[ "$pid" =~ ^[1-9][0-9]*$ ]]
        cmp "$bundle/$unit" "/proc/$pid/exe"
        systemctl show "$unit" -p ExecStart | grep -Fq "$run_dir/$unit"
    done
    "$tools_target/check-guest-interfaces" --host-only
    touch "$bundle/applied"
    trap - ERR
    ;;
verify|commit)
    [[ -f "$bundle/applied" && ! -f "$bundle/rolled-back" && $(<"$active") == "$bundle" ]]
    verify_bundle
    "$tools_target/check-guest-interfaces"
    "$tools_target/check-host-app-auth"
    boot_count=$(runc exec rm-android settings get global boot_count </dev/null)
    provision_boot=$(runc exec rm-android settings get global remarkable_eink_resident_trim_boot </dev/null)
    [[ "$boot_count" =~ ^[0-9]+$ && "$provision_boot" == "$boot_count" ]] || {
        echo 'Provisioner did not complete this Android boot' >&2; exit 1;
    }
    systemctl show rm-android-ui-ready -p ExecStart |
        grep -F "$tools_target/ack-android-ui" >/dev/null
    for helper in check-host-app-auth check-guest-interfaces device-smoke-test optimize-host-apps ack-android-ui host-app-auth.tsv; do
        cmp "$bundle/$helper" "$tools_target/$helper"
    done
    for daemon in rm-android-usbd rm-android-btd; do
        pid=$(systemctl show "$daemon" -p MainPID --value)
        [[ "$pid" =~ ^[1-9][0-9]*$ ]]
        cmp "$bundle/$daemon" "/proc/$pid/exe"
    done
    if [[ "$action" == commit ]]; then
        [[ $(runc exec rm-android getprop sys.boot_completed </dev/null) == 1 &&
            -f /run/remarkable-android/ui-ready ]]
        restore_boot_guard
        touch "$bundle/committed"
        systemctl stop "$timer.timer"
        echo "Interface transaction committed; backup retained at $bundle"
    fi
    ;;
rollback|restore) rollback ;;
esac
