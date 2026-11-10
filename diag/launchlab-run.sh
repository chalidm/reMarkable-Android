#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Runs one LaunchLab scenario on the device and produces a merged timeline of
# guest rendering steps (logcat) and host panel activity (displayd journal),
# so every swap/waveform can be attributed to the exact rendering action that
# caused it.
#
# Usage: diag/launchlab-run.sh <name> [--cold] [--wait <s>] [am extras...]
#   diag/launchlab-run.sh launch --cold --wait 25 --es scenario launch
#   diag/launchlab-run.sh same --wait 12 --es scenario invalidate_same
set -euo pipefail
umask 077

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/lib/android-ssh.sh
source "$workspace_root/scripts/lib/android-ssh.sh"
device="${LAB_DEVICE:-$host}"
rm_android_validate_host "$device"
name="${1:-}"; [[ $# -gt 0 ]] && shift
[[ "$name" =~ ^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$ ]] || {
    echo 'A simple capture name is required (letters, digits, dot, dash or underscore).' >&2
    exit 2
}
cold=0
wait_s=20
while [[ $# -gt 0 ]]; do
    case "$1" in
        --cold) cold=1; shift ;;
        --wait) wait_s="$2"; shift 2 ;;
        *) break ;;
    esac
done
if [[ ! "$wait_s" =~ ^[0-9]{1,3}$ ]] || (( 10#$wait_s < 1 || 10#$wait_s > 600 )); then
    echo 'Capture wait must be between 1 and 600 seconds.' >&2
    exit 2
fi

mkdir -p build/launchlab
out_dir="$(mktemp -d "build/launchlab/$(date +%m%d-%H%M%S)-$name.XXXXXX")"
remote() { ssh "${ssh_options[@]}" -- "$device" "$@"; }

# The device standbys after a few idle minutes and a standby wake once wedged
# the panel rails; always wake before measuring.
remote "runc exec rm-android /system/bin/input keyevent KEYCODE_WAKEUP" || true
sleep 2
if [[ "$cold" == 1 ]]; then
    remote "runc exec rm-android /system/bin/am force-stop com.remarkable.launchlab; runc exec rm-android /system/bin/input keyevent KEYCODE_HOME"
    sleep 3
fi
start_epoch="$(remote date +%s)"
[[ "$start_epoch" =~ ^[0-9]{1,12}$ ]] || {
    echo 'Device returned an invalid capture timestamp.' >&2
    exit 1
}
launch_arguments="$(python3 -c 'import shlex, sys; print(shlex.join(sys.argv[1:]))' "$@")"
remote "runc exec rm-android /system/bin/am start -n com.remarkable.launchlab/.MainActivity $launch_arguments" >/dev/null
sleep "$wait_s"
remote "journalctl -u rm-android-displayd --since \"@$start_epoch\" --no-pager -o short-unix" > "$out_dir/journal.log"
remote "runc exec rm-android /system/bin/logcat -d -v epoch -s LaunchLab:I" | \
    awk -v start="$start_epoch" '$1 ~ /^[0-9]+\.[0-9]+$/ && $1 >= start' > "$out_dir/logcat.log"

python3 - "$out_dir" <<'PYEOF'
import re
import sys

out_dir = sys.argv[1]
events = []
with open(f"{out_dir}/journal.log") as journal:
    for line in journal:
        match = re.match(r"(\d+\.\d+)\s+\S+\s+rm-android-displayd\[\d+\]:\s+(.*)", line)
        if not match:
            continue
        text = match.group(2)
        if not re.search(r"swap:|strip-drive|waveform|full refresh|audit|refresh", text):
            continue
        events.append((float(match.group(1)), "HOST ", text.strip()))
with open(f"{out_dir}/logcat.log") as logcat:
    for line in logcat:
        match = re.match(r"\s*(\d+\.\d+)\s+\d+\s+\d+\s+I\s+LaunchLab:\s+(.*)", line)
        if not match:
            continue
        events.append((float(match.group(1)), "GUEST", match.group(2).strip()))
events.sort(key=lambda event: event[0])
base = events[0][0] if events else 0.0
with open(f"{out_dir}/timeline.log", "w") as timeline:
    for stamp, source, text in events:
        timeline.write(f"{stamp - base:9.3f} {source} {text}\n")
print(f"{out_dir}/timeline.log ({len(events)} events)")
PYEOF
