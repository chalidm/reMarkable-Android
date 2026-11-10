#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Fail-closed legacy host orchestrator for a Paper Pro installation session.

Nothing runs implicitly. Commands that write the tablet require --execute and
an operation-specific confirmation string printed by the corresponding plan
command. The implementation never addresses eMMC bootloader partitions,
repartitions storage, or writes the currently mounted stock root.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from typing import BinaryIO

HOST_PATTERN = re.compile(r"^[A-Za-z0-9_.:@%+-]+$")
RUNTIME_CHANNEL_PATTERN = re.compile(r"^[a-z0-9][a-z0-9._-]*$")
BLOCK_PATTERN = re.compile(r"^/dev/mmcblk([0-9]+)p([23])$")
SLOT_FOR_PARTITION = {2: "a", 3: "b"}


CONFIG_ROOT = pathlib.Path(__file__).resolve().parents[1] / "config"


def read_settings(path: pathlib.Path) -> dict[str, str]:
    """Parse one flat KEY=VALUE configuration file; shell quotes are stripped."""
    settings = {}
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        if len(value) >= 2 and value[0] == value[-1] == "'":
            value = value[1:-1]
        settings[key] = value
    return settings


def stock_bases() -> tuple[list[str], str]:
    """The stock releases this source supports and the one selected now."""
    declared = read_settings(CONFIG_ROOT / "stock-bases.env")
    bases = declared.get("RM_STOCK_BASES", "").split()
    selected = os.environ.get("RM_STOCK_BASE") or declared.get("RM_STOCK_BASE_DEFAULT", "")
    if not bases or selected not in bases:
        raise RuntimeError(f"unsupported RM_STOCK_BASE {selected!r}; supported: {bases}")
    return bases, selected


def target_setting(name: str, stock_base: str | None = None) -> str:
    # This older developer CLI contains Ferrari-specific Falcon boot and
    # recovery transactions.  The public Rust installer is the dual-device
    # entry point; do not let RM_TARGET silently make this tool consume a
    # Chiappa payload while retaining Ferrari boot semantics.
    sources = [CONFIG_ROOT / "targets" / "ferrari.env",
               CONFIG_ROOT / "stock" / f"ferrari-{stock_base or stock_bases()[1]}.env"]
    for source in sources:
        value = read_settings(source).get(name)
        if value is not None:
            if not value:
                raise RuntimeError(f"empty {name} in {source}")
            return value
    raise RuntimeError(f"missing {name} in {' or '.join(map(str, sources))}")


# The ABI the Android host inherits: the base template's OS, kernel and Quill
# library for the selected stock base (RM_STOCK_BASE, default the newest).
# device-snapshot/<base>/ferrari mirrors exactly this release and
# verify-build.sh asserts the three against it.
SUPPORTED_OS_VERSION = target_setting("RM_STOCK_BASE_OS")
SUPPORTED_STOCK_KERNEL = target_setting("RM_STOCK_KERNEL_RELEASE")
SUPPORTED_QUILL_SHA256 = target_setting("RM_STOCK_QUILL_SHA256")

# Stock baselines this workspace has reviewed and may deploy from, mapping the
# release to its (kernel, Quill library). This is deliberately not the same as
# the build ABI above: an OTA rewrites one slot and leaves the other on the
# older stock, so the slot that stays stock - the one rmdeploy actually talks
# to - can legitimately be a different release from the base template the
# Android image was built on. Every configured stock base is reviewed by
# construction; the literal entries are earlier development baselines.
REVIEWED_STOCK_BASELINES = {
    "3.27.1.0": ("6.12.49+git-imx8mm-ferrari-g16cf2da2fda4",
                 "3800e9f3d01f40fa3f5cc96ca49bcd982471ce5b033320f8788707520c8ddd08"),
    "3.27.3.0": ("6.12.49+git-imx8mm-ferrari-g68b95e858a0a",
                   "3800e9f3d01f40fa3f5cc96ca49bcd982471ce5b033320f8788707520c8ddd08"),
    "3.28.0.164": ("6.12.49+git-imx8mm-ferrari-gf4c2ab7040e8",
                    "3f76b7db328f7e16cde2d360ebe4a1db043a113cd2386d4c995cc4d25a0eeaec"),
    # Stable stock verified on development hardware after a factory reset.
    # 3.28.0.169 retains the reviewed 3.28 Quill ABI but carries the
    # later production kernel below. It is a valid deployment/recovery host;
    # the Android image's build ABI remains independently pinned above.
    "3.28.0.169": ("6.12.49+git-imx8mm-ferrari-g2418a6dae57b",
                   "3f76b7db328f7e16cde2d360ebe4a1db043a113cd2386d4c995cc4d25a0eeaec"),
}
for _stock_base in stock_bases()[0]:
    REVIEWED_STOCK_BASELINES[_stock_base] = (
        target_setting("RM_STOCK_KERNEL_RELEASE", _stock_base),
        target_setting("RM_STOCK_QUILL_SHA256", _stock_base),
    )
del _stock_base

ANDROID_DATA_BYTES = int(target_setting("RM_ANDROID_DATA_BYTES"))
DEFAULT_RUNTIME_CHANNEL = target_setting("RM_ANDROID_RUNTIME_CHANNEL")
if not RUNTIME_CHANNEL_PATTERN.fullmatch(DEFAULT_RUNTIME_CHANNEL):
    raise RuntimeError("invalid RM_ANDROID_RUNTIME_CHANNEL in config/targets/ferrari.env")

BOOT_TRANSACTION_SCRIPT = r'''
set -eu
device="$1"
root_state="$2"
stock_slot="$3"
android_slot="$4"
select_confirmation="$5"
error_path="$6"
tool_hash="$7"
restore_confirmation="$8"
boot_flow_path="$9"
sleep_units="sleep.target suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target"
armed=0
counter_armed=0
original_error_count=
watchdog_pid=
sleep_masked=0
xochitl_stopped=0

restore_stock_userspace() {
    if test "$sleep_masked" = 1; then
        systemctl unmask --runtime $sleep_units >/dev/null 2>&1 || :
        sleep_masked=0
    fi
    if test "$xochitl_stopped" = 1; then
        systemctl start xochitl.service >/dev/null 2>&1 || :
        xochitl_stopped=0
    fi
}
rollback() {
    trap - EXIT HUP INT TERM
    if test -n "$watchdog_pid"; then
        kill "$watchdog_pid" 2>/dev/null || :
        wait "$watchdog_pid" 2>/dev/null || :
    fi
    if test "$armed" = 1; then
        /tmp/rm-slotctl restore-running --device "$device" \
            --root-state "$root_state" --expected-selected "$android_slot" \
            --execute --confirm "$restore_confirmation"
        armed=0
    fi
    if test "$counter_armed" = 1; then
        printf '%s\n' "$original_error_count" > "$error_path" || :
        counter_armed=0
    fi
    restore_stock_userspace
}
trap rollback EXIT HUP INT TERM

test "$(sha256sum /tmp/rm-slotctl | cut -d' ' -f1)" = "$tool_hash"
test "$(tr -d '\n' < "$root_state")" = "$stock_slot"
test -w "$error_path"
test -w "$boot_flow_path"
command -v sync >/dev/null 2>&1
chmod 0700 /tmp/rm-slotctl
original_error_count="$(tr -d '\n' < "$error_path")"
case "$original_error_count" in 0|1|2|3) ;; *) exit 46 ;; esac

# Ferrari's Falcon path accepts only the cached stock FIT hash. Prevent a late
# hibernate request, stop Xochitl, sync shared data, and request one regular
# U-Boot pass so the developer-unlocked device can validate the new FIT.
systemctl mask --runtime $sleep_units >/dev/null
sleep_masked=1
systemctl stop xochitl.service
xochitl_stopped=1
if systemctl -q is-active xochitl.service; then exit 44; fi
sync
printf 'regular\n' > "$boot_flow_path"
test "$(tr -d '\n' < "$boot_flow_path")" = regular

# Arm exactly one unacknowledged first boot. The Android health service clears
# this only after the kernel, host services and framework all prove ready.
printf '2\n' > "$error_path"
test "$(tr -d '\n' < "$error_path")" = 2
counter_armed=1
/tmp/rm-slotctl select --device "$device" --root-state "$root_state" \
    --expected-current "$stock_slot" --target "$android_slot" --execute \
    --confirm "$select_confirmation"
armed=1

(
    sleep 45
    if test "$(tr -d '\n' < "$root_state")" = "$stock_slot"; then
        /tmp/rm-slotctl restore-running --device "$device" \
            --root-state "$root_state" --expected-selected "$android_slot" \
            --execute --confirm "$restore_confirmation"
        printf '%s\n' "$original_error_count" > "$error_path" || :
        systemctl unmask --runtime $sleep_units >/dev/null 2>&1 || :
        systemctl start xochitl.service >/dev/null 2>&1 || :
    fi
) </dev/null >/tmp/rmdeploy-boot-watchdog.log 2>&1 &
watchdog_pid=$!
systemctl --no-block reboot
armed=0
trap - EXIT HUP INT TERM
printf 'RMDEPLOY_REBOOT_QUEUED\n'
'''

