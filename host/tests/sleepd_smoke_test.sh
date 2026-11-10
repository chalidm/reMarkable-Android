#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

sleepd="${1:?usage: sleepd_smoke_test.sh /path/to/rm-android-sleepd}"
scratch="$(mktemp -d)"
daemon_pid=
ack_pid=
unlock_pid=
cleanup() {
    [[ -z "$daemon_pid" ]] || kill -TERM "$daemon_pid" 2>/dev/null || true
    [[ -z "$daemon_pid" ]] || wait "$daemon_pid" 2>/dev/null || true
    [[ -z "$ack_pid" ]] || kill -TERM "$ack_pid" 2>/dev/null || true
    [[ -z "$ack_pid" ]] || wait "$ack_pid" 2>/dev/null || true
    [[ -z "$unlock_pid" ]] || kill -TERM "$unlock_pid" 2>/dev/null || true
    [[ -z "$unlock_pid" ]] || wait "$unlock_pid" 2>/dev/null || true
    rm -rf "$scratch"
}
trap cleanup EXIT INT TERM

mkdir -p "$scratch/wakeup/wakeup0" "$scratch/wakeup/wakeup1/device/power"
printf 'android\n' > "$scratch/session"
printf '0\n' > "$scratch/vpdd"
# Nonzero proves that cumulative active_time_ms need only be stable.
printf '123\n' > "$scratch/wakeup/wakeup0/active_time_ms"
printf '1-0048\n' > "$scratch/wakeup/wakeup0/name"
printf 'gpio-hall-sensors\n' > "$scratch/wakeup/wakeup1/name"
# Begin with a deliberately ineffective helper result. sleepd must inspect
# sysfs, retain its lock and retry rather than trusting exit status alone.
printf 'disabled\n' > "$scratch/wakeup/wakeup1/device/power/wakeup"
printf 'IRQ 21 (rtc alarm)\n' > "$scratch/wake_reason"
printf 'guest\n' > "$scratch/wifi-owner"
printf 'keep_wifi_awake_during_sleep=0\n' > "$scratch/display-tuning"
printf '%s\n' "<?xml version='1.0' encoding='utf-8' standalone='yes' ?>" \
    '<map></map>' > "$scratch/eink-tuning.xml"
printf '1\n' > "$scratch/wifi-on"
# Match the Move's stock file: Android must merge its mandatory Hall source
# without requiring a mutable stock-root override.
printf '# stock sleep sources\npowerkey\n' > "$scratch/sleep.wakesrc"
printf 'powerkey gpio-hall-sensors serial0-0 # runtime only\n' \
    > "$scratch/runtime.wakesrc"
touch "$scratch/wake_lock" "$scratch/suspend_event"
mkfifo "$scratch/wake_unlock"
printf 'networkmanager remarkable-android-sleep\n' > "$scratch/active_wake_locks"
printf '0\n' > "$scratch/usb_online"
printf 'schema=1\nacknowledged=kernel-suspend-is-experimental\n' \
    > "$scratch/deep-sleep-enabled"
printf 'Automatic\n' > "$scratch/charger_mode"
mkdir -p "$scratch/proc/4242/fdinfo"
printf 'system_server\n' > "$scratch/proc/4242/comm"
printf 'Name:\tsystem_server\nUid:\t1000\t1000\t1000\t1000\n' \
    > "$scratch/proc/4242/status"
printf 'clockid:\t9\nit_value:\t(60, 0)\n' > "$scratch/proc/4242/fdinfo/7"
export RM_SLEEPD_TEST_DIR="$scratch"
printf '%s\n' \
    '#!/bin/sh' \
    'printf "%s\\n" "$*" >> "$RM_SLEEPD_TEST_DIR/systemctl.log"' \
    'if [ "$1" = is-active ]; then' \
    '    [ -e "$RM_SLEEPD_TEST_DIR/network-manager-active" ]' \
    '    exit $?' \
    'fi' \
    'if [ "$*" = "stop rm-android-displayd.service" ] && [ -e "$RM_SLEEPD_TEST_DIR/fail-stop-once" ]; then' \
    '    rm -f "$RM_SLEEPD_TEST_DIR/fail-stop-once"' \
    '    exit 1' \
    'fi' \
    'exit 0' > "$scratch/systemctl"
