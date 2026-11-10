#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
[[ "$RM_ANDROID_RUNTIME_CHANNEL" =~ ^[a-z0-9][a-z0-9._-]*$ ]] || {
    echo "Invalid RM_ANDROID_RUNTIME_CHANNEL" >&2
    exit 1
}

usage() {
    echo "usage: $0 --base ROOT_BACKUP --payload HOST_PAYLOAD --output IMAGE --stock-slot a|b --android-slot a|b --mmc /dev/mmcblkN --root-state SYSFS_PATH [--enable-test-return]" >&2
    exit 2
}

base=''
payload=''
output=''
stock_slot=''
android_slot=''
mmc=''
root_state=''
enable_test_return=0
supported_os="$RM_STOCK_BASE_OS"
supported_quill_sha="$RM_STOCK_QUILL_SHA256"
while (( $# )); do
    case "$1" in
        --base) base="${2:-}"; shift 2 ;;
        --payload) payload="${2:-}"; shift 2 ;;
        --output) output="${2:-}"; shift 2 ;;
        --stock-slot) stock_slot="${2:-}"; shift 2 ;;
        --android-slot) android_slot="${2:-}"; shift 2 ;;
        --mmc) mmc="${2:-}"; shift 2 ;;
        --root-state) root_state="${2:-}"; shift 2 ;;
        --enable-test-return) enable_test_return=1; shift ;;
        *) usage ;;
    esac
done