PREPARE_STOCK_SCRIPT = r'''
set -eu
root_state="$1"
mmc_device="$2"
stock_slot="$3"
lpgpr_dir="$(dirname "$root_state")"
boot_part_path="/sys/class/block/${mmc_device#/dev/}/device/boot_part"
case "$stock_slot" in a) stock_boot_part=1 ;; b) stock_boot_part=2 ;; *) exit 40 ;; esac
test "$(tr -d '\n' < "$root_state")" = "$stock_slot"
test "$(tr -d '\n' < "$boot_part_path")" = "$stock_boot_part"
test "$(tr -d '\n' < "$lpgpr_dir/swu_applied")" = 0
initial_swu_status="$(tr -d '\n' < "$lpgpr_dir/swu_status")"
case "$initial_swu_status" in 0|1) ;; *) exit 43 ;; esac
for command in awk busctl chmod cp grep mkdir mv readlink rm sed sync systemctl tail; do
    command -v "$command" >/dev/null 2>&1 || exit 41
done

auto_config=/home/root/.config/remarkable/xochitl.conf
auto_backup="${auto_config}.pre-remarkable-android"
auto_partial="${auto_config}.remarkable-android.partial"
xochitl_stopped=0
cleanup_prepare() {
    trap - EXIT HUP INT TERM
    rm -f "$auto_partial"
    if test "$xochitl_stopped" = 1; then systemctl start xochitl.service || :; fi
}
trap cleanup_prepare EXIT HUP INT TERM
test -f "$auto_config"
if ! test -e "$auto_backup"; then cp -p "$auto_config" "$auto_backup"; fi
systemctl stop xochitl.service
xochitl_stopped=1
umask 077
test "$(grep -c '^\[General\]$' "$auto_config")" = 1
awk '
BEGIN { in_general=0; written=0 }
$0 == "[General]" { print; in_general=1; next }
in_general && /^AutoUpdate=/ {
    if (!written) print "AutoUpdate=false"
    written=1
    next
}
in_general && /^\[/ {
    if (!written) print "AutoUpdate=false"
    written=1
    in_general=0
}
{ print }
END { if (in_general && !written) print "AutoUpdate=false" }
' "$auto_config" > "$auto_partial"
chmod 0600 "$auto_partial"
mv "$auto_partial" "$auto_config"
auto_value="$(awk '
$0 == "[General]" { in_general=1; next }
in_general && /^\[/ { exit }
in_general && /^AutoUpdate=/ { sub(/^AutoUpdate=/, ""); print }
' "$auto_config")"
test "$auto_value" = false

# Use Xovi's own persistent kill switch; retain its files for recoverability.
mkdir -p /home/root/.xovi-boot
chmod 0700 /home/root/.xovi-boot
: > /home/root/.xovi-boot/disable
chmod 0600 /home/root/.xovi-boot/disable

# Slot A no longer contains the downloaded stock update. Cancel its official
# pending-reboot state before any reboot can invoke rm-apply-ota.service. When
# LPGPR is already idle the disabled manager may legitimately have no D-Bus
# owner yet (observed on 3.28); do not turn that safe, idempotent case into a
# failed preparation. The manager is started and its public idle state is
# still verified below before the runtime masks are applied.
if test "$initial_swu_status" = 1; then
    busctl call no.remarkable.update1 /no/remarkable/update1 \
        no.remarkable.update1.Manager ResetStatus >/dev/null
fi
# On the captured 3.27.1.0 Ferrari build, ResetStatus returns success while a
# pending-reboot state remains latched in LPGPR. Slot A no longer contains that
# downloaded stock image, so clear only the known value 1 through the vendor's
# root-writable sysfs ABI. With Xochitl stopped and auto-update off, restart the
# manager so it rereads LPGPR, then require its public state to become idle.
if test "$(tr -d '\n' < "$lpgpr_dir/swu_status")" = 1; then
    test -w "$lpgpr_dir/swu_status"
    printf '0\n' > "$lpgpr_dir/swu_status"
fi
test "$(tr -d '\n' < "$lpgpr_dir/swu_status")" = 0
# A repeated preparation can find the manager already stopped and runtime
# masked by the successful first pass. Keep that idle state closed; restarting
# a masked service fails, and unmasking it would reopen the updater race.
if test "$(readlink /run/systemd/system/update-engine.service 2>/dev/null || :)" = /dev/null &&
        ! systemctl -q is-active update-engine.service; then
    test "$initial_swu_status" = 0
else
    systemctl restart update-engine.service
    busctl call no.remarkable.update1 /no/remarkable/update1 \
        no.remarkable.update1.Manager ResetStatus >/dev/null
    case "$(busctl call no.remarkable.update1 /no/remarkable/update1 \
            no.remarkable.update1.Manager GetStatus)" in
        *UPDATE_STATUS_IDLE*) ;;
        *) exit 42 ;;
    esac
fi

# These masks live only in /run on stock. They close the race between this
# preparation and reboot. The Android image has its own persistent masks.
systemctl mask --runtime update-engine.service swupdate.service swupdate.socket \
    rm-apply-ota.service >/dev/null
systemctl stop update-engine.service swupdate.service swupdate.socket \
    rm-apply-ota.service
systemctl start xochitl.service
xochitl_stopped=0
systemctl -q is-active xochitl.service
for unit in update-engine.service swupdate.service swupdate.socket rm-apply-ota.service; do
    test "$(readlink "/run/systemd/system/$unit")" = /dev/null
done
sync
trap - EXIT HUP INT TERM
printf 'RMPREPARE_STOCK_READY\n'
'''