chmod 0755 "$scratch/systemctl"
touch "$scratch/network-manager-active"
printf '%s\n' \
    '#!/bin/sh' \
    'printf "%s\\n" "$*" >> "$RM_SLEEPD_TEST_DIR/busctl.log"' \
    'case "$*" in' \
    '    *" Sleep b true")' \
    '        touch "$RM_SLEEPD_TEST_DIR/network-manager-sleeping"' \
    '        ;;' \
    '    *" Sleep b false")' \
    '        printf "networkmanager remarkable-android-sleep\\n" > "$RM_SLEEPD_TEST_DIR/active_wake_locks"' \
    '        [ -e "$RM_SLEEPD_TEST_DIR/network-manager-sleeping" ] || exit 1' \
    '        rm -f "$RM_SLEEPD_TEST_DIR/network-manager-sleeping"' \
    '        ;;' \
    '    *) exit 1 ;;' \
    'esac' \
    'exit 0' > "$scratch/busctl"
chmod 0755 "$scratch/busctl"
printf '%s\n' \
    '#!/bin/sh' \
    'printf "%s\\n" "$*" >> "$RM_SLEEPD_TEST_DIR/runc.log"' \
    'case "$*" in' \
    '    "exec rm-android /system/bin/settings get global wifi_on")' \
    '        cat "$RM_SLEEPD_TEST_DIR/wifi-on"' \
    '        ;;' \
    '    "exec rm-android /system/bin/svc wifi disable")' \
    '        printf "0\\n" > "$RM_SLEEPD_TEST_DIR/wifi-on"' \
    '        ;;' \
    '    "exec rm-android /system/bin/svc wifi enable")' \
    '        printf "1\\n" > "$RM_SLEEPD_TEST_DIR/wifi-on"' \
    '        ;;' \
    '    "exec rm-android /system/bin/input keyevent 224")' \
    '        ;;' \
    '    *) exit 1 ;;' \
    'esac' \
    'exit 0' > "$scratch/runc"
chmod 0755 "$scratch/runc"
printf '%s\n' \
    '#!/bin/sh' \
    'printf "%s\\n" "$*" >> "$RM_SLEEPD_TEST_DIR/wakesrc.log"' \
    'exit 0' > "$scratch/wakesrc"
chmod 0755 "$scratch/wakesrc"

# A FIFO gives the regular-file test harness sysfs-like write semantics. It
# also emulates sysfs named wake-lock release for both the NetworkManager bridge
# and stale-charger repair without teaching production code about a test hook.
(
    while true; do
        value=
        IFS= read -r value < "$scratch/wake_unlock" || true
        if [[ "$value" == networkmanager || "$value" == udev.charger ||
              "$value" == remarkable-android-sleep ]]; then
            remaining=
            for lock in $(< "$scratch/active_wake_locks"); do
                [[ "$lock" == "$value" ]] && continue
                remaining+="${remaining:+ }$lock"
            done
            printf '%s\n' "$remaining" > "$scratch/active_wake_locks"
        fi
    done
) &
unlock_pid=$!
# Exercise the partial-stop recovery path before the normal suspend-ready
# cycle: the coordinator must restore/repaint and then retry, never leave a
# standby frame or a half-stopped bridge set behind.
touch "$scratch/fail-stop-once"

wait_for() {
    local file="$1" pattern="$2"
    for _ in $(seq 1 250); do
        [[ -r "$file" ]] && grep -Fq "$pattern" "$file" && return 0
        sleep 0.02
    done
    echo "timed out waiting for $pattern" >&2
    [[ -r "$file" ]] && cat "$file" >&2
    return 1
}
send_message() {
    python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM); s.sendto(sys.argv[2].encode(),sys.argv[1])' \
        "$scratch/control.sock" "$1"
}

