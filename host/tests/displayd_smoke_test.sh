#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -Eeuo pipefail

displayd="${1:?display daemon path is required}"
client="${2:?frame demo path is required}"
launch_client="${3:?launch frame test path is required}"
scroll_client="${4:?color scroll frame test path is required}"
test_root="$(mktemp -d)"
socket="$test_root/frame.sock"
snapshot_socket="$test_root/display-snapshot.sock"
pid_file="$test_root/displayd.pid"
ink_socket="$test_root/ink.sock"
metrics_file="$test_root/display-metrics.json"
daemon_pid=
notify_pid=
launch_client_pid=
failure_line=
failure_command=
record_failure() {
    failure_line="$1"
    failure_command="$2"
}
cleanup() {
    if [[ -n "$daemon_pid" ]] && kill -0 "$daemon_pid" 2>/dev/null; then
        kill "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
    if [[ -n "$notify_pid" ]] && kill -0 "$notify_pid" 2>/dev/null; then
        kill "$notify_pid" 2>/dev/null || true
        wait "$notify_pid" 2>/dev/null || true
    fi
    if [[ -n "$launch_client_pid" ]] && kill -0 "$launch_client_pid" 2>/dev/null; then
        kill "$launch_client_pid" 2>/dev/null || true
        wait "$launch_client_pid" 2>/dev/null || true
    fi
    if [[ "${RM_DISPLAYD_SMOKE_KEEP:-0}" == 1 ]]; then
        echo "kept displayd smoke artifacts: $test_root" >&2
    else
        rm -rf "$test_root"
    fi
}
finish() {
    local status=$?
    if (( status != 0 )); then
        echo "displayd smoke failed at line ${failure_line:-unknown}: ${failure_command:-unknown}" >&2
        while IFS= read -r -d '' artifact; do
            echo "displayd smoke text artifact: $artifact" >&2
            tail -200 "$artifact" >&2 || true
        done < <(find "$test_root" -type f \
            \( -name stderr -o -name stdout -o -name updates.jsonl \
               -o -name display-metrics.json -o -name notify.log \) \
            -print0 2>/dev/null)
    fi
    cleanup
    exit "$status"
}
trap 'record_failure "$LINENO" "$BASH_COMMAND"' ERR
trap finish EXIT

# Policy deadlines use std::chrono::steady_clock. Measure their smoke-test
# bounds against the kernel's monotonic uptime as well: wall-clock NTP steps
# must not turn a correct delayed update into a flaky failure.
monotonic_ms() {
    awk '{printf "%.0f\n", $1 * 1000}' /proc/uptime
}

notify_socket="$test_root/notify.sock"
notify_log="$test_root/notify.log"
python3 - "$notify_socket" "$notify_log" <<'PY' &
import pathlib
import socket
import sys

endpoint, output = sys.argv[1:]
receiver = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
receiver.bind(endpoint)
receiver.settimeout(10)
pathlib.Path(output).write_bytes(receiver.recv(1024))
PY
notify_pid=$!
for _ in {1..100}; do
    [[ -S "$notify_socket" ]] && break
    sleep 0.01
done
[[ -S "$notify_socket" ]]

NOTIFY_SOCKET="$notify_socket" \
"$displayd" --backend sim --socket "$socket" --output "$test_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --max-frames 1 >"$test_root/stdout" 2>"$test_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$snapshot_socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$test_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
if [[ ! -S "$socket" || ! -S "$snapshot_socket" || ! -S "$ink_socket" ]]; then
    echo "display daemon did not create all three sockets within 10 seconds" >&2
    cat "$test_root/stderr" >&2
    exit 1
fi
timeout 10 "$client" "$socket"
timeout 10 tail --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=
wait "$notify_pid"
notify_pid=

grep -Fx 'READY=1' "$notify_log" >/dev/null
grep -Fx 'STATUS=Frame and ink brokers ready' "$notify_log" >/dev/null
grep -F '"sequence":1,"mode":"color-full","refreshOnly":false' \
    "$test_root/output/updates.jsonl" >/dev/null
grep -F '"frameProtocolVersion":3' "$metrics_file" >/dev/null
grep -F '"schemaVersion":13' "$metrics_file" >/dev/null
grep -F '"inkProtocolVersion":3' "$metrics_file" >/dev/null
grep -F '"recentP95"' "$metrics_file" >/dev/null
grep -F '"packetToAckNs"' "$metrics_file" >/dev/null
grep -F '"postAckNs"' "$metrics_file" >/dev/null
grep -F '"fenceDeferred":0' "$metrics_file" >/dev/null
grep -F '"directQuarantines":0' "$metrics_file" >/dev/null
grep -F '"dmaSyncTimeouts":0' "$metrics_file" >/dev/null
grep -F '"motion":{"active":0' "$metrics_file" >/dev/null
grep -F '"ghostDebtThresholdPixels":27993600' "$metrics_file" >/dev/null
grep -F '"ghostDebtFlashes":0' "$metrics_file" >/dev/null
grep -F '"exactRepairs":0' "$metrics_file" >/dev/null
grep -F '"received":1' "$metrics_file" >/dev/null
[[ ! -e "$socket" && ! -e "$snapshot_socket" && ! -e "$ink_socket" &&
   ! -e "$pid_file" ]]

# A coloured screen that appears idle still receives the minute clock tick.
# It must use one colour-preserving UI-class update, not Content, and the
# differ's 64-pixel tile must not spill below the real 52-pixel status bar.
# A small idle launcher clock gets the same low-drift actuator, while a small
# interactive update remains on the selected colour Content path.
clock_root="$test_root/idle-clock"
mkdir -p "$clock_root"
socket="$clock_root/frame.sock"
pid_file="$clock_root/displayd.pid"
ink_socket="$clock_root/ink.sock"
metrics_file="$clock_root/display-metrics.json"
mode_file="$clock_root/display-mode"
color_file="$clock_root/display-color-adjustment"
printf 'color\n' > "$mode_file"
printf 'brightness=0\ncontrast=100\ngamma=100\nsaturation=100\n' > "$color_file"
"$displayd" --backend sim --socket "$socket" --output "$clock_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" --color-file "$color_file" \
    --write-frames --max-frames 4 \
    >"$clock_root/stdout" 2>"$clock_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] &&
        grep -Fq 'displayd-startup: phase=service-ready' "$clock_root/stderr" && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$clock_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$socket" && -S "$ink_socket" ]]
grep -Fq 'displayd-startup: phase=service-ready' "$clock_root/stderr"
RM_LAUNCH_TEST_IDLE_CLOCK=1 RM_LAUNCH_TEST_PANEL_METRICS="$metrics_file" \
    timeout 30 "$launch_client" "$socket"
timeout 10 tail --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=
[[ $(wc -l < "$clock_root/output/updates.jsonl") -eq 4 ]]
sed -n '1p' "$clock_root/output/updates.jsonl" |
    grep -F '"mode":"color-full"' >/dev/null
sed -n '2p' "$clock_root/output/updates.jsonl" |
    grep -F '"mode":"ui-preserve-color","refreshOnly":false,"damage":[[32,0,64,52]]' \
        >/dev/null
sed -n '3p' "$clock_root/output/updates.jsonl" |
    grep -F '"mode":"ui-preserve-color","refreshOnly":false,"damage":[[96,96,32,32]]' \
        >/dev/null
sed -n '4p' "$clock_root/output/updates.jsonl" |
    grep -F '"mode":"color"' >/dev/null
