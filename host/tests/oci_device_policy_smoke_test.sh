#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="$1"
template="$2"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

runtime="$work/runtime"
private="$work/private"
mkdir -p "$runtime/dri"

# Software mode deliberately substitutes the already-authorized DMA heap for
# the unused GPU sentinel. A common character device is sufficient to verify
# deterministic replacement without requiring privileged mknod in CI.
common=/dev/null
# The build host's own cgroup layout must not decide what this test renders.
RM_OCI_CGROUP_LAYOUT=legacy \
RM_ANDROID_GPU_MODE=software \
RM_ANDROID_WIDTH=954 \
RM_ANDROID_HEIGHT=1696 \
RM_ANDROID_DPI=264 \
RM_ANDROID_FPS=15 \
RM_OCI_BOOT_STATE_SYSFS_DIR=/sys/devices/platform/lpgpr \
RM_OCI_POLICY_TEMPLATE="$template" \
RM_OCI_POLICY_PRIVATE_ROOT="$private" \
RM_OCI_POLICY_RUNTIME_ROOT="$runtime" \
RM_OCI_BINDER_DEVICE="$common" \
RM_OCI_HWBINDER_DEVICE="$common" \
RM_OCI_VNDBINDER_DEVICE="$common" \
RM_OCI_FUSE_DEVICE="$common" \
RM_OCI_FENCE_DEVICE="$common" \
RM_OCI_UHID_DEVICE="$common" \
RM_OCI_HALL_DEVICE=/dev/zero \
RM_OCI_MARKER_DEVICE=/dev/full \
RM_OCI_TOUCH_DEVICE=/dev/random \
RM_OCI_DMA_HEAP_DEVICE="$common" \
    "$helper"

output="$private/oci/config.json"
[[ -f "$output" && ! -L "$output" ]]
python3 -m json.tool "$output" >/dev/null
[[ "$(stat -c '%a' "$private")" == 700 ]]
[[ "$(stat -c '%a' "$output")" == 600 ]]
! grep -Eq '65(00[1-9]|01[0-2]|10[1-9]|11[0-2])' "$output"
! grep -Eq '"major": (10|13|226)(,|$)' "$output"
python3 - "$output" <<'PY'
import json
import os
import pathlib
import sys

config = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
required = {
    "androidboot.redroid_width=954",
    "androidboot.redroid_height=1696",
    "androidboot.redroid_dpi=264",
    "androidboot.redroid_fps=15",
    "androidboot.redroid_gpu_mode=software",
}
if not required.issubset(config["process"]["args"]):
    raise SystemExit("OCI helper did not normalize the target boot arguments")
masked = config["linux"].get("maskedPaths", [])
if "/sys/devices/platform/lpgpr" not in masked or \
        "@RM_BOOT_STATE_SYSFS_DIR@" in masked:
    raise SystemExit("OCI helper did not resolve the boot-state sysfs mask")
required_caps = {
    "CAP_AUDIT_CONTROL", "CAP_BLOCK_SUSPEND", "CAP_SYSLOG", "CAP_SYS_PTRACE",
}
for scope, available in config["process"]["capabilities"].items():
    missing = required_caps - set(available)
    if missing:
        raise SystemExit(f"OCI helper omits Android service capabilities in {scope}: {missing}")
denied = {
    name
    for entry in config["linux"].get("seccomp", {}).get("syscalls", [])
    if entry.get("action") != "SCMP_ACT_ALLOW"
    for name in entry.get("names", [])
}
if "syslog" in denied:
    raise SystemExit("OCI helper denies logd's klogctl syscall")

# Android EventHub opens evdev devices O_RDWR. Keep distinct stand-in device
# numbers here so this test catches an accidental read-only input allowlist,
# rather than merely proving that the template's sentinels were replaced.
rules = config["linux"]["resources"]["devices"]
effective = {
    (entry.get("major"), entry.get("minor"), entry.get("access"))
    for entry in rules
    if entry.get("allow") is True
}
for path in ("/dev/zero", "/dev/full", "/dev/random"):
    device = os.stat(path).st_rdev
    expected = (os.major(device), os.minor(device), "rw")
    if expected not in effective:
        raise SystemExit(f"OCI helper made Android input read-only: {path}")
PY