"$sleepd" --socket "$scratch/control.sock" \
    --socket-gid "$(id -g)" --guest-uid "$(id -u)" \
    --wake-lock "$scratch/wake_lock" --wake-unlock "$scratch/wake_unlock" \
    --active-wake-locks "$scratch/active_wake_locks" \
    --session-state "$scratch/session" --enable-file "$scratch/deep-sleep-enabled" \
    --disable-file "$scratch/deep-sleep-disabled" \
    --inhibit-file "$scratch/inhibit" --standby-request "$scratch/standby" \
    --standby-freeze "$scratch/standby-freeze" \
    --status-file "$scratch/status.json" --display-pid "$scratch/display.pid" \
    --wake-history-file "$scratch/wake-history.json" \
    --resume-probe-file "$scratch/resume-probe" \
    --wifi-owner-file "$scratch/wifi-owner" --proc-root "$scratch/proc" \
    --display-tuning-file "$scratch/display-tuning" \
    --eink-tuning-preferences "$scratch/eink-tuning.xml" \
    --wifi-sleep-restore-marker "$scratch/wifi-sleep-restore" \
    --vpdd-timeout "$scratch/vpdd" --wakeup-root "$scratch/wakeup" \
    --panel-wakeup-name 1-0048 --suspend-event "$scratch/suspend_event" \
    --wake-reason "$scratch/wake_reason" --wakesrc "$scratch/wakesrc" \
    --sleep-wakesrc "$scratch/sleep.wakesrc" \
    --runtime-wakesrc "$scratch/runtime.wakesrc" \
    --charger-mode "$scratch/charger_mode" --usb-online "$scratch/usb_online" \
    --systemctl "$scratch/systemctl" --busctl "$scratch/busctl" --runc "$scratch/runc" \
    --marker-device none \
    --heartbeat-timeout-ms 10000 --screen-heartbeat-timeout-ms 10000 \
    --standby-timeout-ms 500 --panel-timeout-ms 1000 \
    --resume-grace-ms 100 --power-wake-grace-ms 500 --command-timeout-ms 500 \
    --wifi-transition-timeout-ms 500 \
    >"$scratch/stdout" 2>"$scratch/stderr" &
daemon_pid=$!

for _ in $(seq 1 100); do
    [[ -S "$scratch/control.sock" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$scratch/stdout" >&2
        cat "$scratch/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$scratch/control.sock" ]]

# Preparation must acknowledge the latch before any completed screen-off
# lease. It must not itself start standby or grant permission to suspend.
if grep -aFq 'Move pre-transition standby base' "$sleepd"; then
    python3 - "$scratch" <<'PY'
import os, socket, sys
root = sys.argv[1]
with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
    s.settimeout(1)
    s.connect(root + '/control.sock.prepare')
    s.send(b'rm-sleep-v1 prepare off')
    assert s.recv(16) == b'frozen'
    assert os.path.exists(root + '/standby-freeze')
    assert not os.path.exists(root + '/standby')
with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
    s.settimeout(1)
    s.connect(root + '/control.sock.prepare')
    s.send(b'rm-sleep-v1 prepare on')
    assert s.recv(16) == b'released'
    assert not os.path.exists(root + '/standby-freeze')
PY
fi

(
    while kill -0 "$daemon_pid" 2>/dev/null; do
        if [[ ! -e "$scratch/hold-standby-ack" && -r "$scratch/standby" ]]; then
            rm -f "$scratch/standby"
        fi
        sleep 0.01
    done
) &
ack_pid=$!

send_message 'rm-sleep-v1 screen off'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"detail":"wake-source-configuration-failed"'
grep -Fq '"wakeLockHeld":true' "$scratch/status.json"
grep -Fq 'required sleep wake source did not enable: gpio-hall-sensors' \
    "$scratch/stderr"
