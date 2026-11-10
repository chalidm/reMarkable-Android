#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Reports what the device is actually doing when it is meant to be idle.
#
# Standby work is unusually easy to fool yourself about: the panel goes dark,
# the UI stops moving, and nothing tells you the SoC never slept. This prints
# the numbers that distinguish "blanked" from "suspended", and can diff two
# snapshots so a change can be shown to have helped rather than asserted to.
#
#   scripts/standby-report.sh                       # print current state
#   scripts/standby-report.sh --snapshot /tmp/a     # record a baseline
#   ... leave the device alone ...
#   scripts/standby-report.sh --since /tmp/a        # what changed
#
# The delta view is the useful one: suspend count, battery drawn per hour,
# and which wakeup sources fired while nobody was touching it.
set -euo pipefail
umask 077

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/lib/android-ssh.sh
source "$workspace_root/scripts/lib/android-ssh.sh"
mode=print
snapshot_path=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --snapshot) mode=snapshot; snapshot_path="${2:-}"; shift 2 ;;
        --since)    mode=since;    snapshot_path="${2:-}"; shift 2 ;;
        --host)     host="${2:-}"; shift 2 ;;
        *) echo "usage: $0 [--snapshot FILE | --since FILE] [--host HOST]" >&2; exit 2 ;;
    esac
done
[[ "$mode" == print || -n "$snapshot_path" ]] || {
    echo "$mode needs a file path" >&2; exit 2
}
rm_android_validate_host "$host"

# One round trip: everything is collected on the device and emitted as
# key=value so both the human view and the delta view read the same source.
collect() {
    ssh "${ssh_options[@]}" -- "$host" '
set -u
say() { printf "%s=%s\n" "$1" "$2"; }

say wall_seconds "$(date +%s)"
say uptime_seconds "$(cut -d" " -f1 /proc/uptime | cut -d. -f1)"

# The headline: how many times the SoC actually reached suspend. A device
# that has never slept reports 0 here no matter how dark the panel is.
say suspend_success "$(cat /sys/power/suspend_stats/success 2>/dev/null || echo 0)"
say suspend_fail    "$(cat /sys/power/suspend_stats/fail 2>/dev/null || echo 0)"
say suspend_last_failed_dev "$(cat /sys/power/suspend_stats/last_failed_dev 2>/dev/null || echo none)"

# Userspace wake locks block suspend outright. The sleep coordinator named
# lock should be present while Android is interactive and absent only in its
# sleep-ready phase.
say wake_locks "$(tr " " "," < /sys/power/wake_lock 2>/dev/null | tr -d "\n" || echo none)"
say sleep_coordinator_active "$(systemctl is-active rm-android-sleepd 2>/dev/null || echo unavailable)"
say sleep_state_json "$(tr -d "\n" < /run/remarkable-android/sleep-state.json 2>/dev/null || echo unavailable)"

# Kernel VM tunables are included because guest /proc remounts can expose the
# host sysctl tree; runtime-prepare restores the supported watermark value.
say watermark_scale_factor "$(cat /proc/sys/vm/watermark_scale_factor 2>/dev/null || echo -1)"
say swappiness "$(cat /proc/sys/vm/swappiness 2>/dev/null || echo -1)"

for resource in cpu io memory; do
    total=$(awk "/^some/{print \$5}" /proc/pressure/$resource 2>/dev/null | cut -d= -f2)
    say "psi_${resource}_some_total" "${total:-0}"
    total=$(awk "/^full/{print \$5}" /proc/pressure/$resource 2>/dev/null | cut -d= -f2)
    say "psi_${resource}_full_total" "${total:-0}"
done

# Battery. capacity is coarse; the charger/battery currents are what make an
# 8-hour idle test comparable to a 20-minute one.
battery_supply=
for supply in /sys/class/power_supply/*; do
    [[ -r "$supply/type" ]] || continue
    [[ "$(cat "$supply/type")" == Battery ]] || continue
    battery_supply="$supply"
    break
done
say battery_capacity "$(cat "$battery_supply/capacity" 2>/dev/null || echo -1)"
say battery_current_ua "$(cat "$battery_supply/current_now" 2>/dev/null || echo 0)"
say charger_current_ua "$(cat /sys/class/power_supply/max77963-charger/current_now 2>/dev/null || echo 0)"
say charger_voltage_uv "$(cat /sys/class/power_supply/max77963-charger/voltage_now 2>/dev/null || echo 0)"

# Per-source wake accounting: which hardware is waking the device, and how
# often. Deltas here name the culprit after an unexpected resume.
for d in /sys/class/wakeup/*/; do
    name=$(cat "$d/name" 2>/dev/null | tr " /" "__")
    [ -n "$name" ] || continue
    say "wakeup_${name}_active" "$(cat "$d/active_count" 2>/dev/null || echo 0)"
    say "wakeup_${name}_events" "$(cat "$d/event_count" 2>/dev/null || echo 0)"
done

say container_active "$(systemctl is-active rm-android-container 2>/dev/null)"
if [ "$(systemctl is-active rm-android-container 2>/dev/null)" = active ]; then
    # Android-side idle policy. deviceidle STEP tells you whether Doze is
    # actually progressing or parked in its first stage.
    say android_interactive "$(runc exec rm-android /system/bin/sh -c "dumpsys power 2>/dev/null | grep -m1 mWakefulness=" 2>/dev/null | tr -d " " | cut -d= -f2)"
    say doze_deep "$(runc exec rm-android /system/bin/dumpsys deviceidle get deep 2>/dev/null | tr -d "\r\n")"
    say doze_light "$(runc exec rm-android /system/bin/dumpsys deviceidle get light 2>/dev/null | tr -d "\r\n")"
    say doze_enabled "$(runc exec rm-android /system/bin/dumpsys deviceidle enabled 2>/dev/null | tr -d "\r\n")"
    say android_partial_wakelocks "$(runc exec rm-android /system/bin/sh -c "dumpsys power 2>/dev/null | grep -c PARTIAL_WAKE_LOCK" 2>/dev/null | tr -d "\r\n")"
fi
'
}