grep -F 'source=status-bar sequence=2' "$clock_root/stderr" >/dev/null
grep -F 'source=idle-content sequence=3' "$clock_root/stderr" >/dev/null
# The stable Mono+UIUpdate actuator must not flatten the unchanged coloured
# background copied with the rounded status tile. PPM is RGB; the source was
# BGRA 20/60/a0. The mode selects a panel operation, not a pixel conversion.
python3 - "$clock_root/output/frame-2.ppm" <<'PY'
import pathlib
import sys

width = 1620
with pathlib.Path(sys.argv[1]).open("rb") as frame:
    assert frame.readline() == b"P6\n"
    assert frame.readline() == b"1620 2160\n"
    assert frame.readline() == b"255\n"
    start = frame.tell()
    frame.seek(start + (35 * width + 35) * 3)
    red, green, blue = frame.read(3)
    assert red > green > blue and red - blue >= 80, (red, green, blue)
PY
[[ ! -e "$socket" && ! -e "$ink_socket" && ! -e "$pid_file" ]]

# Regression: a clientless daemon used to sit forever in SA_RESTART'ed
# accept4 after SIGTERM. Start a fresh instance with no frame client and require
# the complete worker teardown to finish promptly and successfully.
clientless_root="$test_root/clientless"
mkdir -p "$clientless_root"
socket="$clientless_root/frame.sock"
pid_file="$clientless_root/displayd.pid"
ink_socket="$clientless_root/ink.sock"
metrics_file="$clientless_root/display-metrics.json"
standby_image="$clientless_root/standby.raw"
standby_overlay="$clientless_root/standby-overlay.rgba"
standby_request="$clientless_root/standby-request"
python3 - "$standby_image" "$standby_overlay" <<'PY'
import pathlib
import sys

selected, overlay = map(pathlib.Path, sys.argv[1:])
pixels = 1620 * 2160
# Selected frame is panel-order BGRA red. The default RGBA overlay paints one
# blue marker pixel and leaves every other pixel transparent, proving standby
# preserves the last submitted panel frame instead of replacing its page.
selected.write_bytes(bytes((0, 0, 255, 255)) * pixels)
overlay.write_bytes(bytes((0, 0, 255, 255)) + bytes((0, 0, 0, 0)) * (pixels - 1))
PY
"$displayd" --backend sim --socket "$socket" --output "$clientless_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --standby-image "$standby_image" --standby-overlay "$standby_overlay" \
    --standby-request "$standby_request" --standby-settle-ms 200 --write-frames \
    >"$clientless_root/stdout" 2>"$clientless_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$clientless_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
if [[ ! -S "$socket" || ! -S "$ink_socket" ]]; then
    echo "clientless display daemon did not create both sockets" >&2
    cat "$clientless_root/stderr" >&2
    exit 1
fi

# Establish a canonical Android frame. A configured custom image must still
# win over the composable transparent default; this is the exact regression
# that made the chosen image appear only after some displayd restarts.
timeout 10 "$client" "$socket"

# A show request is acknowledged only after the post-submit colour-settle
# interval. This is the barrier sleepd uses before it is allowed to stop
# displayd; acknowledging at submission time cuts off the panel's final pass.
standby_started_ms="$(monotonic_ms)"
printf 'show\n' > "$standby_request"
sleep 0.08
if [[ ! -e "$standby_request" ]]; then
    echo "standby request was acknowledged before the colour-settle interval" >&2
    cat "$clientless_root/stderr" >&2
    exit 1
fi
for _ in {1..100}; do
    [[ -e "$standby_request" ]] || break
    sleep 0.02
done
if [[ -e "$standby_request" ]]; then
    echo "standby request was not acknowledged after the colour-settle interval" >&2
    cat "$clientless_root/stderr" >&2
    exit 1
fi
standby_elapsed_ms=$(( $(monotonic_ms) - standby_started_ms ))
if (( standby_elapsed_ms < 180 || standby_elapsed_ms > 1500 )); then
    echo "standby acknowledgement took unexpected ${standby_elapsed_ms}ms" >&2
    cat "$clientless_root/stderr" >&2
    exit 1
fi
grep -F '"sequence":0,"mode":"color-full","refreshOnly":false' \
    "$clientless_root/output/updates.jsonl" >/dev/null
grep -F 'standby: colour-full settled' "$clientless_root/stderr" >/dev/null
grep -F 'standby: presenting selected image' "$clientless_root/stderr" >/dev/null
python3 - "$clientless_root/output/frame-0.ppm" <<'PY'
import pathlib
import sys

data = pathlib.Path(sys.argv[1]).read_bytes()
header = b"P6\n1620 2160\n255\n"
assert data.startswith(header)
assert data[len(header):len(header) + 3] == bytes((255, 0, 0))
PY

# Clearing the selection restores the transparent default. Re-prime the
# canonical frame because a standby presentation intentionally resets it.
rm -f "$standby_image"
timeout 10 "$client" "$socket"
printf 'show\n' > "$standby_request"
for _ in {1..100}; do
    [[ -e "$standby_request" ]] || break
    sleep 0.02
done
[[ ! -e "$standby_request" ]]
grep -F 'standby: presenting default transparent overlay' \
    "$clientless_root/stderr" >/dev/null
python3 - "$clientless_root/output/frame-0.ppm" <<'PY'
import pathlib
import sys

data = pathlib.Path(sys.argv[1]).read_bytes()
base = pathlib.Path(sys.argv[1]).with_name("frame-1.ppm").read_bytes()
header = b"P6\n1620 2160\n255\n"
assert data.startswith(header)
assert data[len(header):len(header) + 3] == bytes((0, 0, 255))
assert data[len(header) + 3:len(header) + 6] == base[len(header) + 3:len(header) + 6]
PY

kill -TERM "$daemon_pid"
if ! timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null; then
    echo "clientless display daemon did not stop within two seconds" >&2
    cat "$clientless_root/stderr" >&2
    exit 1
fi
wait "$daemon_pid"
daemon_pid=
[[ ! -e "$socket" && ! -e "$ink_socket" && ! -e "$pid_file" ]]

# Pen-refresh is a marker edge, not a guest-frame timer. The marker arrives
# through rm-inkd's existing datagram and must enqueue one full-panel waveform;
# a primary-finger gesture must remain ordinary input even while the published
# pen-refresh state is enabled.
pen_refresh_root="$test_root/pen-refresh"
mkdir -p "$pen_refresh_root"
socket="$pen_refresh_root/frame.sock"
pid_file="$pen_refresh_root/displayd.pid"
ink_socket="$pen_refresh_root/ink.sock"
metrics_file="$pen_refresh_root/display-metrics.json"
touch_fifo="$pen_refresh_root/touch.fifo"
pen_refresh_state="$pen_refresh_root/pen-refresh-active"
mkfifo "$touch_fifo"
printf '0\n' > "$pen_refresh_state"
"$displayd" --backend sim --socket "$socket" --output "$pen_refresh_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --touch-device "$touch_fifo" \
    >"$pen_refresh_root/stdout" 2>"$pen_refresh_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$pen_refresh_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
timeout 10 "$client" "$socket"
for _ in {1..100}; do
    [[ -f "$pen_refresh_root/output/updates.jsonl" ]] &&
        (( $(wc -l < "$pen_refresh_root/output/updates.jsonl") >= 1 )) && break
    sleep 0.02