printf 'enabled\n' > "$scratch/wakeup/wakeup1/device/power/wakeup"
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
grep -Fxq 'enable powerkey gpio-hall-sensors' "$scratch/wakesrc.log"
grep -Fq '"wakeLockHeld":false' "$scratch/status.json"
grep -Fq '"networkManagerSleeping":true' "$scratch/status.json"
grep -Fq ' Sleep b true' "$scratch/busctl.log"
grep -Fq 'released NetworkManager wake lock after Sleep(true)' "$scratch/stderr"
grep -Fq '"networkManagerWakeLockBridged":true' "$scratch/status.json"
grep -Fq '"networkManagerWakeLockReleases":1' "$scratch/status.json"
grep -Fq '"panelWakeActiveMs":123' "$scratch/status.json"
grep -Fq '"markerInputSuppressed":true' "$scratch/status.json"
grep -Fq '"inkdStoppedForScreenOff":true' "$scratch/status.json"
[[ "$(grep -c '^stop rm-inkd.service$' "$scratch/systemctl.log")" -ge 2 ]]
[[ "$(grep -c '^stop rm-android-displayd.service$' "$scratch/systemctl.log")" -ge 2 ]]
grep -Fq 'reset-failed rm-android-displayd.service rm-inkd.service' \
    "$scratch/systemctl.log"
grep -Fq 'start rm-android-displayd.service rm-inkd.service' \
    "$scratch/systemctl.log"
grep -Fxq '0' "$scratch/wifi-on"
[[ -f "$scratch/wifi-sleep-restore" ]]
grep -Fq 'exec rm-android /system/bin/svc wifi disable' "$scratch/runc.log"
grep -Fq '"keepWifiAwakeDuringSleep":false' "$scratch/status.json"
grep -Fq '"guestWifiSleepPrepared":true' "$scratch/status.json"
grep -Fq '"guestWifiRestorePending":true' "$scratch/status.json"

send_message 'rm-sleep-v1 blockers 1'
wait_for "$scratch/status.json" '"guestBlockers":1'
grep -Fq '"wakeLockHeld":true' "$scratch/status.json"
grep -Fq '"networkManagerSleeping":false' "$scratch/status.json"
grep -Fxq '0' "$scratch/wifi-on"

# Publish every active name and separate genuinely unaccounted-for owners. A
# future third blocker should be diagnosable from one status snapshot.
printf 'networkmanager remarkable-android-sleep third.party\n' \
    > "$scratch/active_wake_locks"
send_message 'rm-sleep-v1 blockers 1'
wait_for "$scratch/status.json" '"unexpectedWakeLocks":["third.party"]'
grep -Fq '"activeWakeLocks":["networkmanager","remarkable-android-sleep","third.party"]' \
    "$scratch/status.json"
printf 'networkmanager remarkable-android-sleep\n' > "$scratch/active_wake_locks"

# VBUS means the host USB network is both useful and independently holding the
# udev.charger wake lock. Keep NetworkManager awake and preserve that SSH
# lifeline instead of pointlessly trying to suspend through it.
printf '1\n' > "$scratch/usb_online"
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"detail":"usb-connected"'
grep -Fq '"wakeLockHeld":true' "$scratch/status.json"
grep -Fq '"networkManagerSleeping":false' "$scratch/status.json"
printf '0\n' > "$scratch/usb_online"
# Simulate the lost unplug uevent: hardware truth is already offline but the
# udev-scripted name is still active. Sleepd may repair this one known stale
# owner, then must verify its disappearance before releasing its own lock.
printf 'networkmanager udev.charger remarkable-android-sleep\n' \
    > "$scratch/active_wake_locks"
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
grep -Fq '"networkManagerSleeping":true' "$scratch/status.json"
grep -Fq '"staleChargerRepairs":1' "$scratch/status.json"
grep -Fq 'released stale udev.charger wake lock' "$scratch/stderr"

send_message 'rm-sleep-v1 blockers 0'
# The opt-out marker is the only thing that keeps the kernel awake now, and
# it outranks a present acknowledgement file rather than being merged with it.
: > "$scratch/deep-sleep-disabled"
wait_for "$scratch/status.json" '"phase":"standby-awake"'
grep -Fq '"deepSleepEnabled":false' "$scratch/status.json"
grep -Fq '"wakeLockHeld":true' "$scratch/status.json"

