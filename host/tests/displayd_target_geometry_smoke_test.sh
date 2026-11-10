#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -Eeuo pipefail

displayd="${1:?display daemon path is required}"
client="${2:?frame demo path is required}"
expected_width="${3:?target width is required}"
expected_height="${4:?target height is required}"

test_root="$(mktemp -d /tmp/rm-displayd-geometry.XXXXXX)"
socket="$test_root/frame.sock"
ink_socket="$test_root/ink.sock"
pid_file="$test_root/displayd.pid"
metrics_file="$test_root/metrics.json"
daemon_pid=

cleanup() {
    if [[ -n "$daemon_pid" ]] && kill -0 "$daemon_pid" 2>/dev/null; then
        kill "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
    rm -rf "$test_root"
}
trap cleanup EXIT

"$displayd" --backend sim --socket "$socket" --output "$test_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" \
    --socket-uid "$(id -u)" --socket-gid "$(id -g)" \
    --metrics-file "$metrics_file" --write-frames --max-frames 1 \
    >"$test_root/stdout" 2>"$test_root/stderr" &
daemon_pid=$!

for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$test_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$socket" && -S "$ink_socket" ]]

timeout 10 "$client" "$socket"
timeout 10 tail --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

grep -Fq '"sequence":1,"mode":"color-full"' \
    "$test_root/output/updates.jsonl"
grep -Fq '"frameProtocolVersion":3' "$metrics_file"

python3 - "$test_root/output/frame-1.ppm" \
    "$expected_width" "$expected_height" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
width, height = map(int, sys.argv[2:])
with path.open("rb") as frame:
    assert frame.readline() == b"P6\n"
    assert frame.readline() == f"{width} {height}\n".encode()
    assert frame.readline() == b"255\n"
    assert len(frame.read()) == width * height * 3
PY

[[ ! -e "$socket" && ! -e "$ink_socket" && ! -e "$pid_file" ]]