value() { awk -v key="$2" 'index($0, key "=") == 1 {print substr($0, length(key) + 2); exit}' "$1"; }

# Snapshot files and SSH output are data, never Bash arithmetic expressions.
# Validate every numeric field before entering the delta calculations.
validate_snapshot() {
    local path="$1" key number
    for key in wall_seconds suspend_success suspend_fail \
            psi_cpu_full_total psi_io_full_total psi_memory_full_total; do
        number="$(value "$path" "$key")"
        [[ "$number" =~ ^(0|[1-9][0-9]{0,14})$ ]] || {
            echo "Invalid or missing numeric standby field: $key" >&2
            return 1
        }
    done
}

case "$mode" in
    snapshot)
        # O_EXCL rejects existing regular files, symlinks and special files.
        collect | python3 -c '
import os, shutil, sys
try:
    descriptor = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
except OSError:
    raise SystemExit("Snapshot destination must be a new writable file")
with os.fdopen(descriptor, "wb") as output:
    shutil.copyfileobj(sys.stdin.buffer, output)
' "$snapshot_path"
        echo "snapshot written to $snapshot_path"
        ;;
    print)
        collect
        ;;
    since)
        [[ -r "$snapshot_path" ]] || { echo "cannot read $snapshot_path" >&2; exit 1; }
        now="$(mktemp)"; trap 'rm -f "$now"' EXIT
        collect > "$now"
        validate_snapshot "$snapshot_path"
        validate_snapshot "$now"

        elapsed=$(( $(value "$now" wall_seconds) - $(value "$snapshot_path" wall_seconds) ))
        (( elapsed > 0 )) || { echo "no time has passed" >&2; exit 1; }

        printf 'over %ds (%.2f h)\n' "$elapsed" "$(echo "$elapsed" | awk '{print $1/3600}')"
        # uptime advances while suspended on this kernel, so this is a sanity
        # check on the window rather than a measure of sleep; suspend_success
        # is the honest signal.
        printf '  suspends            %s (fail %s)\n' \
            "$(( $(value "$now" suspend_success) - $(value "$snapshot_path" suspend_success) ))" \
            "$(( $(value "$now" suspend_fail) - $(value "$snapshot_path" suspend_fail) ))"
        printf '  wake locks held     %s\n' "$(value "$now" wake_locks)"
        printf '  sleep coordinator   %s\n' "$(value "$now" sleep_coordinator_active)"
        printf '  sleep state         %s\n' "$(value "$now" sleep_state_json)"
        printf '  battery capacity    %s%% -> %s%%\n' \
            "$(value "$snapshot_path" battery_capacity)" "$(value "$now" battery_capacity)"
        printf '  battery drain       %s uA now\n' "$(value "$now" battery_current_ua)"
        printf '  doze deep/light     %s / %s\n' "$(value "$now" doze_deep)" "$(value "$now" doze_light)"
        printf '  watermark_scale     %s\n' "$(value "$now" watermark_scale_factor)"

        # PSI totals are microseconds of stall; per-hour makes windows of
        # different lengths comparable.
        for resource in cpu io memory; do
            delta=$(( $(value "$now" "psi_${resource}_full_total") \
                    - $(value "$snapshot_path" "psi_${resource}_full_total") ))
            printf '  psi %-7s stalled %s ms (%s ms/h)\n' "$resource" \
                "$(( delta / 1000 ))" "$(( delta * 3600 / 1000 / elapsed ))"
        done

        echo '  wakeup sources that fired:'
        while IFS='=' read -r key after; do
            [[ "$key" =~ ^wakeup_[A-Za-z0-9_.:-]+_active$ ]] || continue
            before=$(value "$snapshot_path" "$key")
            before=${before:-0}
            if [[ "$after" =~ ^(0|[1-9][0-9]{0,14})$ && "$before" =~ ^(0|[1-9][0-9]{0,14})$ ]] && (( after > before )); then
                printf '    %-44s +%s\n' "${key#wakeup_}" "$(( after - before ))"
            fi
        done < <(awk -F= '/^wakeup_.*_active=/{print $1"="$2}' "$now")
        ;;
esac
