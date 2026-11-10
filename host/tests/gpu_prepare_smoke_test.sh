#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="${1:?usage: gpu_prepare_smoke_test.sh PATH_TO_GPU_PREPARE}"
display_unit="$(dirname "$0")/../../packaging/rootfs/usr/lib/systemd/system/rm-android-displayd.service"
# Keep the production default tied to the endpoint actually published by
# displayd; fixture overrides otherwise conceal a stale runtime-directory path.
python3 - "$helper" "$display_unit" <<'PY'
import pathlib
import re
import shlex
import sys
helper, unit = map(pathlib.Path, sys.argv[1:])
default = re.search(r'display_socket="\$\{RM_GPU_DISPLAY_SOCKET:-([^}]+)\}"',
                    helper.read_text()).group(1)
command = next(line.removeprefix("ExecStart=") for line in unit.read_text().splitlines()
               if line.startswith("ExecStart="))
arguments = shlex.split(command)
assert default == arguments[arguments.index("--socket") + 1], \
    "GPU readiness must check displayd's published frame socket"
PY
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

run_root="$scratch/run"
export RM_GPU_DISPLAY_SOCKET="$run_root/frame.sock"
host_dri="$scratch/dev/dri"
sys_drm="$scratch/sys/class/drm"
sys_modules="$scratch/sys/module"
drivers="$scratch/sys/drivers"
devices="$scratch/sys/devices"
stubs="$scratch/bin"
mkdir -p "$run_root" "$host_dri" "$sys_drm/card0" \
    "$sys_drm/card0-LVDS-1" "$sys_drm/renderD128" "$sys_modules" \
    "$drivers/imx-drm" "$drivers/etnaviv" "$devices/display" "$devices/display2" \
    "$devices/gpu" "$stubs"
ln -s "$devices/display" "$sys_drm/card0/device"
ln -s "$drivers/imx-drm" "$devices/display/driver"
ln -s "$drivers/imx-drm" "$devices/display2/driver"
ln -s "$devices/gpu" "$sys_drm/renderD128/device"
ln -s "$drivers/etnaviv" "$devices/gpu/driver"
printf '226:128\n' > "$sys_drm/renderD128/dev"
: > "$host_dri/renderD128"
# gpu-prepare accepts a regular endpoint only under its explicit test gate.
# The PID still has to name a live process, mirroring displayd's readiness
# publication without requiring a second Unix-socket fixture here.
: > "$run_root/frame.sock"
printf '%s\n' "$$" > "$run_root/displayd.pid"

cat > "$stubs/modprobe" <<'STUB'
#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" == -r && "${2:-}" == etnaviv ]]; then
    rm -rf -- "$RM_GPU_SYS_MODULE_ROOT/etnaviv"
    exit 0
fi
[[ "${1:-}" == etnaviv ]]
[[ "${RM_GPU_TEST_MODPROBE_FAIL:-0}" != 1 ]] || exit 1
mkdir -p "$RM_GPU_SYS_MODULE_ROOT/etnaviv/parameters"
if [[ "${RM_GPU_TEST_CACHE_SYNC:-Y}" != missing ]]; then
    printf '%s\n' "${RM_GPU_TEST_CACHE_SYNC:-Y}" > \
        "$RM_GPU_SYS_MODULE_ROOT/etnaviv/parameters/dmabuf_cache_sync"
fi
if [[ "${RM_GPU_TEST_MUTATE_CARD:-0}" == 1 ]]; then
    rm -f -- "$RM_GPU_SYS_CLASS_DRM/card0/device"
    ln -s "$RM_GPU_TEST_ALT_CARD" "$RM_GPU_SYS_CLASS_DRM/card0/device"
fi
STUB
cat > "$stubs/systemctl" <<'STUB'
#!/usr/bin/env bash
[[ "$*" == 'is-active --quiet rm-android-displayd.service' ]]
STUB
cat > "$stubs/mknod" <<'STUB'
#!/usr/bin/env bash
: > "$1"
STUB
chmod 0755 "$stubs/modprobe" "$stubs/systemctl" "$stubs/mknod"

run_helper() {
    env PATH="$stubs:$PATH" \
        RM_GPU_RUN_ROOT="$run_root" \
        RM_GPU_DRI_ROOT="$host_dri" \
        RM_GPU_SYS_CLASS_DRM="$sys_drm" \
        RM_GPU_SYS_MODULE_ROOT="$sys_modules" \
        RM_GPU_TEST_ALLOW_REGULAR_NODES=1 \
        RM_GPU_DISPLAY_WAIT_S="${RM_GPU_DISPLAY_WAIT_S:-0}" \
        RM_GPU_TEST_MODPROBE_FAIL="${RM_GPU_TEST_MODPROBE_FAIL:-0}" \
        RM_GPU_TEST_MUTATE_CARD="${RM_GPU_TEST_MUTATE_CARD:-0}" \
        RM_GPU_TEST_CACHE_SYNC="${RM_GPU_TEST_CACHE_SYNC:-Y}" \
        RM_GPU_TEST_ALT_CARD="$devices/display2" \
        RM_ANDROID_GPU_MODE="$1" \
        "$helper" "$2"
}

run_helper hardware start
grep -Fxq 'selected=hardware' "$run_root/gpu-status"
grep -Fxq 'reason=ready' "$run_root/gpu-status"
grep -Fxq 'driver=etnaviv' "$run_root/gpu-status"
grep -Fxq 'card0_driver=imx-drm' "$run_root/gpu-status"
[[ -f "$run_root/dri/renderD128" && ! -e "$run_root/dri/card0" ]]
[[ -f "$run_root/etnaviv-owned" && -d "$sys_modules/etnaviv" ]]