done
printf '1\n' > "$pen_refresh_state"
python3 - "$ink_socket" <<'PY'
import socket
import struct
import sys
import time

event = struct.pack(
    "<IHHHHiiiiHHIQQQI",
    0x524D494E, 3, 64, 7, 0,
    0, 0, 0, 0, 0, 0, 0,
    time.monotonic_ns(), time.monotonic_ns(), 0, 0,
)
sender = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
sender.connect(sys.argv[1])
sender.send(event)
PY
for _ in {1..100}; do
    (( $(wc -l < "$pen_refresh_root/output/updates.jsonl") >= 2 )) && break
    sleep 0.02
done
[[ $(wc -l < "$pen_refresh_root/output/updates.jsonl") -eq 2 ]]
tail -n 1 "$pen_refresh_root/output/updates.jsonl" |
    grep -F '"mode":"color-full"' >/dev/null

python3 - "$touch_fifo" <<'PY'
import os
import struct
import sys
import time

now = time.time_ns()
seconds, nanoseconds = divmod(now, 1_000_000_000)
useconds = nanoseconds // 1_000
events = [
    (seconds, useconds, 3, 47, 0),   # EV_ABS / ABS_MT_SLOT
    (seconds, useconds, 3, 53, 810), # EV_ABS / ABS_MT_POSITION_X
    (seconds, useconds, 3, 54, 1080),# EV_ABS / ABS_MT_POSITION_Y
    (seconds, useconds, 0, 0, 0),    # EV_SYN / SYN_REPORT
    (seconds, useconds, 3, 57, -1),  # EV_ABS / ABS_MT_TRACKING_ID (lift)
    (seconds, useconds, 0, 0, 0),    # EV_SYN / SYN_REPORT
]
with open(sys.argv[1], "wb", buffering=0) as output:
    for event in events:
        output.write(struct.pack("<qqHHi", *event))
PY
sleep 0.3
[[ $(wc -l < "$pen_refresh_root/output/updates.jsonl") -eq 2 ]]
[[ $(grep -Fc 'waveform queued: color-full (pen refresh input)' \
    "$pen_refresh_root/stderr") -eq 1 ]]
if grep -Fq 'pen refresh input: finger contact' "$pen_refresh_root/stderr"; then
    echo 'finger contact incorrectly entered pen-refresh input handling' >&2
    exit 1
fi
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# Optional finger feedback is sourced only from the capacitive touch device.
# One tap must produce exactly two bounded mono-fast operations (show/restore),
# and disabling the persisted tuning must make the same input completely quiet.
finger_feedback_root="$test_root/finger-feedback"
mkdir -p "$finger_feedback_root"
socket="$finger_feedback_root/frame.sock"
pid_file="$finger_feedback_root/displayd.pid"
ink_socket="$finger_feedback_root/ink.sock"
metrics_file="$finger_feedback_root/display-metrics.json"
touch_fifo="$finger_feedback_root/touch.fifo"
tuning_file="$finger_feedback_root/display-tuning"
mkfifo "$touch_fifo"
printf 'finger_feedback_enabled=1\n' > "$tuning_file"
"$displayd" --backend sim --socket "$socket" \
    --output "$finger_feedback_root/output" --pid-file "$pid_file" \
    --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --touch-device "$touch_fifo" --tuning-file "$tuning_file" \
    >"$finger_feedback_root/stdout" 2>"$finger_feedback_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$finger_feedback_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
timeout 10 "$client" "$socket"
for _ in {1..100}; do
    [[ -f "$finger_feedback_root/output/updates.jsonl" ]] &&
        (( $(wc -l < "$finger_feedback_root/output/updates.jsonl") >= 1 )) && break
    sleep 0.02
done
# Remove any startup scheduling ambiguity: force a tuning reload and give its
# worker one bounded polling interval before injecting the contact.
kill -USR2 "$daemon_pid"
sleep 0.3
python3 - "$touch_fifo" <<'PY'
import struct
import sys
import time

now = time.time_ns()
seconds, nanoseconds = divmod(now, 1_000_000_000)
useconds = nanoseconds // 1_000
events = [
    (seconds, useconds, 3, 47, 0),    # EV_ABS / ABS_MT_SLOT
    (seconds, useconds, 3, 57, 11),   # EV_ABS / ABS_MT_TRACKING_ID (down)
    (seconds, useconds, 3, 53, 810),  # EV_ABS / ABS_MT_POSITION_X
    (seconds, useconds, 3, 54, 1080), # EV_ABS / ABS_MT_POSITION_Y
    (seconds, useconds, 0, 0, 0),     # EV_SYN / SYN_REPORT
    (seconds, useconds, 3, 57, -1),   # EV_ABS / ABS_MT_TRACKING_ID (lift)
    (seconds, useconds, 0, 0, 0),     # EV_SYN / SYN_REPORT
]
with open(sys.argv[1], "wb", buffering=0) as output:
    for event in events:
        output.write(struct.pack("<qqHHi", *event))
PY
for _ in {1..100}; do
    (( $(wc -l < "$finger_feedback_root/output/updates.jsonl") >= 3 )) && break
    sleep 0.02
done
[[ $(wc -l < "$finger_feedback_root/output/updates.jsonl") -eq 3 ]]
tail -n 2 "$finger_feedback_root/output/updates.jsonl" |
    head -n 1 | grep -F \
        '"fingerFeedback":"show","mode":"mono-fast","damage":[765,1035,91,91]' \
        >/dev/null
tail -n 1 "$finger_feedback_root/output/updates.jsonl" | grep -F \
    '"fingerFeedback":"hide","mode":"mono-fast","damage":[765,1035,91,91]' \
    >/dev/null

printf 'finger_feedback_enabled=0\n' > "$tuning_file"
kill -USR2 "$daemon_pid"
sleep 0.3
feedback_lines="$(wc -l < "$finger_feedback_root/output/updates.jsonl")"
python3 - "$touch_fifo" <<'PY'
import struct
import sys
import time

now = time.time_ns()
seconds, nanoseconds = divmod(now, 1_000_000_000)
useconds = nanoseconds // 1_000
events = [
    (seconds, useconds, 3, 47, 0),
    (seconds, useconds, 3, 57, 12),
    (seconds, useconds, 3, 53, 810),
    (seconds, useconds, 3, 54, 1080),
    (seconds, useconds, 0, 0, 0),
    (seconds, useconds, 3, 57, -1),
    (seconds, useconds, 0, 0, 0),
]
with open(sys.argv[1], "wb", buffering=0) as output:
    for event in events:
        output.write(struct.pack("<qqHHi", *event))
PY
sleep 0.3
[[ $(wc -l < "$finger_feedback_root/output/updates.jsonl") -eq feedback_lines ]]
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# A second static mode change inside the three-second repaint floor used to be
# claimed and discarded. It must remain pending and execute as soon as that
# floor expires, without needing another Android frame.
mode_root="$test_root/mode-reload"
mkdir -p "$mode_root"
socket="$mode_root/frame.sock"
pid_file="$mode_root/displayd.pid"
ink_socket="$mode_root/ink.sock"
metrics_file="$mode_root/display-metrics.json"
mode_file="$mode_root/display-mode"
color_file="$mode_root/display-color-adjustment"
printf 'auto\n' > "$mode_file"
printf 'brightness=0\ncontrast=100\ngamma=100\nsaturation=100\n' > "$color_file"
"$displayd" --backend sim --socket "$socket" --output "$mode_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" --mode-file "$mode_file" \
    --color-file "$color_file" --write-frames \
    >"$mode_root/stdout" 2>"$mode_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$mode_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
