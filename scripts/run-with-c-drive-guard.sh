#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Run a long host job in its own process group and stop it before the physical
# Windows C: drive crosses the configured free-space floor.
set -euo pipefail

floor_gib="${RM_C_DRIVE_MIN_FREE_GIB:-30}"
poll_seconds="${RM_C_DRIVE_POLL_SECONDS:-10}"
mountpoint="${RM_C_DRIVE_MOUNTPOINT:-/mnt/c}"

[[ "$floor_gib" =~ ^[1-9][0-9]*$ ]] || {
    echo "RM_C_DRIVE_MIN_FREE_GIB must be a positive integer" >&2
    exit 2
}
[[ "$poll_seconds" =~ ^[1-9][0-9]*$ ]] || {
    echo "RM_C_DRIVE_POLL_SECONDS must be a positive integer" >&2
    exit 2
}
[[ -d "$mountpoint" ]] || {
    echo "C-drive mountpoint is unavailable: $mountpoint" >&2
    exit 2
}
(( $# > 0 )) || {
    echo "Usage: $0 COMMAND [ARG ...]" >&2
    exit 2
}

floor_bytes=$((floor_gib * 1024 * 1024 * 1024))
available_bytes() {
    df -B1 --output=avail "$mountpoint" | awk 'NR == 2 { print $1 }'
}

initial_available="$(available_bytes)"
[[ "$initial_available" =~ ^[0-9]+$ ]] || {
    echo "Could not measure physical C-drive free space" >&2
    exit 2
}
if (( initial_available < floor_bytes )); then
    echo "HARD STOP: physical C-drive free space is already below ${floor_gib} GiB" >&2
    exit 75
fi

child_pid=""
stop_child() {
    if [[ -n "$child_pid" ]] && kill -0 "$child_pid" 2>/dev/null; then
        kill -TERM -- "-$child_pid" 2>/dev/null || true
    fi
}
trap stop_child INT TERM HUP

setsid -- "$@" &
child_pid=$!
while kill -0 "$child_pid" 2>/dev/null; do
    current_available="$(available_bytes)"
    if [[ ! "$current_available" =~ ^[0-9]+$ ]]; then
        echo "HARD STOP: lost the physical C-drive free-space measurement" >&2
        stop_child
        wait "$child_pid" 2>/dev/null || true
        exit 75
    fi
    if (( current_available < floor_bytes )); then
        echo "HARD STOP: physical C-drive free space crossed below ${floor_gib} GiB" >&2
        stop_child
        wait "$child_pid" 2>/dev/null || true
        exit 75
    fi
    sleep "$poll_seconds"
done

set +e
wait "$child_pid"
status=$?
set -e
exit "$status"