FASTBOOT_REBOOT_SCRIPT = r'''
set -eu
root_state="$1"
stock_slot="$2"
mmc_device="$3"
lpgpr_dir="$(dirname "$root_state")"
boot_part_path="/sys/class/block/${mmc_device#/dev/}/device/boot_part"
case "$stock_slot" in
    a) stock_boot_part=1 ; stock_error_path="$lpgpr_dir/roota_errcnt" ;;
    b) stock_boot_part=2 ; stock_error_path="$lpgpr_dir/rootb_errcnt" ;;
    *) exit 40 ;;
esac

# This transition changes only the volatile reboot-mode nibble. In particular,
# it invokes no slot-selection helper and writes neither selector nor root image.
test "$(tr -d '\n' < "$root_state")" = "$stock_slot"
test "$(tr -d '\n' < "$boot_part_path")" = "$stock_boot_part"
test "$(tr -d '\n' < "$stock_error_path")" = 0
test "$(tr -d '\n' < "$lpgpr_dir/secboot")" = unlocked
test "$(tr -d '\n' < "$lpgpr_dir/boot_flow")" = regular
test "$(tr -d '\n' < "$lpgpr_dir/swu_status")" = 0
test "$(tr -d '\n' < "$lpgpr_dir/swu_applied")" = 0
reboot_bin="$(command -v reboot)"
test -n "$reboot_bin"
sync
# systemd's systemctl verb accepts no positional reboot argument. Its
# argv[0]=reboot compatibility interface accepts one [ARG], records it as the
# kernel reboot parameter, and then queues the same non-blocking logind action.
"$reboot_bin" bootloader
printf 'RMDEPLOY_FASTBOOT_QUEUED\n'
'''

INVENTORY_SCRIPT = r"""
set -eu
root_state_path="$(find /sys/devices/platform -type f -name root_part -print -quit)"
test -n "$root_state_path"
lpgpr_dir="$(dirname "$root_state_path")"
root_mount_source=""
root_mount_major_minor=""
root_mount_options=""
set -f
while IFS= read -r mount_line; do
    set -- $mount_line
    test "$#" -ge 10 || continue
    test "$5" = / || continue
    root_mount_major_minor="$3"
    root_mount_options="$6"
    mount_tail="${mount_line#* - }"
    test "$mount_tail" != "$mount_line"
    set -- $mount_tail
    test "$#" -ge 3
    root_mount_source="$2"
    break
done </proc/self/mountinfo
set +f
test -n "$root_mount_source"
test -n "$root_mount_major_minor"
test -n "$root_mount_options"
root_source="$(readlink -f "$root_mount_source" 2>/dev/null || true)"
case "$root_source" in
    /dev/mmcblk*p2|/dev/mmcblk*p3) ;;
    *)
        # Ferrari's stock /proc/mounts may retain the alias /dev/root. Use the
        # kernel command-line candidate only when its sysfs major:minor exactly
        # equals the device backing the live root mount.
        root_source="$(sed -n 's/.* root=\([^ ]*\).*/\1/p' /proc/cmdline)"
        ;;
esac
case "$root_source" in /dev/mmcblk*p2|/dev/mmcblk*p3) ;; *) exit 31 ;; esac
root_device_name="${root_source#/dev/}"
test -b "$root_source"
test "$(cat "/sys/class/block/$root_device_name/dev")" = "$root_mount_major_minor"
mmc="${root_source%p?}"
mmc_name="${mmc#/dev/}"
mmc_cid_path="/sys/class/block/$mmc_name/device/cid"
test -r "$mmc_cid_path"
battery_dir=""
for candidate in /sys/class/power_supply/*; do
    if test -r "$candidate/type" && test "$(cat "$candidate/type")" = Battery; then
        battery_dir="$candidate"
        break
    fi
done
printf 'model=%s\n' "$(tr '\000' ',' </sys/firmware/devicetree/base/model)"
printf 'compatible=%s\n' "$(tr '\000' ',' </sys/firmware/devicetree/base/compatible)"
printf 'os_version=%s\n' "$(sed -n 's/^IMG_VERSION=//p' /etc/os-release | tr -d '"')"
printf 'kernel_release=%s\n' "$(uname -r)"
printf 'quill_library_sha256=%s\n' "$(sha256sum /usr/lib/plugins/scenegraph/libqsgepaper.so | cut -d' ' -f1)"
printf 'root_source=%s\n' "$root_source"
case ",$root_mount_options," in
    *,ro,*) printf 'root_read_only=yes\n' ;;
    *) printf 'root_read_only=no\n' ;;
esac
printf 'mmc_device=%s\n' "$mmc"
printf 'mmc_cid_sha256=%s\n' "$(sha256sum "$mmc_cid_path" | cut -d' ' -f1)"
printf 'root_state_path=%s\n' "$root_state_path"
printf 'running_slot=%s\n' "$(tr -d '\n' <"$root_state_path")"
printf 'secure_boot=%s\n' "$(tr -d '\n' <"$lpgpr_dir/secboot")"
printf 'root_a_errors=%s\n' "$(tr -d '\n' <"$lpgpr_dir/roota_errcnt")"
printf 'root_b_errors=%s\n' "$(tr -d '\n' <"$lpgpr_dir/rootb_errcnt")"
printf 'swu_status=%s\n' "$(tr -d '\n' <"$lpgpr_dir/swu_status")"
printf 'swu_applied=%s\n' "$(tr -d '\n' <"$lpgpr_dir/swu_applied")"
printf 'boot_flow=%s\n' "$(tr -d '\n' <"$lpgpr_dir/boot_flow")"
boot_part="$(tr -d '\n' <"/sys/class/block/$mmc_name/device/boot_part")"
case "$boot_part" in
    1) printf 'selected_slot=a\n' ;;
    2) printf 'selected_slot=b\n' ;;
    *) printf 'selected_slot=unknown\n' ;;
esac
block_bytes() {
    block_name="${1#/dev/}"
    block_sectors="$(cat "/sys/class/block/$block_name/size")"
    case "$block_sectors" in ''|*[!0-9]*) return 1 ;; esac
    printf '%s\n' "$((block_sectors * 512))"
}
printf 'root_a_bytes=%s\n' "$(block_bytes "${mmc}p2")"
printf 'root_b_bytes=%s\n' "$(block_bytes "${mmc}p3")"
is_block_mounted() {
    set -f
    block_name="${1#/dev/}"
    block_major_minor="$(cat "/sys/class/block/$block_name/dev")"
    while IFS= read -r mounted_line; do
        set -- $mounted_line
        test "$#" -ge 3 || continue
        test "$3" = "$block_major_minor" && return 0
    done </proc/self/mountinfo
    return 1
}
printf 'root_a_mounted=%s\n' "$(is_block_mounted "${mmc}p2" && echo yes || echo no)"
printf 'root_b_mounted=%s\n' "$(is_block_mounted "${mmc}p3" && echo yes || echo no)"
printf 'android_host=%s\n' "$(test -e /etc/remarkable-android/device.env && echo yes || echo no)"
auto_update="$(awk '
$0 == "[General]" { in_general=1; next }
in_general && /^\[/ { exit }
in_general && /^AutoUpdate=/ { sub(/^AutoUpdate=/, ""); print }
' /home/root/.config/remarkable/xochitl.conf 2>/dev/null | tail -n1)"
printf 'auto_update_enabled=%s\n' "$(test "$auto_update" = false && echo no || echo yes)"
printf 'xovi_autostart_present=%s\n' "$(test -e /etc/systemd/system/xovi-boot.service && echo yes || echo no)"
printf 'xovi_kill_switch=%s\n' "$(test -e /home/root/.xovi-boot/disable && echo yes || echo no)"
set -- $(df -Pk /home | tail -n1)
test "$#" -ge 4
case "$4" in ''|*[!0-9]*) exit 34 ;; esac
printf 'home_free_bytes=%s\n' "$(( $4 * 1024 ))"
reusable_data=/home/root/.local/share/remarkable-android/android13/android-data.ext4
reusable_data_channel=
reusable_data_bytes=0
if test -f "$reusable_data"; then
    reusable_data_stat="$(stat -c '%s:%u:%g:%a' "$reusable_data" 2>/dev/null || true)"
    case "$reusable_data_stat" in
        *:0:0:600)
            reusable_data_bytes="${reusable_data_stat%%:*}"
            case "$reusable_data_bytes" in
                ''|*[!0-9]*) reusable_data_bytes=0 ;;
                *) reusable_data_channel=android13 ;;
            esac
            ;;
    esac
fi
printf 'reusable_android_data_channel=%s\n' "$reusable_data_channel"
printf 'reusable_android_data_bytes=%s\n' "$reusable_data_bytes"
for command in ip modprobe mount sysctl wpa_cli systemctl dd sha256sum readlink stat sync; do
    printf 'command_%s=%s\n' "$command" "$(command -v "$command" >/dev/null && echo yes || echo no)"
done
if test -n "$battery_dir"; then
    printf 'battery_capacity=%s\n' "$(cat "$battery_dir/capacity")"
    printf 'battery_status=%s\n' "$(cat "$battery_dir/status")"
else
    printf 'battery_capacity=-1\n'
    printf 'battery_status=unknown\n'
fi
"""