timeout 10 "$client" "$socket"
for _ in {1..100}; do
    [[ -f "$mode_root/output/updates.jsonl" ]] &&
        (( $(wc -l < "$mode_root/output/updates.jsonl") >= 1 )) && break
    sleep 0.02
done
printf 'color\n' > "$mode_file"
kill -USR2 "$daemon_pid"
for _ in {1..150}; do
    (( $(wc -l < "$mode_root/output/updates.jsonl") >= 2 )) && break
    sleep 0.02
done
[[ $(wc -l < "$mode_root/output/updates.jsonl") -ge 2 ]]
printf 'mono_quality\n' > "$mode_file"
kill -USR2 "$daemon_pid"
sleep 0.7
[[ $(wc -l < "$mode_root/output/updates.jsonl") -eq 2 ]]
for _ in {1..180}; do
    (( $(wc -l < "$mode_root/output/updates.jsonl") >= 3 )) && break
    sleep 0.02
done
[[ $(wc -l < "$mode_root/output/updates.jsonl") -ge 3 ]]
tail -n 1 "$mode_root/output/updates.jsonl" |
    grep -F '"mode":"color-full"' >/dev/null
grep -F 'waveform queued: color-full (mode switch to mono-quality)' \
    "$mode_root/stderr" >/dev/null
printf 'brightness=20\ncontrast=100\ngamma=100\nsaturation=100\n' > "$color_file"
kill -USR2 "$daemon_pid"
for _ in {1..100}; do
    (( $(wc -l < "$mode_root/output/updates.jsonl") >= 4 )) && break
    sleep 0.02
done
[[ $(wc -l < "$mode_root/output/updates.jsonl") -ge 4 ]]
tail -n 1 "$mode_root/output/updates.jsonl" |
    grep -F '"mode":"mono-quality"' >/dev/null
grep -F 'waveform queued: mono-quality (color adjustment)' \
    "$mode_root/stderr" >/dev/null
kill -USR1 "$daemon_pid"
for _ in {1..100}; do
    (( $(wc -l < "$mode_root/output/updates.jsonl") >= 5 )) && break
    sleep 0.02
done
[[ $(wc -l < "$mode_root/output/updates.jsonl") -ge 5 ]]
tail -n 1 "$mode_root/output/updates.jsonl" |
    grep -F '"mode":"color-full"' >/dev/null
# Both the transition cleanup (sequence 3) and a later manual color_full
# cleanup (sequence 5) must contain luminance-only pixels. This catches the
# old coupling where the waveform name, rather than the selected app mode,
# decided whether the framebuffer itself was desaturated.
for _ in {1..200}; do
    [[ -f "$mode_root/output/frame-3.ppm" &&
       -f "$mode_root/output/frame-5.ppm" &&
       $(stat -c %s "$mode_root/output/frame-3.ppm") -eq 10497617 &&
       $(stat -c %s "$mode_root/output/frame-5.ppm") -eq 10497617 ]] && break
    sleep 0.02
done
[[ $(stat -c %s "$mode_root/output/frame-3.ppm") -eq 10497617 ]]
[[ $(stat -c %s "$mode_root/output/frame-5.ppm") -eq 10497617 ]]
python3 - "$mode_root/output/frame-3.ppm" "$mode_root/output/frame-5.ppm" <<'PY'
import pathlib
import sys

width = 1620
samples = ((0, 0), (123, 456), (810, 1080), (1619, 2159))
for name in sys.argv[1:]:
    with pathlib.Path(name).open("rb") as frame:
        assert frame.readline() == b"P6\n"
        assert frame.readline() == b"1620 2160\n"
        assert frame.readline() == b"255\n"
        start = frame.tell()
        for x, y in samples:
            frame.seek(start + (y * width + x) * 3)
            red, green, blue = frame.read(3)
            assert red == green == blue, (name, x, y, red, green, blue)
PY
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# A binary-shade endpoint request must be measured against the host's frame
# stream, not fulfilled immediately when SIGHUP arrives. This catches the old
# fixed-delay ordering bug where a late QS/layout frame partially painted over
# an already-flashed intermediate endpoint.
settled_root="$test_root/settled-refresh"
mkdir -p "$settled_root"
socket="$settled_root/frame.sock"
pid_file="$settled_root/displayd.pid"
ink_socket="$settled_root/ink.sock"
metrics_file="$settled_root/display-metrics.json"
settled_request="$settled_root/settled-refresh-request"
"$displayd" --backend sim --socket "$socket" --output "$settled_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --settled-refresh-request "$settled_request" \
    --settled-refresh-quiet-ms 200 \
    >"$settled_root/stdout" 2>"$settled_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$settled_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
timeout 10 "$client" "$socket"
for _ in {1..100}; do
    [[ -f "$settled_root/output/updates.jsonl" ]] &&
        (( $(wc -l < "$settled_root/output/updates.jsonl") >= 1 )) && break
    sleep 0.02
done
settled_started_ms="$(monotonic_ms)"
kill -HUP "$daemon_pid"
sleep 0.08
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq 1 ]]
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= 2 )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq 2 ]]
settled_elapsed_ms=$(( $(monotonic_ms) - settled_started_ms ))
if (( settled_elapsed_ms < 180 || settled_elapsed_ms > 1500 )); then
    echo "settled refresh took unexpected ${settled_elapsed_ms}ms" >&2
    cat "$settled_root/stderr" >&2
    exit 1
fi
grep -F 'waveform queued: color-full (settled endpoint, quiet_ms=200)' \
    "$settled_root/stderr" >/dev/null
for _ in {1..100}; do
    grep -Fq 'settled refresh complete: generation=1' "$settled_root/stderr" && break
    sleep 0.02
done
grep -F 'settled refresh complete: generation=1' "$settled_root/stderr" >/dev/null

# The E-Ink Center sheet is opaque monochrome UI, so it can be cleaned with a
# bounded mono-quality waveform. Its request still waits for host-observed
# frame quiet, but must neither promote itself to color-full nor touch pixels
# above the sheet.
printf 'v1 100 mono-quality-region 0 1200 1620 960\n' > "$settled_request"
region_started_ms="$(monotonic_ms)"
kill -HUP "$daemon_pid"
sleep 0.05
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq 2 ]]
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= 3 )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq 3 ]]
region_elapsed_ms=$(( $(monotonic_ms) - region_started_ms ))
if (( region_elapsed_ms < 380 || region_elapsed_ms > 1500 )); then
    echo "settled region refresh took unexpected ${region_elapsed_ms}ms" >&2
    cat "$settled_root/stderr" >&2
    exit 1
fi
tail -n 1 "$settled_root/output/updates.jsonl" |
    grep -F '"mode":"mono-quality","refreshOnly":false,"damage":[[0,1200,1620,960]]' \
    >/dev/null
grep -F 'waveform queued: mono-quality (settled region 0,1200 1620x960, quiet_ms=400)' \
    "$settled_root/stderr" >/dev/null
for _ in {1..100}; do
    grep -Fq 'settled region refresh complete: generation=2 region=0,1200 1620x960' \
        "$settled_root/stderr" && break
    sleep 0.02
done
grep -F 'settled region refresh complete: generation=2 region=0,1200 1620x960' \
    "$settled_root/stderr" >/dev/null