# Host cgroup layouts. Stock up to 3.28 keeps the reviewed v1 resource block
# byte for byte; a unified v2 host gets an explicit container cgroup inside the
# delegated service cgroup, loses only the two v1-only memory knobs, and gets
# the cgroup tree writable but confined to that cgroup, because Android's init
# cannot start a service without creating its process group there.
render_layout() {
    local private="$1"
    shift
    env "$@" \
        RM_ANDROID_GPU_MODE=software RM_ANDROID_WIDTH=954 RM_ANDROID_HEIGHT=1696 \
        RM_ANDROID_DPI=264 RM_ANDROID_FPS=15 \
        RM_OCI_BOOT_STATE_SYSFS_DIR=/sys/devices/platform/lpgpr \
        RM_OCI_POLICY_TEMPLATE="$template" \
        RM_OCI_POLICY_PRIVATE_ROOT="$private" \
        RM_OCI_POLICY_RUNTIME_ROOT="$runtime" \
        RM_OCI_BINDER_DEVICE="$common" RM_OCI_HWBINDER_DEVICE="$common" \
        RM_OCI_VNDBINDER_DEVICE="$common" RM_OCI_FUSE_DEVICE="$common" \
        RM_OCI_FENCE_DEVICE="$common" RM_OCI_UHID_DEVICE="$common" \
        RM_OCI_HALL_DEVICE=/dev/zero RM_OCI_MARKER_DEVICE=/dev/full \
        RM_OCI_TOUCH_DEVICE=/dev/random RM_OCI_DMA_HEAP_DEVICE="$common" \
        "$helper" 2>/dev/null
}
mkdir -p "$work/cgroup-v1-root" "$work/cgroup-v2-root"
: > "$work/cgroup-v2-root/cgroup.controllers"
render_layout "$work/unified" RM_OCI_CGROUP_LAYOUT=unified
render_layout "$work/auto-v1" RM_OCI_CGROUP_ROOT="$work/cgroup-v1-root"
render_layout "$work/auto-v2" RM_OCI_CGROUP_ROOT="$work/cgroup-v2-root"
cmp "$output" "$work/auto-v1/oci/config.json"
cmp "$work/unified/oci/config.json" "$work/auto-v2/oci/config.json"
python3 - "$output" "$work/unified/oci/config.json" <<'PY'
import copy
import json
import pathlib
import sys

legacy, unified = (json.loads(pathlib.Path(path).read_text(encoding="utf-8")) for path in sys.argv[1:3])
if "cgroupsPath" in legacy["linux"]:
    raise SystemExit("legacy cgroup layout must keep runc's default container path")
memory = legacy["linux"]["resources"]["memory"]
if set(memory) != {"limit", "reservation", "swap", "swappiness"}:
    raise SystemExit("legacy cgroup layout lost a reviewed memory setting")
if unified["linux"].get("cgroupsPath") != "/system.slice/rm-android-container.service/rm-android":
    raise SystemExit("unified cgroup layout does not place the container in the delegated service cgroup")
if unified["linux"]["resources"]["memory"] != {"limit": memory["limit"], "swap": memory["swap"]}:
    raise SystemExit("unified cgroup layout must keep exactly the hard memory and memory+swap caps")


def cgroup_mounts(config):
    return [mount for mount in config["mounts"] if mount["destination"] == "/sys/fs/cgroup"]


def namespaces(config):
    return [entry["type"] for entry in config["linux"]["namespaces"]]


# The v1 layout keeps the read-only mount and no cgroup namespace: there
# Android mounts the v2 tree itself.
(legacy_mount,) = cgroup_mounts(legacy)
if "ro" not in legacy_mount["options"] or "cgroup" in namespaces(legacy):
    raise SystemExit("legacy cgroup layout must keep the read-only cgroup mount without a cgroup namespace")
# On a unified host Android's init creates its process groups in the mounted
# tree, so it must be writable, and only ever together with the namespace that
# confines it to the container's own cgroup.
(unified_mount,) = cgroup_mounts(unified)
if "ro" in unified_mount["options"] or "rw" in unified_mount["options"]:
    raise SystemExit("unified cgroup layout must mount the cgroup tree writable by dropping ro")
if unified_mount["options"] != [option for option in legacy_mount["options"] if option != "ro"]:
    raise SystemExit("unified cgroup layout changed more of the cgroup mount than its ro option")
if namespaces(unified).count("cgroup") != 1:
    raise SystemExit("unified cgroup layout must confine the writable cgroup tree with one cgroup namespace")
if sorted(namespaces(unified)) != sorted(namespaces(legacy) + ["cgroup"]):
    raise SystemExit("unified cgroup layout changed another namespace")
# Nothing else may differ: same devices, CPU weight, PID limit, mounts, seccomp.
expected = copy.deepcopy(legacy)
expected["linux"]["cgroupsPath"] = unified["linux"]["cgroupsPath"]
expected["linux"]["resources"]["memory"] = unified["linux"]["resources"]["memory"]
expected["linux"]["namespaces"] = unified["linux"]["namespaces"]
cgroup_mounts(expected)[0]["options"] = unified_mount["options"]
if expected != unified:
    raise SystemExit("unified cgroup layout changed more than the cgroup contract")
PY
if render_layout "$work/bad-layout" RM_OCI_CGROUP_LAYOUT=hybrid; then
    echo "OCI helper accepted an unknown cgroup layout" >&2
    exit 1
fi
if render_layout "$work/bad-path" RM_OCI_CGROUP_LAYOUT=unified \
        RM_OCI_UNIFIED_CGROUP_PATH='/system.slice/x", "y": "z'; then
    echo "OCI helper accepted an unsafe unified cgroup path" >&2
    exit 1
fi

if RM_ANDROID_GPU_MODE=hardware \
   RM_ANDROID_WIDTH=954 \
   RM_ANDROID_HEIGHT=1696 \
   RM_ANDROID_DPI=264 \
   RM_ANDROID_FPS=15 \
   RM_OCI_BOOT_STATE_SYSFS_DIR=/sys/devices/platform/lpgpr \
   RM_OCI_POLICY_TEMPLATE="$template" \
   RM_OCI_POLICY_PRIVATE_ROOT="$work/fail-private" \
   RM_OCI_POLICY_RUNTIME_ROOT="$runtime" \
   "$helper" 2>/dev/null; then
    echo "hardware policy accepted a missing curated render node" >&2
    exit 1
fi

echo 'OCI exact-device policy smoke test passed'