[[ -f "$base" && -f "$payload" && -n "$output" ]] || usage
[[ "$stock_slot" =~ ^[ab]$ && "$android_slot" =~ ^[ab]$ && "$stock_slot" != "$android_slot" ]] || usage
[[ "$mmc" =~ ^/dev/mmcblk[0-9]+$ && "$root_state" == /sys/*/root_part ]] || usage
[[ ! -e "$output" ]] || { echo "Refusing to replace existing output: $output" >&2; exit 1; }

for command in sudo mount umount tar e2fsck sha256sum cmp sort grep diff python3; do
    command -v "$command" >/dev/null 2>&1 || { echo "Missing image-build command: $command" >&2; exit 1; }
done

verify_sidecar() {
    local artifact="$1"
    local sidecar="$artifact.sha256"
    local expected name actual
    [[ -f "$sidecar" ]] || { echo "Missing checksum sidecar: $sidecar" >&2; exit 1; }
    read -r expected name < "$sidecar"
    [[ "$expected" =~ ^[0-9a-f]{64}$ && "$name" == "$(basename "$artifact")" ]] || {
        echo "Malformed checksum sidecar: $sidecar" >&2
        exit 1
    }
    actual="$(sha256sum "$artifact" | cut -d' ' -f1)"
    [[ "$actual" == "$expected" ]] || { echo "Checksum mismatch: $artifact" >&2; exit 1; }
}

# The base is only the filesystem template for the disposable Android root. What
# has to hold is that its userspace and Quill library match the pinned ABI the
# display adapter was built against, and that is asserted directly against the
# mounted copy below. It need not come from the slot that stays stock at runtime:
# after an OTA the newest stock root is the one the update landed in, which is
# exactly the slot Android is about to take over. A version suffix is allowed so
# such a capture can name its ABI, and must agree with the pin when present.
base_name_pattern="^root_[ab](-${supported_os//./\\.})?\.img$"
[[ "$(basename "$base")" =~ $base_name_pattern ]] || {
    echo "Base image must be a captured stock root: root_<slot>.img or root_<slot>-${supported_os}.img" >&2
    exit 1
}
verify_sidecar "$base"
verify_sidecar "$payload"
base_bytes="$(stat -c '%s' "$base")"
[[ "$base_bytes" -ge 3500000000 && "$base_bytes" -le 4500000000 ]] || {
    echo "Base image is not an expected 4 GB reMarkable root slot." >&2
    exit 1
}
e2fsck -fn "$base"

if tar -tf "$payload" | grep -E '(^/|(^|/)\.\.(/|$))' >/dev/null; then
    echo "Payload contains an unsafe archive path." >&2
    exit 1
fi
# The stock root is usr-merged. A ./lib, ./bin or ./sbin member replaces the
# stock symlink with a real directory, which silently removes
# /lib/ld-linux-aarch64.so.1 and /lib/firmware from the finished image.
if tar -tf "$payload" | grep -E '^\./(lib|bin|sbin)/' >/dev/null; then
    echo "Payload would shadow a usr-merged top-level symlink." >&2
    exit 1
fi

mountpoint="$(mktemp -d)"
config="$(mktemp)"
actual_writers="$(mktemp)"
expected_writers="$(mktemp)"
mounted=0
output_created=0
completed=0
cleanup() {
    if (( mounted )); then sudo umount "$mountpoint" || true; fi
    if (( output_created && ! completed )); then
        rm -f "$output" "${output}.sha256"
    fi
    rm -f "$config" "$actual_writers" "$expected_writers"
    rmdir "$mountpoint" 2>/dev/null || true
}
trap cleanup EXIT

cp --sparse=always --reflink=auto "$base" "$output"
output_created=1
sudo mount -o loop,rw,nosuid,nodev "$output" "$mountpoint"
mounted=1
base_os="$(sudo sed -n 's/^IMG_VERSION=//p' "$mountpoint/etc/os-release" | tr -d '"')"
[[ "$base_os" == "$supported_os" ]] || {
    echo "Source stock root OS ($base_os) does not match the captured $supported_os ABI." >&2
    exit 1
}
base_quill="$mountpoint/usr/lib/plugins/scenegraph/libqsgepaper.so"
sudo test -f "$base_quill" || {
    echo "Source stock root has no libqsgepaper.so for the display adapter." >&2
    exit 1
}
[[ "$(sudo sha256sum "$base_quill" | cut -d' ' -f1)" == "$supported_quill_sha" ]] || {
    echo "Source stock root Quill ABI differs from the captured build library." >&2
    exit 1
}
audit_script="$(dirname "$0")/audit-stock-boot-writers.sh"
writer_manifest="$workspace_root/$RM_STOCK_BOOT_WRITER_MANIFEST"
third_party_manifest="$workspace_root/$RM_STOCK_THIRD_PARTY_MANIFEST"
audit_report="${output}.stock-boot-writers.txt"
resolved_report="${output}.stock-boot-writers.resolved.txt"
final_report="${output}.android-boot-writers.txt"
third_party_report="${output}.inherited-third-party.txt"
[[ -f "$writer_manifest" ]] || {
    echo "Missing exact stock boot-writer manifest: $writer_manifest" >&2
    exit 1
}
[[ -f "$third_party_manifest" ]] || {
    echo "Missing exact inherited third-party manifest: $third_party_manifest" >&2
    exit 1
}
audit_status=0
"$audit_script" "$mountpoint" "$audit_report" || audit_status=$?
[[ "$audit_status" -eq 42 ]] || {
    echo "Expected the stock boot-writer audit to stop on the reviewed baseline; got $audit_status" >&2
    exit 1
}
grep -E '^[0-9a-f]{64}  ' "$audit_report" | LC_ALL=C sort > "$actual_writers"
LC_ALL=C sort "$writer_manifest" > "$expected_writers"
if ! cmp -s "$expected_writers" "$actual_writers"; then
    echo "Stock boot-writer set differs from the exact reviewed $supported_os baseline." >&2
    diff -u "$expected_writers" "$actual_writers" >&2 || true
    exit 1
fi

# These stock paths are useful only to the vendor updater/fallback policy. The
# Android host has its own hash-pinned rm-slotctl and boot transaction. Replace
# every exact audited stock path in this disposable image with /dev/null so an
# inherited service, sleep hook, or manual helper cannot alter either slot.
while read -r digest relative extra; do
    [[ "$digest" =~ ^[0-9a-f]{64}$ && -n "$relative" && -z "${extra:-}" &&
       "$relative" != /* && "$relative" != *..* ]] || {
        echo "Unsafe stock boot-writer manifest entry: $digest $relative ${extra:-}" >&2
        exit 1
    }
    sudo ln -sfn /dev/null "$mountpoint/$relative"
done < "$writer_manifest"

# A captured root image can contain a locally installed XOVI AppLoad autostart
# unit. It is unrelated to Android and can inject/restart Xochitl from shared
# /home.
# Require the exact reviewed unit and mask it only in this disposable image.
: > "$third_party_report"
while read -r digest relative extra; do
    [[ "$digest" =~ ^[0-9a-f]{64}$ && -n "$relative" && -z "${extra:-}" &&
       "$relative" != /* && "$relative" != *..* ]] || {
        echo "Unsafe inherited third-party manifest entry: $digest $relative ${extra:-}" >&2
        exit 1
    }
    actual="$(sudo sha256sum "$mountpoint/$relative" | cut -d' ' -f1)"
    [[ "$actual" == "$digest" ]] || {
        echo "Inherited third-party path differs from its reviewed baseline: $relative" >&2
        exit 1
    }
    printf '%s  %s\n' "$digest" "$relative" >> "$third_party_report"
    sudo ln -sfn /dev/null "$mountpoint/$relative"
done < "$third_party_manifest"

# The manifest can legitimately be empty: an OTA writes a fresh rootfs and takes
# locally installed units with it. So the guarantee cannot be "the reviewed unit
# is listed" - it has to be "nothing locally installed is left unreviewed". Stock ships
# its own units under /usr/lib/systemd/system and keeps /etc/systemd/system for
# enablement symlinks, so a *regular* unit file there that reaches into shared
# /home is locally installed by construction. Every such path must be reviewed and
# listed, or this image does not get built.
while IFS= read -r unreviewed; do
    [[ -n "$unreviewed" ]] || continue
    relative="${unreviewed#"$mountpoint"/}"
    if ! grep -Fq "  $relative" "$third_party_report"; then
        echo "Unreviewed inherited third-party unit reaches shared /home: $relative" >&2
        echo "Review it, then add it to $third_party_manifest before rebuilding." >&2
        exit 1
    fi
done < <(sudo find "$mountpoint/etc/systemd/system" -type f \
             -exec grep -lE '/home/' {} + 2>/dev/null || true)

# Prevent activation through existing Wants/Requires links, D-Bus, sockets, or
# the shutdown transaction. Autonomous XOVI launchers are included because the
# session broker injects XOVI itself only after Android has released the panel.
# These masks affect only the offline Android image, never the stock slot.
sudo install -d -m 0755 "$mountpoint/etc/systemd/system"
# A stock release can add units of the same kind; its stock-base configuration
# lists them and the installer receives the same list through the catalog.
IFS=, read -r -a extra_slot_masks <<< "${RM_STOCK_EXTRA_SLOT_MASKS:-}"
for unit in boot-reason-check.service boot-reason-check-shutdown.service \
            rm-apply-ota.service rm-emergency.service \
            rm-reset-boot-count.service rm-sanity.service rm-sanity.timer \
            swupdate.service swupdate.socket swupdate-progress.service \
            update-engine.service \
            xovi-boot.service xovi-tripletap.service \
            ${extra_slot_masks[@]+"${extra_slot_masks[@]}"}; do
    sudo ln -sfn /dev/null "$mountpoint/etc/systemd/system/$unit"
done

"$audit_script" "$mountpoint" "$resolved_report"
sudo tar --numeric-owner --xattrs --xattrs-include='*' --keep-directory-symlink \
    -xpf "$payload" -C "$mountpoint"
# Defence in depth: prove the usr-merge layout survived extraction before the
# image is allowed anywhere near a slot.
for merged in lib bin sbin; do
    [[ -L "$mountpoint/$merged" &&
       "$(readlink "$mountpoint/$merged")" == "usr/$merged" ]] || {
        echo "/$merged is no longer the stock usr-merged symlink after extraction." >&2
        exit 1
    }
done
[[ -e "$mountpoint/lib/ld-linux-aarch64.so.1" ]] || {
    echo "Dynamic loader is not reachable at /lib/ld-linux-aarch64.so.1." >&2
    exit 1
}
oci_config="$mountpoint/usr/lib/remarkable-android/oci/config.json"
boot_state_dir="${root_state%/root_part}"
sudo python3 - "$oci_config" "$boot_state_dir" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
boot_state_dir = sys.argv[2]
placeholder = "@RM_BOOT_STATE_SYSFS_DIR@"
config = json.loads(path.read_text(encoding="utf-8"))
masked = config["linux"].setdefault("maskedPaths", [])
if masked.count(placeholder) != 1:
    raise SystemExit("OCI config must contain exactly one boot-state path placeholder")
masked[masked.index(placeholder)] = boot_state_dir
path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
PY
sudo grep -Fqx "      \"$boot_state_dir\"," "$oci_config" || {
    echo "Finished OCI config does not mask the discovered boot-state directory" >&2
    exit 1
}
android_kernel_release="$(sudo cat "$mountpoint/usr/lib/remarkable-android/kernel-release")"
[[ "$android_kernel_release" =~ ^[A-Za-z0-9._+-]+$ &&
   -d "$mountpoint/usr/lib/modules/$android_kernel_release" ]] || {
    echo "Payload kernel release does not match its installed module tree" >&2
    exit 1
}
[[ "$android_kernel_release" == "$RM_ANDROID_KERNEL_RELEASE" ]] || {
    echo "Payload kernel release does not match config/target.env" >&2
    exit 1
}
"$(dirname "$0")/check-image-interpreters.sh" "$mountpoint"

printf -v android_device_name_q '%q' "$RM_ANDROID_DEVICE_NAME"
cat > "$config" <<EOF
RM_DEVICE_FAMILY=$RM_DEVICE_FAMILY
RM_MMC_DEVICE=$mmc
RM_ROOT_STATE_SYSFS=$root_state
RM_STOCK_SLOT=$stock_slot
RM_ANDROID_SLOT=$android_slot
RM_ANDROID_KERNEL_RELEASE=$android_kernel_release
RM_ANDROID_VERSION=$RM_ANDROID_VERSION
RM_ANDROID_SDK=$RM_ANDROID_SDK
RM_ANDROID_DEVICE_NAME=$android_device_name_q
RM_ANDROID_RUNTIME_CHANNEL=$RM_ANDROID_RUNTIME_CHANNEL
RM_ANDROID_DATA_BYTES=$RM_ANDROID_DATA_BYTES
RM_ANDROID_NETWORK=$RM_ANDROID_NETWORK
RM_ANDROID_HOST_ADDRESS=$RM_ANDROID_HOST_ADDRESS
RM_ANDROID_GUEST_ADDRESS=$RM_ANDROID_GUEST_ADDRESS
RM_ANDROID_GATEWAY=$RM_ANDROID_GATEWAY
RM_ANDROID_GPU_MODE=$RM_ANDROID_GPU_MODE
RM_ANDROID_CPU_RENDER_LANES=$RM_ANDROID_CPU_RENDER_LANES
RM_ANDROID_WIDTH=$RM_ANDROID_WIDTH
RM_ANDROID_HEIGHT=$RM_ANDROID_HEIGHT
RM_ANDROID_DPI=$RM_ANDROID_DPI
EOF
sudo install -D -m 0600 -o root -g root "$config" "$mountpoint/etc/remarkable-android/device.env"
sudo install -m 0444 -o root -g root "$writer_manifest" \
    "$mountpoint/usr/lib/remarkable-android/stock-boot-writers.sha256"
sudo install -m 0444 -o root -g root "$audit_report" \
    "$mountpoint/usr/lib/remarkable-android/stock-boot-writers.detected.txt"
sudo install -m 0444 -o root -g root "$resolved_report" \
    "$mountpoint/usr/lib/remarkable-android/stock-boot-writers.resolved.txt"
sudo install -m 0444 -o root -g root "$third_party_report" \
    "$mountpoint/usr/lib/remarkable-android/inherited-third-party.masked.txt"

sudo install -d -m 0755 "$mountpoint/etc/systemd/system/multi-user.target.wants"
for service in rm-android-displayd rm-androidd rm-inkd rm-android-container \
               rm-android-boot-success rm-android-powerd \
               rm-android-sessiond rm-android-sleepd rm-android-usb-ffs \
               rm-android-usbd rm-android-wifi-handoff; do
    sudo ln -s "../../../../usr/lib/systemd/system/${service}.service" \
        "$mountpoint/etc/systemd/system/multi-user.target.wants/${service}.service"
done
sudo install -d -m 0755 "$mountpoint/etc/systemd/system/timers.target.wants"
if (( enable_test_return )); then
    sudo ln -s "../../../../usr/lib/systemd/system/rm-android-test-return.timer" \
        "$mountpoint/etc/systemd/system/timers.target.wants/rm-android-test-return.timer"
fi
for executable in usr/bin/runc usr/sbin/rm-slotctl usr/sbin/rm-android-displayd \
                  usr/sbin/rm-android-home-unlock \
                  usr/sbin/rm-android-powerd \
                  usr/sbin/rm-android-sessiond usr/sbin/rm-session-splash \
                  usr/sbin/rm-android-sleepd usr/sbin/rm-android-sleepctl \
                  usr/sbin/rm-android-usbd usr/sbin/rm-android-btd \
                  usr/lib/remarkable-android/ack-android-boot \
                  usr/lib/remarkable-android/android13-test-return; do
    sudo test -x "$mountpoint/$executable" || {
        echo "Built image has a non-executable helper: $executable" >&2
        exit 1
    }
done
# Xochitl is session-gated rather than masked (docs/SESSION_SWITCH.md): the
# payload ships /etc/systemd/system/xochitl.service.d/zz-rm-session.conf,
# whose ConditionPathExists on the tmpfs flag /run/rm-session/xochitl-allowed
# means only the session broker can start it and a reboot comes up Android-side.
# Remove every stock enablement link so nothing else pulls it
# in, then prove the gate is present and that no mask or wants-link remains.
sudo rm -f "$mountpoint/etc/systemd/system/multi-user.target.wants/xochitl.service" \
    "$mountpoint/usr/lib/systemd/system/multi-user.target.wants/xochitl.service" \
    "$mountpoint/etc/systemd/system/xochitl.service"
# rm-sync BindsTo=xochitl. Its stock multi-user autostart would pull Xochitl
# back in and cancel displayd's queued start via Conflicts, even though the
# Xochitl condition then rejects that start. After a PIN this leaves a frozen
# keypad until GPU preparation times out and the container retries. Disable
# only sync's automatic boot links: normal xochitl.service still Wants it for
# broker-owned stock sessions. Do not mask/remove the sync service itself.
sudo rm -f "$mountpoint/etc/systemd/system/multi-user.target.wants/rm-sync.service" \
    "$mountpoint/usr/lib/systemd/system/multi-user.target.wants/rm-sync.service"
sudo test -f "$mountpoint/etc/systemd/system/xochitl.service.d/zz-rm-session.conf" || {
    echo "Payload did not install the xochitl session-gate drop-in" >&2
    exit 1
}
sudo test -f "$mountpoint/usr/lib/systemd/system/xochitl.service" || {
    echo "Stock xochitl unit is missing from the template" >&2
    exit 1
}
if [[ -n "$(sudo find "$mountpoint/etc/systemd" "$mountpoint/usr/lib/systemd" \
        -type l \( -name 'xochitl.service' -o -name 'rm-sync.service' \) 2>/dev/null)" ]]; then
    echo "A xochitl/rm-sync mask or enablement symlink survived the session gating" >&2
    exit 1
fi
for required in "$RM_KERNEL_BOOT_PATH" usr/bin/runc usr/sbin/rm-slotctl \
                usr/sbin/rm-android-displayd usr/sbin/rm-session-splash \
                usr/lib/systemd/system/rm-android-home-unlock.service \
                usr/lib/systemd/system/rm-android-unlock-ui.service \
                usr/sbin/rm-android-sleepd usr/sbin/rm-android-sleepctl \
                usr/sbin/rm-android-usbd \
                usr/share/remarkable-android/session-switching.jpg \
                usr/lib/libjpeg.so.62 \
                usr/lib/libquill.so \
                usr/lib/remarkable-android/ack-android-boot; do
    sudo test -e "$mountpoint/$required" || {
        echo "Built image is missing $required" >&2
        exit 1
    }
done
final_audit_status=0
"$audit_script" "$mountpoint" "$final_report" || final_audit_status=$?
[[ "$final_audit_status" -eq 42 ]] || {
    echo "Expected the final image audit to find only the controlled slot helper; got $final_audit_status" >&2
    exit 1
}
grep -E '^[0-9a-f]{64}  ' "$final_report" | LC_ALL=C sort > "$actual_writers"
# One reviewed, hash-pinned member of the slot-selection trusted set is
# permitted: rm-slotctl, which performs only explicitly confirmed EXT_CSD
# selector writes. The former boot chooser has been removed completely.
slotctl_sha="$(sudo sha256sum "$mountpoint/usr/sbin/rm-slotctl" | cut -d' ' -f1)"
printf '%s  usr/sbin/rm-slotctl\n' "$slotctl_sha" > "$expected_writers"
if ! cmp -s "$expected_writers" "$actual_writers"; then
    echo "Final Android image contains an unexpected boot-state writer." >&2
    diff -u "$expected_writers" "$actual_writers" >&2 || true
    exit 1
fi
sudo install -m 0444 -o root -g root "$final_report" \
    "$mountpoint/usr/lib/remarkable-android/android-boot-writers.txt"
sudo sync
sudo umount "$mountpoint"
mounted=0
e2fsck -fn "$output"
[[ "$(stat -c '%s' "$output")" == "$base_bytes" ]] || {
    echo "Output image size changed unexpectedly." >&2
    exit 1
}
(
    cd "$(dirname "$output")"
    sha256sum "$(basename "$output")" > "$(basename "$output").sha256"
)
completed=1
echo "Offline Android host image built without device access: $output"