# Keep one producer connected across the clean, then send a late frame whose
# actual RGB change is wholly above the sheet while its producer deliberately
# over-declares whole-panel damage. This mirrors SystemUI's clock frames: the
# declaration is global activity, but it must neither invalidate nor repeat a
# refresh whose scoped pixels did not actually change.
RM_FRAME_DEMO_OUTSIDE_DELAY_MS=425 RM_FRAME_DEMO_OVERDECLARE_FULL=1 \
    timeout 10 "$client" "$socket" &
launch_client_pid=$!
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= 4 )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq 4 ]]
printf 'v1 101 mono-quality-region 0 1200 1620 960\n' > "$settled_request"
kill -HUP "$daemon_pid"
wait "$launch_client_pid"
launch_client_pid=
sleep 0.5
[[ $(grep -Fc '"mode":"mono-quality"' \
    "$settled_root/output/updates.jsonl") -eq 2 ]]
outside_lines="$(wc -l < "$settled_root/output/updates.jsonl")"
if (( outside_lines == 5 )); then
    # The outside frame arrived during the guarded terminal slot and inherited
    # its clean waveform, so the two submissions coalesced into one update.
    grep -F 'settled region refresh followed terminal replacement: generation=3' \
        "$settled_root/stderr" >/dev/null
elif (( outside_lines != 6 )); then
    echo "outside-frame region test produced $outside_lines updates, expected 5 or 6" >&2
    exit 1
fi
grep -F 'settled region refresh complete: generation=3 region=0,1200 1620x960' \
    "$settled_root/stderr" >/dev/null
if grep -Fq 'settled scoped refresh superseded by intersecting frame: generation=3' \
    "$settled_root/stderr"; then
    echo 'outside frame incorrectly superseded the settled region refresh' >&2
    exit 1
fi

# WindowManager can submit another sheet-sized frame after the overlay's first
# post-layout callback. It must move the quiet boundary forward so exactly one
# clean lands after those final pixels, rather than one before and one after.
RM_FRAME_DEMO_INSIDE_DELAY_MS=250 timeout 10 "$client" "$socket" &
launch_client_pid=$!
inside_initial_lines=$(( outside_lines + 1 ))
inside_followup_lines=$(( outside_lines + 2 ))
inside_clean_lines=$(( outside_lines + 3 ))
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= inside_initial_lines )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq inside_initial_lines ]]
printf 'v1 102 mono-quality-region 0 1200 1620 960\n' > "$settled_request"
kill -HUP "$daemon_pid"
wait "$launch_client_pid"
launch_client_pid=
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= inside_followup_lines )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq inside_followup_lines ]]
sleep 0.25
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq inside_followup_lines ]]
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= inside_clean_lines )) && break
    sleep 0.02
done
[[ $(wc -l < "$settled_root/output/updates.jsonl") -eq inside_clean_lines ]]
[[ $(grep -Fc '"mode":"mono-quality"' \
    "$settled_root/output/updates.jsonl") -eq 3 ]]
[[ $(grep -Fc 'waveform queued: mono-quality (settled region 0,1200 1620x960, quiet_ms=400)' \
    "$settled_root/stderr") -eq 3 ]]
for _ in {1..100}; do
    grep -Fq 'settled region refresh complete: generation=4 region=0,1200 1620x960' \
        "$settled_root/stderr" && break
    sleep 0.02
done
grep -F 'settled region refresh complete: generation=4 region=0,1200 1620x960' \
    "$settled_root/stderr" >/dev/null
if grep -Fq 'settled scoped refresh superseded by intersecting frame: generation=4' \
    "$settled_root/stderr"; then
    echo 'pre-settle overlay frame caused an early clean and retry' >&2
    exit 1
fi

# The picker uses the same activity-scoping region, but its actuator must be a
# true whole-panel colour clean so pigment underneath the sheet is erased. The
# region controls only which later frames can postpone/requalify the endpoint.
# The request is published before WindowManager mutates the sheet, so elapsed
# quiet alone must not refresh the old screen. A delayed inside-sheet frame
# starts the quiet window; exactly one whole-panel clean follows it.
full_region_before="$(wc -l < "$settled_root/output/updates.jsonl")"
RM_FRAME_DEMO_INSIDE_DELAY_MS=600 timeout 10 "$client" "$socket" &
launch_client_pid=$!
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= full_region_before + 1 )) && break
    sleep 0.02
done
(( $(wc -l < "$settled_root/output/updates.jsonl") == full_region_before + 1 ))
printf 'v1 103 full-region-endpoint 0 1200 1620 960\n' > "$settled_request"
kill -HUP "$daemon_pid"
sleep 0.45
(( $(wc -l < "$settled_root/output/updates.jsonl") == full_region_before + 1 ))
wait "$launch_client_pid"
launch_client_pid=
for _ in {1..100}; do
    (( $(wc -l < "$settled_root/output/updates.jsonl") >= full_region_before + 3 )) && break
    sleep 0.02
done
(( $(wc -l < "$settled_root/output/updates.jsonl") == full_region_before + 3 ))
tail -n 1 "$settled_root/output/updates.jsonl" |
    grep -F '"mode":"color-full","refreshOnly":false,"damage":[[0,0,1620,2160]]' \
    >/dev/null
grep -F 'waveform queued: color-full (settled region endpoint 0,1200 1620x960, quiet_ms=400)' \
    "$settled_root/stderr" >/dev/null
for _ in {1..100}; do
    grep -Fq 'settled full-region refresh complete: generation=5 region=0,1200 1620x960' \
        "$settled_root/stderr" && break
    sleep 0.02
done
grep -F 'settled full-region refresh complete: generation=5 region=0,1200 1620x960' \
    "$settled_root/stderr" >/dev/null
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# A pinned colour destination must use mono-fast when, and only when, a real
# primary-finger drag crosses slop. Its exact terminal response restores
# the moved content through partial color rather than another full flash.
scroll_root="$test_root/color-scroll"
mkdir -p "$scroll_root"
socket="$scroll_root/frame.sock"
pid_file="$scroll_root/displayd.pid"
ink_socket="$scroll_root/ink.sock"
metrics_file="$scroll_root/display-metrics.json"
mode_file="$scroll_root/display-mode"
touch_fifo="$scroll_root/touch.fifo"
motion_ready="$scroll_root/android-ready"
mkfifo "$touch_fifo"
touch "$motion_ready"
printf 'color\nactivity_generation=11\ncold_start=1\n' > "$mode_file"
RM_DISPLAYD_LATEST_MOTION=1 \
RM_DISPLAYD_MOTION_READY_FILE="$motion_ready" \
"$displayd" --backend sim --socket "$socket" --output "$scroll_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" --touch-device "$touch_fifo" \
    >"$scroll_root/stdout" 2>"$scroll_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$scroll_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
scroll_primed="$scroll_root/primed"
scroll_drag_release="$scroll_root/drag-release"
scroll_fast_sent="$scroll_root/fast-sent"
scroll_lift_release="$scroll_root/lift-release"
timeout 10 "$scroll_client" "$socket" "$scroll_primed" "$scroll_drag_release" \
    "$scroll_fast_sent" "$scroll_lift_release" &
launch_client_pid=$!
for _ in {1..100}; do
    [[ -f "$scroll_primed" ]] && break
    sleep 0.02
done
[[ -f "$scroll_primed" ]]
python3 - "$touch_fifo" <<'PY'
import struct
import sys