class DeploymentError(RuntimeError):
    pass


@dataclasses.dataclass(frozen=True)
class Inventory:
    host: str
    captured_at: int
    model: str
    compatible: str
    os_version: str
    kernel_release: str
    quill_library_sha256: str
    root_source: str
    root_read_only: bool
    mmc_device: str
    mmc_cid_sha256: str
    root_state_path: str
    running_slot: str
    secure_boot: str
    root_a_errors: int
    root_b_errors: int
    root_a_bytes: int
    root_b_bytes: int
    root_a_mounted: bool
    root_b_mounted: bool
    android_host: bool
    home_free_bytes: int
    battery_capacity: int
    battery_status: str
    runtime_commands: tuple[str, ...]
    selected_slot: str = ""
    swu_status: int = -1
    swu_applied: int = -1
    auto_update_enabled: bool = True
    xovi_autostart_present: bool = False
    xovi_kill_switch: bool = False
    boot_flow: str = ""
    reusable_android_data_channel: str = ""
    reusable_android_data_bytes: int = 0

    @property
    def stock_slot(self) -> str:
        return self.running_slot

    @property
    def android_slot(self) -> str:
        return "b" if self.running_slot == "a" else "a"

    def root_device(self, slot: str) -> str:
        if slot not in ("a", "b"):
            raise DeploymentError(f"invalid slot {slot!r}")
        return f"{self.mmc_device}p{2 if slot == 'a' else 3}"

    @classmethod
    def from_mapping(cls, host: str, values: dict[str, str]) -> "Inventory":
        def integer(name: str) -> int:
            value = values.get(name)
            if value is None or not re.fullmatch(r"-?[0-9]+", value):
                raise DeploymentError(
                    f"invalid device inventory integer {name}: {value!r}")
            return int(value)

        try:
            command_names = ("ip", "modprobe", "mount", "sysctl", "wpa_cli", "systemctl",
                             "dd", "sha256sum", "readlink", "stat", "sync")
            return cls(
                host=host,
                captured_at=int(time.time()),
                model=values["model"],
                compatible=values["compatible"],
                os_version=values["os_version"],
                kernel_release=values["kernel_release"],
                quill_library_sha256=values["quill_library_sha256"],
                root_source=values["root_source"],
                root_read_only=values["root_read_only"] == "yes",
                mmc_device=values["mmc_device"],
                mmc_cid_sha256=values["mmc_cid_sha256"],
                root_state_path=values["root_state_path"],
                running_slot=values["running_slot"],
                secure_boot=values["secure_boot"],
                root_a_errors=integer("root_a_errors"),
                root_b_errors=integer("root_b_errors"),
                root_a_bytes=integer("root_a_bytes"),
                root_b_bytes=integer("root_b_bytes"),
                root_a_mounted=values["root_a_mounted"] == "yes",
                root_b_mounted=values["root_b_mounted"] == "yes",
                android_host=values["android_host"] == "yes",
                home_free_bytes=integer("home_free_bytes"),
                battery_capacity=integer("battery_capacity"),
                battery_status=values["battery_status"],
                runtime_commands=tuple(name for name in command_names
                                       if values.get(f"command_{name}") == "yes"),
                selected_slot=values["selected_slot"],
                swu_status=integer("swu_status"),
                swu_applied=integer("swu_applied"),
                auto_update_enabled=values["auto_update_enabled"] == "yes",
                xovi_autostart_present=values["xovi_autostart_present"] == "yes",
                xovi_kill_switch=values["xovi_kill_switch"] == "yes",
                boot_flow=values["boot_flow"],
                reusable_android_data_channel=values["reusable_android_data_channel"],
                reusable_android_data_bytes=integer("reusable_android_data_bytes"),
            )
        except KeyError as error:
            raise DeploymentError(f"invalid device inventory: {error}") from error

    def validate_stock_preflight(self) -> None:
        failures: list[str] = []
        # The captured Ferrari device tree exposes only the SoC-compatible
        # string "fsl,imx8mm"; the hardware family is carried by the exact
        # model string. INVENTORY_SCRIPT replaces trailing NULs with commas.
        if (self.model.rstrip(",") != "reMarkable Ferrari" or
                self.compatible.rstrip(",") != "fsl,imx8mm"):
            failures.append("device is not a Paper Pro/ferrari")
        baseline = REVIEWED_STOCK_BASELINES.get(self.os_version)
        if baseline is None:
            reviewed = ", ".join(sorted(REVIEWED_STOCK_BASELINES))
            failures.append(f"stock OS differs from every reviewed baseline ({reviewed})")
        else:
            baseline_kernel, baseline_quill = baseline
            if self.kernel_release != baseline_kernel:
                failures.append("stock kernel differs from the captured Ferrari baseline")
            if self.quill_library_sha256 != baseline_quill:
                failures.append("stock Quill library differs from its reviewed baseline")
        if self.running_slot not in ("a", "b"):
            failures.append("running slot is not a or b")
        if self.selected_slot != self.running_slot:
            failures.append("eMMC next-boot selector differs from the running stock slot")
        if self.swu_status < 0 or self.swu_status > 7 or self.swu_applied not in (0, 1):
            failures.append("software-update boot state is invalid")
        if self.boot_flow not in ("regular", "falcon"):
            failures.append("boot flow is neither regular nor falcon")
        match = BLOCK_PATTERN.fullmatch(self.root_source)
        if not match or SLOT_FOR_PARTITION.get(int(match.group(2))) != self.running_slot:
            failures.append("root block device and LPGPR slot disagree")
        if self.mmc_device != (self.root_source[:-2]):
            failures.append("MMC device does not match root source")
        if not re.fullmatch(r"[0-9a-f]{64}", self.mmc_cid_sha256):
            failures.append("eMMC identity hash is missing or invalid")
        if self.secure_boot != "unlocked":
            failures.append("device is not already developer-unlocked")
        if self.android_host:
            failures.append("preflight must run from untouched stock, not the Android host")
        if not self.root_read_only:
            failures.append("stock root is not mounted read-only; a block-level backup would be inconsistent")
        if self.root_a_bytes != self.root_b_bytes or not 3_500_000_000 <= self.root_a_bytes <= 4_500_000_000:
            failures.append("root slots are not equal expected 4 GB partitions")
        inactive_mounted = self.root_b_mounted if self.running_slot == "a" else self.root_a_mounted
        if inactive_mounted:
            failures.append("inactive root slot is mounted")
        if self.battery_capacity < 50 and self.battery_status.lower() not in ("charging", "full"):
            failures.append("battery is below 50% and not charging")
        required_home_bytes = 12_000_000_000
        if (self.reusable_android_data_channel == "android13" and
                self.reusable_android_data_bytes == 8 * 1024 * 1024 * 1024):
            required_home_bytes -= self.reusable_android_data_bytes
        if self.home_free_bytes < required_home_bytes:
            failures.append("encrypted home does not have enough free space for the Android runtime")
        stock_errors = self.root_a_errors if self.running_slot == "a" else self.root_b_errors
        if stock_errors != 0:
            failures.append("running stock slot has not acknowledged a clean boot")
        required_commands = {"ip", "modprobe", "mount", "sysctl", "wpa_cli", "systemctl",
                             "dd", "sha256sum", "readlink", "stat", "sync"}
        missing_commands = sorted(required_commands.difference(self.runtime_commands))
        if missing_commands:
            failures.append("stock root lacks required runtime commands: " +
                            ", ".join(missing_commands))
        if failures:
            raise DeploymentError("preflight failed:\n- " + "\n- ".join(failures))