# Removing it returns the device to the default, with no acknowledgement
# file involved at all.
rm -f "$scratch/deep-sleep-enabled" "$scratch/deep-sleep-disabled"
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"deepSleepEnabled":true'
send_message 'rm-sleep-v1 screen off'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
kill -s RTMAX "$daemon_pid"
wait_for "$scratch/status.json" '"screen":"unknown"'
grep -Fq '"guestBlockers":null' "$scratch/status.json"
grep -Fq '"wakeLockHeld":true' "$scratch/status.json"
grep -Fq '"backgroundRtcActive":true' "$scratch/status.json"
grep -Fq '"networkManagerSleeping":true' "$scratch/status.json"
wait_for "$scratch/status.json" '"backgroundRtcRetained":1'
grep -Fq 'generation=1' "$scratch/resume-probe"
grep -Fq '"outcome":"pending"' "$scratch/wake-history.json"
grep -Fq '"owner":"system_server","uid":1000,"clockId":9' \
    "$scratch/wake-history.json"

send_message 'rm-sleep-v1 blockers 0'
sleep 0.15
grep -Fq '"screen":"unknown"' "$scratch/status.json"
send_message 'rm-sleep-v1 screen off'
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
wait_for "$scratch/wake-history.json" '"outcome":"resuspended"'
grep -Eq '"screenReplyMs":[0-9]+' "$scratch/wake-history.json"
grep -Eq '"blockerReplyMs":[0-9]+' "$scratch/wake-history.json"
send_message 'rm-sleep-v1 screen on'
wait_for "$scratch/status.json" '"detail":"screen-on"'
wait_for "$scratch/status.json" '"markerInputSuppressed":false'
wait_for "$scratch/charger_mode" 'Automatic'
wait_for "$scratch/wifi-on" '1'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":false'
[[ ! -e "$scratch/wifi-sleep-restore" ]]

# Wi-Fi that was already off before standby stays off after wake. With no
# restore marker, sleepd must never issue an enable command on the user's
# behalf.
printf '0\n' > "$scratch/wifi-on"
enable_count_before="$(grep -c 'svc wifi enable' "$scratch/runc.log" || true)"
send_message 'rm-sleep-v1 screen off'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":true'
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
grep -Fxq '0' "$scratch/wifi-on"
[[ ! -e "$scratch/wifi-sleep-restore" ]]
send_message 'rm-sleep-v1 screen on'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":false'
grep -Fxq '0' "$scratch/wifi-on"
[[ "$(grep -c 'svc wifi enable' "$scratch/runc.log" || true)" == "$enable_count_before" ]]

# The opt-in policy leaves an enabled radio untouched throughout standby.
printf '1\n' > "$scratch/wifi-on"
printf 'keep_wifi_awake_during_sleep=1\n' > "$scratch/display-tuning"
disable_count_before="$(grep -c 'svc wifi disable' "$scratch/runc.log" || true)"
send_message 'rm-sleep-v1 screen off'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"keepWifiAwakeDuringSleep":true'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":true'
wait_for "$scratch/status.json" '"phase":"sleep-ready"'
grep -Fxq '1' "$scratch/wifi-on"
[[ ! -e "$scratch/wifi-sleep-restore" ]]
[[ "$(grep -c 'svc wifi disable' "$scratch/runc.log" || true)" == "$disable_count_before" ]]
send_message 'rm-sleep-v1 screen on'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":false'
printf 'keep_wifi_awake_during_sleep=0\n' > "$scratch/display-tuning"

# Legacy development data can retain E-Ink Center under android.uid.system,
# which the hardened host broker intentionally rejects. If the modern host
# field has never been published, honor only this exact private app preference.
printf 'finger_feedback_enabled=1\n' > "$scratch/display-tuning"
printf '%s\n' "<?xml version='1.0' encoding='utf-8' standalone='yes' ?>" \
    '<map><boolean name="keepWifiAwakeDuringSleep" value="true" /></map>' \
    > "$scratch/eink-tuning.xml"