events = [
    (3, 0x2f, 0),
    (3, 0x35, 100),
    (3, 0x36, 100),
    (3, 0x39, 1),
    (0, 0, 0),
    (3, 0x35, 500),
    (3, 0x36, 100),
    (0, 0, 0),
]
with open(sys.argv[1], "wb", buffering=0) as stream:
    for event_type, code, value in events:
        stream.write(struct.pack("@llHHi", 0, 0, event_type, code, value))
PY
sleep 0.1
touch "$scroll_drag_release"
for _ in {1..100}; do
    [[ -f "$scroll_fast_sent" ]] && break
    sleep 0.02
done
[[ -f "$scroll_fast_sent" ]]
for _ in {1..100}; do
    grep -Fq '"sequence":101,"mode":"mono-fast"' \
        "$scroll_root/output/updates.jsonl" && break
    sleep 0.02
done
grep -F '"sequence":101,"mode":"mono-fast","refreshOnly":false' \
    "$scroll_root/output/updates.jsonl" >/dev/null
python3 - "$touch_fifo" <<'PY'
import struct
import sys

with open(sys.argv[1], "wb", buffering=0) as stream:
    stream.write(struct.pack("@llHHi", 0, 0, 3, 0x39, -1))
    stream.write(struct.pack("@llHHi", 0, 0, 0, 0, 0))
PY
sleep 0.1
touch "$scroll_lift_release"
wait "$launch_client_pid"
launch_client_pid=
for _ in {1..150}; do
    grep -Fq '"sequence":102,"mode":"color"' \
        "$scroll_root/output/updates.jsonl" && break
    sleep 0.02
done
if ! grep -F '"sequence":102,"mode":"color","refreshOnly":false' \
    "$scroll_root/output/updates.jsonl" >/dev/null; then
    echo "color scroll did not finish with its partial-color terminal" >&2
    cat "$scroll_root/output/updates.jsonl" >&2
    cat "$scroll_root/stderr" >&2
    exit 1
fi
if [[ $(grep -Fc '"mode":"color-full"' \
    "$scroll_root/output/updates.jsonl") -ne 0 ]]; then
    echo "color scroll introduced an extra full refresh" >&2
    cat "$scroll_root/output/updates.jsonl" >&2
    cat "$scroll_root/stderr" >&2
    exit 1
fi
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# Color #6 composes every layer into one complete client target and trusts no
# producer damage hint: displayd compares the whole frame against its canonical
# copy and uses that exact result. What it must NOT do is cash that in as a
# whole-panel clean per frame. An application launch arrives as several
# complete transactions seconds apart, so cleaning each one bought a flash per
# loading stage. The cleanup cadence is the shared activity-driven policy:
# many stages, one clean.
gpu_full_root="$test_root/gpu-full-burst"
mkdir -p "$gpu_full_root"
socket="$gpu_full_root/frame.sock"
pid_file="$gpu_full_root/displayd.pid"
ink_socket="$gpu_full_root/ink.sock"
metrics_file="$gpu_full_root/display-metrics.json"
mode_file="$gpu_full_root/display-mode"
printf 'color_full_gpu_ghost\n' > "$mode_file"
# The retired RM_DISPLAYD_GPU_FULL_COLOR_STAGE carried the opposite sense, so a
# stale drop-in is passed here to prove it cannot re-arm the GhostControl
# bleach under the current default.
RM_DISPLAYD_GPU_FULL_BURST_QUIET_MS=150 \
RM_DISPLAYD_GPU_FULL_COLOR_STAGE=1 \
"$displayd" --backend sim --socket "$socket" --output "$gpu_full_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" --settled-refresh-quiet-ms 200 \
    >"$gpu_full_root/stdout" 2>"$gpu_full_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$gpu_full_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$socket" && -S "$ink_socket" ]]
# Absorb the one-time correctness refresh every mode performs on its first
# frame, so the counts below describe the launch alone.
timeout 10 "$client" "$socket"
for _ in {1..150}; do
    [[ -f "$gpu_full_root/output/updates.jsonl" ]] &&
        grep -Fq '"mode":"color-full"' "$gpu_full_root/output/updates.jsonl" && break
    sleep 0.02
done
grep -F '"mode":"color-full"' "$gpu_full_root/output/updates.jsonl" >/dev/null
baseline_updates="$(wc -l < "$gpu_full_root/output/updates.jsonl")"

# Arm the foreground ledger exactly as androidd does when an application is
# brought to the front, then deliver a launch as five materially different
# complete transactions.
printf 'color_full_gpu_ghost\nactivity_generation=1\n' > "$mode_file"
kill -USR2 "$daemon_pid"
for _ in {1..150}; do
    grep -Fq 'foreground activity armed' "$gpu_full_root/stderr" && break
    sleep 0.02
done
grep -F 'foreground activity armed' "$gpu_full_root/stderr" >/dev/null
RM_LAUNCH_TEST_GPU_FULL_BURST=1 timeout 10 "$launch_client" "$socket"
for _ in {1..250}; do
    grep -Fq 'full refresh applied: cause=activity-debt' \
        "$gpu_full_root/stderr" && break
    sleep 0.02
done
if ! grep -F 'full refresh applied: cause=activity-debt' \
    "$gpu_full_root/stderr" >/dev/null; then
    echo "Color #6 never cleaned the settled launch" >&2
    cat "$gpu_full_root/output/updates.jsonl" >&2
    cat "$gpu_full_root/stderr" >&2
    exit 1
fi
# The whole launch is worth exactly one whole-panel clean. Five stages used to
# buy five, which is the flashing this section exists to keep out.
launch_cleans="$(grep -c 'full refresh applied' "$gpu_full_root/stderr")"
if (( launch_cleans != 2 )); then
    echo "Color #6 launch produced $launch_cleans cleans (want the initial one plus one activity clean)" >&2
    cat "$gpu_full_root/output/updates.jsonl" >&2
    grep 'full refresh applied' "$gpu_full_root/stderr" >&2
    exit 1
fi
# Intermediate stages are deposited with a non-flashing waveform - colour, or
# monochrome-quality when the stage carries no colour at all - and only the
# newest complete snapshot of a burst is scanned at all.
burst_deposit="$(grep -F '"sequence":5,"mode":"' \
    "$gpu_full_root/output/updates.jsonl" || true)"
case "$burst_deposit" in
    '')
        echo "Color #6 never presented the newest burst frame" >&2
        cat "$gpu_full_root/output/updates.jsonl" >&2
        exit 1
        ;;
    *'"mode":"color-full"'*)
        echo "Color #6 flashed a loading stage instead of depositing it" >&2
        cat "$gpu_full_root/output/updates.jsonl" >&2
        exit 1
        ;;
esac
for superseded in 1 2 3 4; do
    # Only the launch's own updates: the baseline client above presents its
    # correctness refresh as sequence 1 from a different frame stream.
    if tail -n +$((baseline_updates + 1)) "$gpu_full_root/output/updates.jsonl" |
        grep -Fq "\"sequence\":$superseded,\"mode\":"; then
        echo "Color #6 presented superseded burst frame $superseded" >&2
        cat "$gpu_full_root/output/updates.jsonl" >&2
        exit 1
    fi
done
burst_updates=$(( $(wc -l < "$gpu_full_root/output/updates.jsonl") - baseline_updates ))
if (( burst_updates != 2 )); then
    echo "Color #6 launch produced $burst_updates panel updates (want one deposit and one clean)" >&2
    cat "$gpu_full_root/output/updates.jsonl" >&2
    exit 1