def validate_host(host: str) -> str:
    if host.startswith('-') or not HOST_PATTERN.fullmatch(host):
        raise DeploymentError("SSH host contains unsupported characters")
    return host


def ssh_transport_options() -> list[str]:
    """Return the authentication and host-key policy shared by ssh and scp."""
    options = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
               "-o", "StrictHostKeyChecking=yes"]
    identity = os.environ.get("RMDEPLOY_SSH_IDENTITY")
    if identity:
        identity_path = pathlib.Path(identity)
        if not identity_path.is_absolute() or not identity_path.is_file():
            raise DeploymentError("RMDEPLOY_SSH_IDENTITY must name an existing absolute file")
        options.extend(["-o", "IdentitiesOnly=yes", "-i", str(identity_path)])
    known_hosts = os.environ.get("RMDEPLOY_SSH_KNOWN_HOSTS")
    if known_hosts:
        known_hosts_path = pathlib.Path(known_hosts)
        if not known_hosts_path.is_absolute() or not known_hosts_path.is_file():
            raise DeploymentError(
                "RMDEPLOY_SSH_KNOWN_HOSTS must name an existing absolute file")
        options.extend(["-o", f"UserKnownHostsFile={known_hosts_path}",
                        "-o", "StrictHostKeyChecking=yes"])
    return options


def ssh_base(host: str) -> list[str]:
    return ["ssh", "-T", *ssh_transport_options(), "--", validate_host(host)]


def scp_base(host: str) -> list[str]:
    # Validate the destination host here even though the caller appends its
    # fixed remote path later. Keeping the option construction shared prevents
    # an explicit installer identity from working for inventory/streaming but
    # silently falling back to unrelated default credentials for uploads.
    validate_host(host)
    return ["scp", "-q", "-O", *ssh_transport_options()]


def collect_inventory(host: str) -> Inventory:
    result = subprocess.run(ssh_base(host) + ["sh", "-s"], input=INVENTORY_SCRIPT,
                            text=True, capture_output=True, check=False)
    if result.returncode != 0:
        raise DeploymentError(f"read-only inventory failed (SSH exit {result.returncode}); "
                              "verify the connection and trusted host key")
    values: dict[str, str] = {}
    for line in result.stdout.splitlines():
        key, separator, value = line.partition("=")
        if not separator or not key or key in values:
            raise DeploymentError("malformed or duplicate inventory field")
        values[key] = value
    inventory = Inventory.from_mapping(host, values)
    inventory.validate_stock_preflight()
    return inventory