disable_count_before="$(grep -c 'svc wifi disable' "$scratch/runc.log" || true)"
send_message 'rm-sleep-v1 screen off'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"keepWifiAwakeDuringSleep":true'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":true'
grep -Fxq '1' "$scratch/wifi-on"
[[ "$(grep -c 'svc wifi disable' "$scratch/runc.log" || true)" == "$disable_count_before" ]]
send_message 'rm-sleep-v1 screen on'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":false'
printf '<map></map>\n' > "$scratch/eink-tuning.xml"
printf 'keep_wifi_awake_during_sleep=0\n' > "$scratch/display-tuning"

# Screen-off owns this policy even when a native guest blocker prevents kernel
# suspend. The tablet is still in visible standby, so leaving the radio up here
# would recreate the real high-drain failure this setting is meant to avoid.
printf '1\n' > "$scratch/wifi-on"
send_message 'rm-sleep-v1 blockers 1'
send_message 'rm-sleep-v1 screen off'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":true'
wait_for "$scratch/status.json" '"guestBlockers":1'
grep -Fxq '0' "$scratch/wifi-on"
[[ -f "$scratch/wifi-sleep-restore" ]]
send_message 'rm-sleep-v1 screen on'
wait_for "$scratch/status.json" '"guestWifiSleepPrepared":false'
wait_for "$scratch/wifi-on" '1'
[[ ! -e "$scratch/wifi-sleep-restore" ]]
send_message 'rm-sleep-v1 blockers 0'

# If the shared Hall wake source fires but the evdev device cannot be sampled,
# preserve the fail-safe legacy behavior: wake Android rather than leave a
# user staring at a sleeping panel. Real hardware takes the precise switch-
# comparison path instead.
printf 'gpio-hall-sensors\n' > "$scratch/wake_reason"
kill -s RTMAX "$daemon_pid"
wait_for "$scratch/status.json" '"lastWakeReason":"gpio-hall-sensors"'
wait_for "$scratch/status.json" '"screen":"on"'
send_message 'rm-sleep-v1 blockers 0'
wait_for "$scratch/status.json" '"guestBlockers":0'

# A physical host wake edge wins immediately over both the current off lease
# and an off message that was already in flight from the cancelled Android
# transition. Keep quiescence inhibited here so this isolates lease ordering
# from the panel simulator.
touch "$scratch/inhibit"
send_message 'rm-sleep-v1 screen off'
wait_for "$scratch/status.json" '"detail":"inhibited"'
send_message 'rm-sleep-v1 wake'
send_message 'rm-sleep-v1 screen off'
wait_for "$scratch/status.json" '"detail":"screen-on"'
grep -Fq '"screen":"on"' "$scratch/status.json"
rm -f "$scratch/inhibit"
send_message 'rm-sleep-v1 screen on'

# Move's longer CPU/staging standby paint can overlap a short-lived native
# suspend blocker. The blocker must keep kernel suspend locked, but it must not
# cancel and replay a visible standby transaction while the screen remains
# off. Paper Pro deliberately retains its established stricter behavior.
if strings "$sleepd" |
        grep -Fq 'Move standby paint retained across temporary SystemSuspend blocker'; then
    touch "$scratch/hold-standby-ack"
    send_message 'rm-sleep-v1 screen off'
    send_message 'rm-sleep-v1 blockers 0'
    wait_for "$scratch/standby" 'show'
    send_message 'rm-sleep-v1 blockers 1'
    sleep 0.15
    grep -Fxq 'show' "$scratch/standby"
    grep -Fq 'Move standby paint retained across temporary SystemSuspend blocker' \
        "$scratch/stderr"
    rm -f "$scratch/hold-standby-ack"
    send_message 'rm-sleep-v1 screen on'
    wait_for "$scratch/status.json" '"detail":"screen-on"'
    send_message 'rm-sleep-v1 blockers 0'
fi

kill -TERM "$daemon_pid"
wait "$daemon_pid"
daemon_pid=
grep -Fq remarkable-android-sleep "$scratch/wake_lock"
echo 'sleepd smoke test passed'