fi
if grep -Fq 'ghost-bleach' "$gpu_full_root/stderr"; then
    echo "Color #6 armed a GhostControl actuator without being asked" >&2
    cat "$gpu_full_root/stderr" >&2
    exit 1
fi
grep -F 'requested_cleanup=color-full applied_cleanup=color-full' \
    "$gpu_full_root/stderr" >/dev/null
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# The user-visible update delay must remain authoritative when production's
# latest-frame motion admission and Color clean's complete-scene coalescer are
# both enabled. Before this regression fix, the former disabled the delay
# outright and the latter could publish after its shorter fixed quiet window.
delay_root="$test_root/latest-motion-update-delay"
mkdir -p "$delay_root"
socket="$delay_root/frame.sock"
pid_file="$delay_root/displayd.pid"
ink_socket="$delay_root/ink.sock"
metrics_file="$delay_root/display-metrics.json"
mode_file="$delay_root/display-mode"
tuning_file="$delay_root/display-tuning"
touch_fifo="$delay_root/touch.fifo"
printf 'color_full_gpu_ghost\n' > "$mode_file"
printf 'update_delay_enabled=1\nupdate_delay_ns=1200000000\n' > "$tuning_file"
mkfifo "$touch_fifo"
RM_DISPLAYD_LATEST_MOTION=1 \
RM_DISPLAYD_GPU_FULL_BURST_QUIET_MS=50 \
"$displayd" --backend sim --socket "$socket" --output "$delay_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" --tuning-file "$tuning_file" \
    --touch-device "$touch_fifo" \
    >"$delay_root/stdout" 2>"$delay_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$delay_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$socket" && -S "$ink_socket" ]]
timeout 10 "$client" "$socket"
for _ in {1..150}; do
    [[ -f "$delay_root/output/updates.jsonl" ]] &&
        (( $(wc -l < "$delay_root/output/updates.jsonl") >= 1 )) && break
    sleep 0.02
done
delay_baseline_lines="$(wc -l < "$delay_root/output/updates.jsonl")"
python3 - "$touch_fifo" <<'UPDATE_DELAY_TOUCH_PY'
import struct
import sys
import time

now = time.time_ns()
seconds, nanoseconds = divmod(now, 1_000_000_000)
useconds = nanoseconds // 1_000
events = [
    (seconds, useconds, 3, 47, 0),
    (seconds, useconds, 3, 57, 21),
    (seconds, useconds, 3, 53, 810),
    (seconds, useconds, 3, 54, 1080),
    (seconds, useconds, 0, 0, 0),
    (seconds, useconds, 3, 57, -1),
    (seconds, useconds, 0, 0, 0),
]
with open(sys.argv[1], "wb", buffering=0) as output:
    for event in events:
        output.write(struct.pack("<qqHHi", *event))
UPDATE_DELAY_TOUCH_PY
delay_started_ms="$(monotonic_ms)"
RM_FRAME_DEMO_INSIDE_DELAY_MS=50 timeout 10 "$client" "$socket"
sleep 0.35
if (( $(wc -l < "$delay_root/output/updates.jsonl") != delay_baseline_lines )); then
    echo 'latest-motion/Color-clean path presented before the selected delay' >&2
    cat "$delay_root/output/updates.jsonl" >&2
    exit 1
fi
for _ in {1..150}; do
    grep -Fq '"sequence":2,"mode":' "$delay_root/output/updates.jsonl" && break
    sleep 0.02
done
grep -F '"sequence":2,"mode":' "$delay_root/output/updates.jsonl" >/dev/null
delay_elapsed_ms=$(( $(monotonic_ms) - delay_started_ms ))
if (( delay_elapsed_ms < 1000 || delay_elapsed_ms > 3000 )); then
    echo "configured update delay completed after unexpected ${delay_elapsed_ms}ms" >&2
    cat "$delay_root/output/updates.jsonl" >&2
    exit 1
fi
if (( $(wc -l < "$delay_root/output/updates.jsonl") != delay_baseline_lines + 1 )); then
    echo 'update delay did not coalesce the response into exactly one final frame' >&2
    cat "$delay_root/output/updates.jsonl" >&2
    exit 1
fi
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# Color #6's authority is the complete panel-visible RGB scene, not producer
# damage. A full-target present that only changes alpha/X must be a no-op, and a
# tiny unowned SystemUI delta must be remembered without driving a whole-panel
# waveform. The next material scene carries both changes to glass in one update.
gpu_full_idle_root="$test_root/gpu-full-idle-gate"
mkdir -p "$gpu_full_idle_root"
socket="$gpu_full_idle_root/frame.sock"
pid_file="$gpu_full_idle_root/displayd.pid"
ink_socket="$gpu_full_idle_root/ink.sock"
metrics_file="$gpu_full_idle_root/display-metrics.json"
mode_file="$gpu_full_idle_root/display-mode"
printf 'color_full_gpu_ghost\n' > "$mode_file"
RM_DISPLAYD_GPU_FULL_BURST_QUIET_MS=50 \
RM_DISPLAYD_GPU_FULL_IDLE_MAX_CHANGED_PIXELS=100 \
"$displayd" --backend sim --socket "$socket" \
    --output "$gpu_full_idle_root/output" --pid-file "$pid_file" \
    --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" \
    >"$gpu_full_idle_root/stdout" 2>"$gpu_full_idle_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$gpu_full_idle_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
[[ -S "$socket" && -S "$ink_socket" ]]
RM_LAUNCH_TEST_GPU_FULL_IDLE=1 timeout 10 "$launch_client" "$socket"
for _ in {1..150}; do
    [[ -f "$gpu_full_idle_root/output/updates.jsonl" ]] &&
        grep -Fq '"sequence":4,"mode":"color-full"' \
            "$gpu_full_idle_root/output/updates.jsonl" && break
    sleep 0.02
done
grep -F '"sequence":1,"mode":"color-full"' \
    "$gpu_full_idle_root/output/updates.jsonl" >/dev/null
grep -F '"sequence":4,"mode":"color-full"' \
    "$gpu_full_idle_root/output/updates.jsonl" >/dev/null
grep -F '"sequence":3,"mode":"mono-quality","refreshOnly":false,"damage":[[100,100,8,8]]' \
    "$gpu_full_idle_root/output/updates.jsonl" >/dev/null
if grep -Fq '"sequence":2,"mode":' \
        "$gpu_full_idle_root/output/updates.jsonl"; then
    echo "Color clean drove the panel for invisible alpha/X churn" >&2
    cat "$gpu_full_idle_root/output/updates.jsonl" >&2
    cat "$gpu_full_idle_root/stderr" >&2
    exit 1
fi
if [[ $(wc -l < "$gpu_full_idle_root/output/updates.jsonl") -ne 3 ]]; then
    echo "Color clean did not produce baseline, bounded clock, and material updates" >&2
    cat "$gpu_full_idle_root/output/updates.jsonl" >&2
    cat "$gpu_full_idle_root/stderr" >&2
    exit 1
fi
grep -F 'color #6 exact small partial: rgb_changed_pixels=64 damage_pixels=64 damage_rects=1' \
    "$gpu_full_idle_root/stderr" >/dev/null
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=
python3 - "$metrics_file" <<'PY'
import json
import pathlib
import sys

gate = json.loads(pathlib.Path(sys.argv[1]).read_text())["sceneGate"]
assert gate["compares"] == 4, gate
assert gate["identical"] == 1, gate
assert gate["idleSmallSuppressed"] == 0, gate
assert gate["smallPartial"] == 1, gate
assert gate["admitted"] == 2, gate
assert gate["ignoredByteChangedPixels"] == 1620 * 2160, gate
assert gate["maximumRgbDelta"] >= 0x50, gate
PY