def write_inventory(inventory: Inventory, path: pathlib.Path) -> None:
    path.parent.mkdir(parents=True, mode=0o700, exist_ok=True)
    if path.is_symlink() or (path.exists() and not path.is_file()):
        raise DeploymentError("inventory output must not be a symlink or special file")
    # mkstemp creates mode 0600 before the first byte, regardless of umask.
    # Replace the directory entry atomically; never truncate/follow an old link.
    descriptor, temporary = tempfile.mkstemp(prefix=".inventory-", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as destination:
            destination.write(json.dumps(dataclasses.asdict(inventory), indent=2,
                                         sort_keys=True) + "\n")
            destination.flush()
            os.fsync(destination.fileno())
        os.replace(temporary, path)
    finally:
        pathlib.Path(temporary).unlink(missing_ok=True)


def load_inventory(path: pathlib.Path, maximum_age: int = 900) -> Inventory:
    values = json.loads(path.read_text())
    inventory = Inventory(**values)
    inventory.validate_stock_preflight()
    age = int(time.time()) - inventory.captured_at
    if age < -300 or age > maximum_age:
        raise DeploymentError("inventory is stale; repeat read-only preflight")
    return inventory


DEVICE_STATE_FIELDS = (
    "host", "model", "compatible", "os_version", "kernel_release",
    "quill_library_sha256", "root_source", "root_read_only", "mmc_device",
    "mmc_cid_sha256", "root_state_path", "running_slot", "secure_boot",
    "root_a_bytes", "root_b_bytes", "root_a_mounted", "root_b_mounted",
)


def refresh_bound_inventory(saved: Inventory) -> Inventory:
    """Re-read stock state and prove it is still the saved physical tablet."""
    fresh = collect_inventory(saved.host)
    mismatches = [field for field in DEVICE_STATE_FIELDS
                  if getattr(saved, field) != getattr(fresh, field)]
    if mismatches:
        raise DeploymentError(
            "device identity/state changed since preflight: " + ", ".join(mismatches))
    return fresh


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(4 * 1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def stream_remote_to_file(host: str, device: str, output: pathlib.Path, expected_size: int) -> None:
    if not BLOCK_PATTERN.fullmatch(device):
        raise DeploymentError("refusing to read an unexpected block-device path")
    temporary = output.with_suffix(output.suffix + ".partial")
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, "wb") as destination:
        process = subprocess.Popen(ssh_base(host) + ["dd", f"if={device}", "bs=4M",
                                                     "iflag=fullblock"],
                                   stdout=destination)
        if process.wait() != 0:
            raise DeploymentError(f"backup read failed for {device}")
    if temporary.stat().st_size != expected_size:
        raise DeploymentError(f"backup size mismatch for {device}")
    temporary.rename(output)


def backup_roots(inventory: Inventory, destination: pathlib.Path, execute: bool, confirmation: str) -> None:
    expected = f"backup:{inventory.host}:{inventory.stock_slot}"
    if not execute:
        print(f"Would read root_a and root_b only. To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    destination.mkdir(parents=True, mode=0o700, exist_ok=False)
    destination.chmod(0o700)
    write_inventory(fresh, destination / "inventory.json")
    for slot, size in (("a", fresh.root_a_bytes), ("b", fresh.root_b_bytes)):
        output = destination / f"root_{slot}.img"
        stream_remote_to_file(fresh.host, fresh.root_device(slot), output, size)
        sidecar = destination / f"root_{slot}.img.sha256"
        descriptor = os.open(sidecar, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as checksum:
            checksum.write(f"{sha256_file(output)}  {output.name}\n")
    print(f"Verified root-slot backups written to {destination}")


def require_file(path: pathlib.Path) -> pathlib.Path:
    if not path.is_file():
        raise DeploymentError(f"required file is missing: {path}")
    return path


def verify_sidecar(path: pathlib.Path) -> str:
    require_file(path)
    sidecar = path.with_name(path.name + ".sha256")
    if not sidecar.is_file():
        raise DeploymentError(f"missing checksum sidecar: {sidecar}")
    fields = sidecar.read_text().strip().split()
    if len(fields) != 2 or fields[1] != path.name or not re.fullmatch(r"[0-9a-f]{64}", fields[0]):
        raise DeploymentError(f"malformed checksum sidecar: {sidecar}")
    actual = sha256_file(path)
    if fields[0] != actual:
        raise DeploymentError(f"checksum mismatch: {path}")
    return actual


def write_remote_partition(inventory: Inventory, image: pathlib.Path, target: str) -> None:
    if target == inventory.root_source:
        raise DeploymentError("refusing to overwrite the mounted stock root")
    if target != inventory.root_device(inventory.android_slot):
        raise DeploymentError("target is not the preflight-confirmed inactive root")
    expected_size = inventory.root_a_bytes if inventory.android_slot == "a" else inventory.root_b_bytes
    if image.stat().st_size != expected_size:
        raise DeploymentError("image size does not exactly match the inactive root partition")
    with image.open("rb") as source:
        process = subprocess.Popen(ssh_base(inventory.host) + ["dd", f"of={target}", "bs=4M",
                            "conv=fsync,notrunc"], stdin=source)
        if process.wait() != 0:
            raise DeploymentError("inactive-root write failed; stock remains selected")
    remote_hash = subprocess.run(ssh_base(inventory.host) + ["sha256sum", target], text=True,
                                 capture_output=True, check=False)
    if remote_hash.returncode != 0 or remote_hash.stdout.split()[0] != sha256_file(image):
        raise DeploymentError("inactive-root read-back hash verification failed; do not boot it")


def deploy_image(inventory: Inventory, image: pathlib.Path, backup: pathlib.Path,
                 execute: bool, confirmation: str) -> None:
    verified_backup_set(inventory, backup)
    image_hash = verify_sidecar(image)
    target = inventory.root_device(inventory.android_slot)
    expected = f"write-inactive:{target}:{image_hash[:16]}"
    if not execute:
        print(f"Would write only {target}; stock {inventory.root_source} remains mounted and selected.")
        print(f"To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    write_remote_partition(fresh, image, target)
    print("Inactive root verified. No slot was changed and no reboot was requested.")


def verified_backup_set(inventory: Inventory, backup: pathlib.Path) -> dict[str, pathlib.Path]:
    backup_inventory_path = require_file(backup / "inventory.json")
    values = json.loads(backup_inventory_path.read_text())
    original = Inventory(**values)
    if any(getattr(original, field) != getattr(inventory, field)
           for field in DEVICE_STATE_FIELDS):
        raise DeploymentError("backup inventory does not match this exact device/root baseline")
    verified: dict[str, pathlib.Path] = {}
    for slot, expected_size in (("a", inventory.root_a_bytes), ("b", inventory.root_b_bytes)):
        image = require_file(backup / f"root_{slot}.img")
        sidecar = require_file(backup / f"root_{slot}.img.sha256")
        fields = sidecar.read_text().strip().split()
        if (image.stat().st_size != expected_size or len(fields) != 2 or
                fields[1] != image.name or fields[0] != sha256_file(image)):
            raise DeploymentError(f"backup root {slot} size/hash verification failed")
        verified[slot] = image
    return verified


def verified_backup_image(inventory: Inventory, backup: pathlib.Path) -> pathlib.Path:
    return verified_backup_set(inventory, backup)[inventory.android_slot]


def restore_inactive(inventory: Inventory, backup: pathlib.Path,
                     execute: bool, confirmation: str) -> None:
    image = verified_backup_image(inventory, backup)
    target = inventory.root_device(inventory.android_slot)
    image_hash = sha256_file(image)
    expected = f"restore-inactive:{target}:{image_hash[:16]}"
    if not execute:
        print(f"Would restore and verify only inactive {target}; running stock is untouched.")
        print(f"To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    write_remote_partition(fresh, image, target)
    print("Inactive stock backup restored and read-back verified. No reboot was requested.")


def install_assets(inventory: Inventory, rootfs: pathlib.Path, overlay: pathlib.Path,
                   data: pathlib.Path,
                   execute: bool, confirmation: str,
                   preserve_existing_data: bool = False,
                   channel: str = "") -> None:
    rootfs_hash = verify_sidecar(rootfs)
    overlay_hash = verify_sidecar(overlay)
    data_hash = verify_sidecar(data)
    expected = f"install-assets:{rootfs_hash[:10]}:{overlay_hash[:10]}:{data_hash[:10]}"
    if channel:
        if not RUNTIME_CHANNEL_PATTERN.fullmatch(channel):
            raise DeploymentError("invalid Android runtime channel")
        expected += f":channel-{channel}"
    if preserve_existing_data:
        expected += ":preserve-data"
    if not execute:
        print("Would install only the reDroid rootfs, Paper Pro overlay, and 8 GiB data image")
        destination_label = f"the {channel!r} runtime channel" if channel else "the legacy runtime channel"
        print(f"under encrypted /home in {destination_label}. No boot partition or slot state would change.")
        if preserve_existing_data:
            print("A non-seed Android data image would be retained only after exact size, owner,")
            print("mode, and read-only ext4 integrity checks; it would never be uploaded over.")
        print(f"To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    destination = "/home/root/.local/share/remarkable-android"
    if channel:
        destination += f"/{channel}"
    prepare_script = (
        'umask 077; mkdir -p "$1"; chmod 0700 "$1"; '
        'test "$(stat -c "%u:%g:%a" "$1")" = 0:0:700'
    )
    prepare = subprocess.run(ssh_base(inventory.host) + [
        shlex.join(["sh", "-c", prepare_script, "rmdeploy", destination])], check=False)
    if prepare.returncode != 0:
        raise DeploymentError("cannot prepare encrypted-home asset directory")
    assets = ((rootfs, "redroid-rootfs.squashfs", rootfs_hash),
              (overlay, "remarkable-android-overlay.squashfs", overlay_hash),
              (data, "android-data.ext4", data_hash))
    already_current: set[str] = set()
    preserved_data = False
    for _source, name, digest in assets:
        remote_path = f"{destination}/{name}"
        inspect = shlex.join(["sh", "-c",
            'if test -e "$1"; then sha256sum "$1" | cut -d" " -f1; '
            'else printf "MISSING\\n"; fi', "rmdeploy", remote_path])
        existing = subprocess.run(ssh_base(inventory.host) + [inspect], text=True,
                                  capture_output=True, check=False)
        if existing.returncode != 0:
            raise DeploymentError(f"could not inspect existing runtime asset {name}")
        existing_hash = existing.stdout.strip()
        if existing_hash == digest:
            already_current.add(name)
        elif name == "android-data.ext4" and existing_hash != "MISSING":
            if not preserve_existing_data:
                raise DeploymentError(
                    "refusing to overwrite an existing Android data image; rerun with "
                    "--preserve-existing-data to validate and retain it")
            validate_script = (
                'test -f "$1" && '
                'test "$(stat -c "%s:%u:%g:%a" "$1")" = "$2:0:0:600" && '
                'command -v e2fsck >/dev/null 2>&1 && '
                'e2fsck -fn "$1" >/dev/null 2>&1'
            )
            validate = subprocess.run(ssh_base(inventory.host) + [shlex.join([
                "sh", "-c", validate_script, "rmdeploy", remote_path,
                str(ANDROID_DATA_BYTES)])], check=False)
            if validate.returncode != 0:
                raise DeploymentError(
                    "existing Android data image failed size/ownership/mode/ext4 validation")
            already_current.add(name)
            preserved_data = True
    for source, name, digest in assets:
        if name in already_current:
            if name == "android-data.ext4" and preserved_data:
                print("Persistent Android data image validated and preserved")
            else:
                print(f"Runtime asset already verified; keeping {name}")
            continue
        remote_partial = f"{destination}/{name}.partial"
        copy = subprocess.run(scp_base(inventory.host) + ["--", str(source),
                               f"{validate_host(inventory.host)}:{remote_partial}"], check=False)
        if copy.returncode != 0:
            raise DeploymentError(f"failed uploading {name}")
        command = shlex.join(["sh", "-c",
            'actual="$(sha256sum "$1" | cut -d" " -f1)"; test "$actual" = "$2" && '
            'chmod 0600 "$1" && mv "$1" "$3"', "rmdeploy", remote_partial, digest,
            f"{destination}/{name}"])
        verified = subprocess.run(ssh_base(inventory.host) + [command], check=False)
        if verified.returncode != 0:
            raise DeploymentError(f"remote hash verification failed for {name}")
    print("Android runtime assets verified under encrypted home. No boot state changed.")


def prepare_stock(inventory: Inventory, execute: bool, confirmation: str) -> None:
    if inventory.swu_status not in (0, 1) or inventory.swu_applied != 0:
        raise DeploymentError(
            "prepare-stock only handles the verified idle/pending-reboot OTA states")
    expected = (f"prepare-stock:ferrari:{inventory.stock_slot}:"
                f"swu{inventory.swu_status}->0:auto-update-off:xovi-off")
    print("Would cancel the invalid pending stock OTA through its official D-Bus API,")
    print("disable automatic updates, enable Xovi's kill switch, and runtime-mask the")
    print("stock updater/OTA shutdown units. The root partitions and selector stay unchanged.")
    if not execute:
        print(f"To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    remote = ["sh", "-c", PREPARE_STOCK_SCRIPT, "rmdeploy", fresh.root_state_path,
              fresh.mmc_device, fresh.stock_slot]
    result = subprocess.run(ssh_base(fresh.host) + [shlex.join(remote)], text=True,
                            capture_output=True, check=False)
    if result.returncode != 0 or "RMPREPARE_STOCK_READY" not in result.stdout.splitlines():
        detail = " | ".join(part for part in (result.stdout.strip(), result.stderr.strip())
                            if part)
        raise DeploymentError(
            f"stock pre-boot preparation failed at rc={result.returncode}; inspect OTA/Xovi "
            f"state before any reboot" + (f": {detail}" if detail else ""))
    verified = collect_inventory(fresh.host)
    if (verified.swu_status != 0 or verified.swu_applied != 0 or
            verified.auto_update_enabled or
            (verified.xovi_autostart_present and not verified.xovi_kill_switch)):
        raise DeploymentError("stock pre-boot preparation did not persist its safety state")
    print("Stock is prepared: OTA idle, automatic updates off, Xovi disabled, "
          f"slot {verified.selected_slot} still selected.")


def validate_android_boot_preconditions(inventory: Inventory) -> None:
    if inventory.swu_status != 0 or inventory.swu_applied != 0:
        raise DeploymentError("pending stock OTA state must be cancelled with prepare-stock")
    if inventory.auto_update_enabled:
        raise DeploymentError("automatic stock updates must be disabled with prepare-stock")
    if inventory.xovi_autostart_present and not inventory.xovi_kill_switch:
        raise DeploymentError("Xovi autostart must be disabled with prepare-stock")


def enter_fastboot(inventory: Inventory, execute: bool, confirmation: str) -> None:
    """Queue one stock-to-bootloader reboot without changing either A/B slot."""
    validate_android_boot_preconditions(inventory)
    expected = f"enter-fastboot:ferrari:{inventory.stock_slot}:selector-unchanged"
    print("Would reboot the clean, selected stock slot into Ferrari U-Boot fastboot mode.")
    print("This writes only the volatile reboot-mode nibble. It does not select Android,")
    print("clear Android's failure counter, write a partition, flash, erase, or unlock.")
    if not execute:
        print(f"To execute, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    validate_android_boot_preconditions(fresh)
    remote = ["sh", "-c", FASTBOOT_REBOOT_SCRIPT, "rmdeploy",
              fresh.root_state_path, fresh.stock_slot, fresh.mmc_device]
    result = subprocess.run(ssh_base(fresh.host) + [shlex.join(remote)], text=True,
                            capture_output=True, check=False)
    if (result.returncode != 0 or
            "RMDEPLOY_FASTBOOT_QUEUED" not in result.stdout.splitlines()):
        detail = " | ".join(part for part in (result.stdout.strip(), result.stderr.strip())
                            if part)
        raise DeploymentError(
            "bootloader reboot was not proven queued; no selector command was issued" +
            (f": {detail}" if detail else ""))
    print(f"Stock slot {fresh.selected_slot} remains selected; one reboot into RAM-only "
          "fastboot mode was queued.")


def plan_boot(inventory: Inventory, slotctl: pathlib.Path, image: pathlib.Path,
              backup: pathlib.Path, execute: bool, confirmation: str,
              installed_root_sha256: str = "") -> None:
    validate_android_boot_preconditions(inventory)
    verified_backup_set(inventory, backup)
    slotctl_hash = verify_sidecar(slotctl)
    image_hash = verify_sidecar(image)
    if installed_root_sha256 and not re.fullmatch(r"[0-9a-f]{64}", installed_root_sha256):
        raise DeploymentError("installed Android root hash must be exactly 64 lowercase hex digits")
    expected_root_hash = installed_root_sha256 or image_hash
    expected_size = (inventory.root_a_bytes if inventory.android_slot == "a"
                     else inventory.root_b_bytes)
    if image.stat().st_size != expected_size:
        raise DeploymentError("Android image size does not match the inactive root partition")
    expected = (f"boot-android:ferrari:{inventory.stock_slot}->{inventory.android_slot}:"
                f"{expected_root_hash[:10]}:{slotctl_hash[:10]}")
    print("Boot sequence: stop Xochitl, inhibit sleep, force regular U-Boot flow, arm")
    print("one unacknowledged first boot, select Android, and reboot. The bootloader itself")
    print("is never replaced. A failed/stalled reboot restores stock UI and sleep policy.")
    print("Both checksum-verified stock-root backups are required.")
    print("The inactive root hash is checked again immediately before changing the selector.")
    if installed_root_sha256:
        print("An explicitly acknowledged hot-patched inactive-root hash replaces the base-image")
        print("identity for this selector transaction only; no root partition is written.")
    print("A failed first boot falls back to untouched stock after one restart.")
    print("A healthy Android boot clears the counter, stays selected across power-offs, and")
    print("retains the vendor three-attempt fallback for later failures.")
    if not execute:
        print(f"To execute in a later device session, add --execute --confirm {expected!r}")
        return
    if confirmation != expected:
        raise DeploymentError(f"confirmation mismatch; expected {expected!r}")
    fresh = refresh_bound_inventory(inventory)
    validate_android_boot_preconditions(fresh)
    target = fresh.root_device(fresh.android_slot)
    remote_image_hash = subprocess.run(ssh_base(inventory.host) + ["sha256sum", target],
                                       text=True, capture_output=True, check=False)
    fields = remote_image_hash.stdout.split()
    if (remote_image_hash.returncode != 0 or not fields or fields[0] != expected_root_hash):
        raise DeploymentError("inactive Android root no longer matches the acknowledged identity")
    remote_tool = "/tmp/rm-slotctl"
    copy = subprocess.run(scp_base(inventory.host) + ["--", str(slotctl),
                           f"{validate_host(inventory.host)}:{remote_tool}"], check=False)
    if copy.returncode != 0:
        raise DeploymentError("could not stage slotctl in device tmpfs")
    remote_confirmation = f"ferrari:{inventory.stock_slot}->{inventory.android_slot}"
    restore_confirmation = (f"ferrari:restore-running:{inventory.android_slot}->"
                            f"{inventory.stock_slot}")
    error_path = f"{pathlib.PurePosixPath(inventory.root_state_path).parent}/root{inventory.android_slot}_errcnt"
    boot_flow_path = f"{pathlib.PurePosixPath(inventory.root_state_path).parent}/boot_flow"
    remote = ["sh", "-c", BOOT_TRANSACTION_SCRIPT,
        "rmdeploy", inventory.mmc_device,
        inventory.root_state_path, inventory.stock_slot, inventory.android_slot,
        remote_confirmation, error_path]
    remote.append(slotctl_hash)
    remote.append(restore_confirmation)
    remote.append(boot_flow_path)
    command = ssh_base(inventory.host) + [shlex.join(remote)]
    result = subprocess.run(command, text=True, capture_output=True, check=False)
    if (result.returncode not in (0, 255) or
            "RMDEPLOY_REBOOT_QUEUED" not in result.stdout.splitlines()):
        raise DeploymentError(
            "slot/reboot transaction did not prove the reboot was queued; selector state is "
            "uncertain, so inspect/recover stock before any retry")
    print("Android was selected as the persistent target and its reboot was queued.")


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description=__doc__)
    sub = root.add_subparsers(dest="command", required=True)
    preflight = sub.add_parser("preflight", help="read-only device inventory")
    preflight.add_argument("--host", required=True)
    preflight.add_argument("--output", type=pathlib.Path, required=True)
    backup = sub.add_parser("backup", help="read and hash only the two system root slots")
    backup.add_argument("--inventory", type=pathlib.Path, required=True)
    backup.add_argument("--output", type=pathlib.Path, required=True)
    deploy = sub.add_parser("deploy", help="write and verify only the inactive root; never reboot")
    deploy.add_argument("--inventory", type=pathlib.Path, required=True)
    deploy.add_argument("--image", type=pathlib.Path, required=True)
    deploy.add_argument("--backup", type=pathlib.Path, required=True)
    restore = sub.add_parser("restore-inactive",
                             help="restore the original inactive root backup; never reboot")
    restore.add_argument("--inventory", type=pathlib.Path, required=True)
    restore.add_argument("--backup", type=pathlib.Path, required=True)
    assets = sub.add_parser("install-assets", help="install verified runtime files under encrypted home")
    assets.add_argument("--inventory", type=pathlib.Path, required=True)
    assets.add_argument("--rootfs", type=pathlib.Path, required=True)
    assets.add_argument("--overlay", type=pathlib.Path, required=True)
    assets.add_argument("--data", type=pathlib.Path, required=True)
    assets.add_argument("--preserve-existing-data", action="store_true",
                        help="validate and retain an existing non-seed Android data image")
    assets.add_argument("--channel", default=DEFAULT_RUNTIME_CHANNEL,
                        help=("versioned encrypted-home runtime channel "
                              f"(default: {DEFAULT_RUNTIME_CHANNEL} from "
                              "config/targets/ferrari.env)"))
    prepare = sub.add_parser("prepare-stock",
                             help="cancel pending OTA and disable stock writers before Android")
    prepare.add_argument("--inventory", type=pathlib.Path, required=True)
    fastboot = sub.add_parser("enter-fastboot",
                              help="reboot selected stock into bootloader; never change slots")
    fastboot.add_argument("--inventory", type=pathlib.Path, required=True)
    boot = sub.add_parser(
        "boot-android", help="make the verified Android slot the persistent target and reboot")
    boot.add_argument("--inventory", type=pathlib.Path, required=True)
    boot.add_argument("--slotctl", type=pathlib.Path, required=True)
    boot.add_argument("--image", type=pathlib.Path, required=True)
    boot.add_argument("--backup", type=pathlib.Path, required=True)
    boot.add_argument(
        "--installed-root-sha256", default="",
        help=("exact hash of a deliberately hot-patched inactive Android root; "
              "the hash is rechecked before boot and never authorizes a root write"))
    for command in (backup, deploy, restore, assets, prepare, fastboot, boot):
        command.add_argument("--execute", action="store_true")
        command.add_argument("--confirm", default="")
    return root


def main(argv: list[str] | None = None) -> int:
    arguments = parser().parse_args(argv)
    try:
        if arguments.command == "preflight":
            inventory = collect_inventory(arguments.host)
            write_inventory(inventory, arguments.output)
            print("Stock preflight passed; the device-bound inventory was saved privately.")
        elif arguments.command == "backup":
            inventory = load_inventory(arguments.inventory)
            backup_roots(inventory, arguments.output, arguments.execute, arguments.confirm)
        elif arguments.command == "deploy":
            inventory = load_inventory(arguments.inventory)
            deploy_image(inventory, arguments.image, arguments.backup,
                         arguments.execute, arguments.confirm)
        elif arguments.command == "restore-inactive":
            inventory = load_inventory(arguments.inventory)
            restore_inactive(inventory, arguments.backup, arguments.execute, arguments.confirm)
        elif arguments.command == "install-assets":
            inventory = load_inventory(arguments.inventory)
            install_assets(inventory, arguments.rootfs, arguments.overlay, arguments.data,
                           arguments.execute, arguments.confirm,
                           preserve_existing_data=arguments.preserve_existing_data,
                           channel=arguments.channel)
        elif arguments.command == "prepare-stock":
            inventory = load_inventory(arguments.inventory)
            prepare_stock(inventory, arguments.execute, arguments.confirm)
        elif arguments.command == "enter-fastboot":
            inventory = load_inventory(arguments.inventory)
            enter_fastboot(inventory, arguments.execute, arguments.confirm)
        elif arguments.command == "boot-android":
            inventory = load_inventory(arguments.inventory)
            plan_boot(inventory, arguments.slotctl, arguments.image, arguments.backup,
                      arguments.execute, arguments.confirm, arguments.installed_root_sha256)
        return 0
    except (DeploymentError, OSError, json.JSONDecodeError) as error:
        print(f"rmdeploy: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