run_helper hardware stop
grep -Fxq 'selected=stopped' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$run_root/etnaviv-owned" ]]
[[ ! -e "$sys_modules/etnaviv" ]]

# Cached direct transport must never start with an older exporter that lacks
# DMA-BUF CPU cache maintenance, nor when that capability was disabled.
for cache_sync_case in missing N; do
    if RM_GPU_TEST_CACHE_SYNC="$cache_sync_case" run_helper hardware start; then
        echo "hardware-required mode accepted dma-buf cache sync: $cache_sync_case" >&2
        exit 1
    fi
    grep -Fxq 'selected=failed' "$run_root/gpu-status"
    if [[ "$cache_sync_case" == missing ]]; then
        grep -Fxq 'reason=dmabuf-cache-sync-missing' "$run_root/gpu-status"
    else
        grep -Fxq 'reason=dmabuf-cache-sync-disabled' "$run_root/gpu-status"
    fi
    [[ ! -e "$run_root/dri/renderD128" && ! -e "$sys_modules/etnaviv" ]]
done

run_helper software start
grep -Fxq 'selected=software' "$run_root/gpu-status"
grep -Fxq 'reason=configured-software' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$sys_modules/etnaviv" ]]

# A failed module load must refuse the Android start and leave an actionable
# reason, not silently select software or retain a half-created device tree.
if RM_GPU_TEST_MODPROBE_FAIL=1 run_helper hardware start; then
    echo 'hardware-required mode accepted a failed module load' >&2
    exit 1
fi
grep -Fxq 'selected=failed' "$run_root/gpu-status"
grep -Fxq 'reason=module-load-failed' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$sys_modules/etnaviv" ]]

# Replacing card0 with another imx-drm device during probe is still a failed
# ownership invariant even though the driver name alone looks healthy.
if RM_GPU_TEST_MUTATE_CARD=1 run_helper hardware start; then
    echo 'hardware-required mode accepted changed card0 ownership' >&2
    exit 1
fi
grep -Fxq 'selected=failed' "$run_root/gpu-status"
grep -Fxq 'reason=card0-changed-after-load' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$sys_modules/etnaviv" ]]
rm -f "$sys_drm/card0/device"
ln -s "$devices/display" "$sys_drm/card0/device"

# Ambiguous publication must fail closed. The guest may never inherit an
# arbitrary first render node or boot a software renderer if the host DRM
# topology differs from what was reviewed.
mkdir -p "$sys_drm/renderD129"
ln -s "$devices/gpu" "$sys_drm/renderD129/device"
printf '226:129\n' > "$sys_drm/renderD129/dev"
: > "$host_dri/renderD129"
if run_helper hardware start; then
    echo 'hardware-required mode accepted ambiguous render nodes' >&2
    exit 1
fi
grep -Fxq 'selected=failed' "$run_root/gpu-status"
grep -Fxq 'reason=render-node-count' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$run_root/dri/renderD129" ]]
[[ ! -e "$sys_modules/etnaviv" ]]
rm -f "$host_dri/renderD129" "$sys_drm/renderD129/device" \
    "$sys_drm/renderD129/dev"
rmdir "$sys_drm/renderD129"

# The service-ready endpoint, not a racy connector name, gates probing. A
# missing endpoint must refuse Android and leave neither a node nor a module.
rm -f "$run_root/frame.sock"
if run_helper hardware start; then
    echo 'hardware-required mode accepted an unready display service' >&2
    exit 1
fi
grep -Fxq 'selected=failed' "$run_root/gpu-status"
grep -Fxq 'reason=display-socket-not-ready' "$run_root/gpu-status"
[[ ! -e "$run_root/dri/renderD128" && ! -e "$sys_modules/etnaviv" ]]

# The bounded retry window still fails closed when readiness never arrives.
if RM_GPU_DISPLAY_WAIT_S=1 run_helper hardware start; then
    echo 'hardware-required mode fell through after its retry window' >&2
    exit 1
fi
grep -Fxq 'selected=failed' "$run_root/gpu-status"
grep -Fxq 'reason=display-socket-not-ready' "$run_root/gpu-status"

# But if the display becomes ready during the wait, the gate must proceed to
# hardware instead of losing the cold-boot race.
( sleep 0.4; : > "$run_root/frame.sock" ) &
ready_pid=$!
RM_GPU_DISPLAY_WAIT_S=5 run_helper hardware start
wait "$ready_pid" 2>/dev/null || true
grep -Fxq 'selected=hardware' "$run_root/gpu-status"
grep -Fxq 'reason=ready' "$run_root/gpu-status"
[[ -f "$run_root/dri/renderD128" ]]

# The OCI bind source itself fails closed if replaced by a symlink; retrying
# must never risk following an attacker-controlled path to a primary node.
unsafe_run="$scratch/unsafe-run"
mkdir -p "$unsafe_run"
ln -s "$host_dri" "$unsafe_run/dri"
if env PATH="$stubs:$PATH" \
        RM_GPU_RUN_ROOT="$unsafe_run" \
        RM_GPU_DRI_ROOT="$host_dri" \
        RM_GPU_SYS_CLASS_DRM="$sys_drm" \
        RM_GPU_SYS_MODULE_ROOT="$sys_modules" \
        RM_GPU_TEST_ALLOW_REGULAR_NODES=1 \
        RM_ANDROID_GPU_MODE=hardware \
        "$helper" start; then
    echo 'unsafe curated DRM symlink was accepted' >&2
    exit 1
fi

echo 'GPU runtime gate smoke test passed'