# The combined GhostControl actuator remains reachable as a named panel
# diagnostic, and selecting it is announced so a forgotten drop-in cannot hide.
gpu_full_diag_root="$test_root/gpu-full-diagnostic"
mkdir -p "$gpu_full_diag_root"
socket="$gpu_full_diag_root/frame.sock"
pid_file="$gpu_full_diag_root/displayd.pid"
ink_socket="$gpu_full_diag_root/ink.sock"
mode_file="$gpu_full_diag_root/display-mode"
printf 'color_full_gpu_ghost\n' > "$mode_file"
RM_DISPLAYD_GPU_GHOST_CLEANUP=bleach+color \
"$displayd" --backend sim --socket "$socket" --output "$gpu_full_diag_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --mode-file "$mode_file" \
    >"$gpu_full_diag_root/stdout" 2>"$gpu_full_diag_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$gpu_full_diag_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
timeout 10 "$client" "$socket"
for _ in {1..150}; do
    grep -Fq 'full refresh applied' "$gpu_full_diag_root/stderr" && break
    sleep 0.02
done
grep -F 'colour #6 cleanup actuator: diagnostic override ghost-bleach-then-color-full' \
    "$gpu_full_diag_root/stderr" >/dev/null
grep -F 'requested_cleanup=ghost-bleach-then-color-full applied_cleanup=ghost-bleach-then-color-full' \
    "$gpu_full_diag_root/stderr" >/dev/null
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

# Color #6 scrolls on the same interaction policy as every other colour mode:
# the drag is deposited with the fast waveform and the exact tail requalifies
# exactly the region that was flattened. Cancelling motion outright - the old
# behaviour - left a drag with nothing on the glass until the finger stopped,
# and then cleaned the whole panel.
gpu_scroll_root="$test_root/gpu-full-scroll"
mkdir -p "$gpu_scroll_root"
socket="$gpu_scroll_root/frame.sock"
pid_file="$gpu_scroll_root/displayd.pid"
ink_socket="$gpu_scroll_root/ink.sock"
metrics_file="$gpu_scroll_root/display-metrics.json"
mode_file="$gpu_scroll_root/display-mode"
touch_fifo="$gpu_scroll_root/touch.fifo"
motion_ready="$gpu_scroll_root/android-ready"
mkfifo "$touch_fifo"
touch "$motion_ready"
printf 'color_full_gpu_ghost\nactivity_generation=11\ncold_start=1\n' > "$mode_file"
RM_DISPLAYD_LATEST_MOTION=1 \
RM_DISPLAYD_MOTION_READY_FILE="$motion_ready" \
"$displayd" --backend sim --socket "$socket" --output "$gpu_scroll_root/output" \
    --pid-file "$pid_file" --ink-socket "$ink_socket" --socket-uid "$(id -u)" \
    --socket-gid "$(id -g)" --metrics-file "$metrics_file" \
    --mode-file "$mode_file" --touch-device "$touch_fifo" \
    >"$gpu_scroll_root/stdout" 2>"$gpu_scroll_root/stderr" &
daemon_pid=$!
for _ in {1..500}; do
    [[ -S "$socket" && -S "$ink_socket" ]] && break
    kill -0 "$daemon_pid" 2>/dev/null || {
        cat "$gpu_scroll_root/stderr" >&2
        exit 1
    }
    sleep 0.02
done
scroll_primed="$gpu_scroll_root/primed"
scroll_drag_release="$gpu_scroll_root/drag-release"
scroll_fast_sent="$gpu_scroll_root/fast-sent"
scroll_lift_release="$gpu_scroll_root/lift-release"
timeout 10 "$scroll_client" "$socket" "$scroll_primed" "$scroll_drag_release" \
    "$scroll_fast_sent" "$scroll_lift_release" &
launch_client_pid=$!
for _ in {1..150}; do
    [[ -f "$scroll_primed" ]] && break
    sleep 0.02
done
[[ -f "$scroll_primed" ]]
python3 - "$touch_fifo" <<'TOUCH_DRAG_PY'
import struct
import sys

events = [
    (3, 0x2f, 0),
    (3, 0x35, 100),
    (3, 0x36, 100),
    (3, 0x39, 1),
    (0, 0, 0),
    (3, 0x35, 500),
    (3, 0x36, 100),
    (0, 0, 0),
]
with open(sys.argv[1], "wb", buffering=0) as stream:
    for event_type, code, value in events:
        stream.write(struct.pack("@llHHi", 0, 0, event_type, code, value))
TOUCH_DRAG_PY
sleep 0.1
touch "$scroll_drag_release"
for _ in {1..150}; do
    [[ -f "$scroll_fast_sent" ]] && break
    sleep 0.02
done
[[ -f "$scroll_fast_sent" ]]
for _ in {1..150}; do
    grep -Fq '"sequence":101,"mode":"mono-fast"' \
        "$gpu_scroll_root/output/updates.jsonl" && break
    sleep 0.02
done
if ! grep -F '"sequence":101,"mode":"mono-fast","refreshOnly":false' \
    "$gpu_scroll_root/output/updates.jsonl" >/dev/null; then
    echo "Color #6 did not deposit the drag with the fast waveform" >&2
    cat "$gpu_scroll_root/output/updates.jsonl" >&2
    cat "$gpu_scroll_root/stderr" >&2
    exit 1
fi
python3 - "$touch_fifo" <<'TOUCH_LIFT_PY'
import struct
import sys

with open(sys.argv[1], "wb", buffering=0) as stream:
    stream.write(struct.pack("@llHHi", 0, 0, 3, 0x39, -1))
    stream.write(struct.pack("@llHHi", 0, 0, 0, 0, 0))
TOUCH_LIFT_PY
sleep 0.1
touch "$scroll_lift_release"
wait "$launch_client_pid"
launch_client_pid=
# The gesture ends in the clean this mode exists for: the fast waveform that
# carried the drag is exactly what leaves pigment behind. One clean, not one
# per scroll frame, and not a bounded pass that leaves the residue in place.
for _ in {1..250}; do
    grep -Fq '"sequence":102,"mode":"color-full"' \
        "$gpu_scroll_root/output/updates.jsonl" && break
    sleep 0.02
done
if ! grep -F '"sequence":102,"mode":"color-full","refreshOnly":false' \
    "$gpu_scroll_root/output/updates.jsonl" >/dev/null; then
    echo "Color #6 scroll did not finish with its whole-panel clean" >&2
    cat "$gpu_scroll_root/output/updates.jsonl" >&2
    cat "$gpu_scroll_root/stderr" >&2
    exit 1
fi
scroll_cleans="$(grep -Fc '"mode":"color-full"' \
    "$gpu_scroll_root/output/updates.jsonl")"
if (( scroll_cleans != 1 )); then
    echo "Color #6 scroll produced $scroll_cleans whole-panel cleans (want one)" >&2
    cat "$gpu_scroll_root/output/updates.jsonl" >&2
    cat "$gpu_scroll_root/stderr" >&2
    exit 1
fi
kill -TERM "$daemon_pid"
timeout 2 tail --sleep-interval=0.05 --pid="$daemon_pid" -f /dev/null
wait "$daemon_pid"
daemon_pid=

echo "Display daemon simulator smoke test passed"
