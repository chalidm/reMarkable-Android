#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# --stage-only is used by deploy-overlay so all providers cross the same boot.
set -euo pipefail
[[ $# == 0 || ( $# == 1 && $1 == --stage-only ) ]] || exit 2
workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/lib/android-ssh.sh
source "$workspace_root/scripts/lib/android-ssh.sh"
# Pass the actual query as one remote command; no password is embedded here.
identity="$(ssh "${ssh_options[@]}" "$host" \
    'sed -n "s/^RM_DEVICE_FAMILY=//p" /etc/remarkable-android/device.env; tr "\000" " " </proc/device-tree/compatible')"
installed_family=$(head -n 1 <<< "$identity" | tr -d "\"'")
compatible=$(tail -n 1 <<< "$identity")
target=$(bash "$workspace_root/scripts/resolve-device-target.sh" "$installed_family" "$compatible")
[[ -z ${RM_TARGET:-} || $RM_TARGET == "$target" ]] || { echo 'Wrong hot-patch target' >&2; exit 1; }
export RM_TARGET=$target
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
temporary=$(mktemp -d)
trap 'rm -rf -- "$temporary"' EXIT
stage=$temporary/bundle
mkdir -m 0700 "$stage"
for daemon in rm-android-usbd rm-android-btd; do
    source_binary="$workspace_root/$RM_HOST_TARGET_BUILD_DIR/host/$daemon"
    readelf -h "$source_binary" | grep -F AArch64 >/dev/null
    install -m 0755 "$source_binary" "$stage/$daemon"
done
expected_charger=max77963-charger
[[ "$target" != chiappa ]] || expected_charger=max77818-charger
strings "$stage/rm-android-usbd" | grep -Fx "/sys/class/power_supply/$expected_charger/online" >/dev/null
for unit in rm-android-usbd rm-android-btd rm-android-usb-ffs rm-android-ui-ready; do
    sed -E 's#^ExecStart=/usr/sbin/(rm-android-(usbd|btd))([[:space:]]|$)#ExecStart=@INTERFACE_BIN@/\1\3#' \
        "$workspace_root/packaging/rootfs/usr/lib/systemd/system/$unit.service" > "$stage/$unit.service"
done
for helper in check-host-app-auth check-guest-interfaces device-smoke-test optimize-host-apps ack-android-ui; do
    install -m 0755 "$workspace_root/packaging/rootfs/usr/lib/remarkable-android/$helper" "$stage/$helper"
done
install -m 0644 "$workspace_root/packaging/rootfs/usr/share/remarkable-android/host-app-auth.tsv" "$stage/host-app-auth.tsv"
install -m 0644 "$workspace_root/packaging/rootfs/usr/lib/tmpfiles.d/remarkable-android.conf" "$stage/remarkable-android.conf"
install -m 0755 "$workspace_root/scripts/guest-interface-transaction.sh" "$stage/guest-interface-transaction.sh"
printf '%s\n' "$target" > "$stage/target"
(cd "$stage"; sha256sum ./* | sed 's|  \./|  |') > "$temporary/SHA256SUMS"
install -m 0644 "$temporary/SHA256SUMS" "$stage/SHA256SUMS"
digest=$(sha256sum "$stage/SHA256SUMS" | cut -d' ' -f1)
bundle=/home/root/.local/share/remarkable-android/interface-hotpatch/$target-$(date -u +%Y%m%dT%H%M%S)-${digest:0:12}
# All remote arguments are locally constructed fixed paths/hex digests.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" "umask 077; mkdir -p '$bundle'; chmod 0700 '$bundle'"
scp "${ssh_options[@]}" -q "$stage/"* "$host:$bundle/"
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" \
    "cd '$bundle' && printf '%s  %s\n' '$digest' SHA256SUMS | sha256sum -c - && sha256sum -cw SHA256SUMS && /bin/bash '$bundle/guest-interface-transaction.sh' prepare '$bundle'" >&2
if [[ ${1:-} == --stage-only ]]; then
    printf '%s\n' "$bundle"
    exit 0
fi
# Run independently of SSH: USB can re-enumerate during the Android boot.
# The already armed timer restores the previous interfaces if verification
# never completes. No changes to display binaries, waveforms, or userdata.
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" \
    "systemd-run --unit=rm-android-interface-activate --collect /bin/bash -c 'systemctl stop rm-android-sleepd rm-inkd rm-android-container && /bin/bash $bundle/guest-interface-transaction.sh apply $bundle && systemctl start rm-android-container'"
ready=0
for _ in $(seq 1 60); do
    # shellcheck disable=SC2029
    if ssh "${ssh_options[@]}" "$host" \
        "test -f '$bundle/applied' && test -f /run/remarkable-android/ui-ready && test \"\$(runc exec rm-android getprop sys.boot_completed </dev/null)\" = 1" 2>/dev/null; then
        ready=1; break
    fi
    sleep 5
done
if [[ "$ready" != 1 ]]; then
    echo "Android did not become ready. Automatic rollback remains armed at $bundle" >&2
    exit 1
fi
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$host" "/bin/bash '$bundle/guest-interface-transaction.sh' commit '$bundle'"
echo "Guest interfaces repaired; recovery bundle: $bundle"
