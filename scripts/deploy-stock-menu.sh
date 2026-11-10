#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

# Reversible attended hot-patch for the same-slot stock Android return menu.
# It never writes the read-only slot root. Runtime code lives on encrypted
# /home and one /run systemd unit selects it for this boot. Deploy only while
# Android owns the panel; switching to stock is a separate, observable action.

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
host="${RM_ANDROID_HOST:-root@10.11.99.1}"
known_hosts="${RM_ANDROID_SSH_KNOWN_HOSTS:-${RM_ANDROID_KNOWN_HOSTS:-${HOME}/.ssh/known_hosts}}"
action="${1:-deploy}"
[[ "$action" == deploy || "$action" == revert ]] || {
    echo "Usage: $0 [deploy|revert]" >&2
    exit 2
}
[[ -f "$known_hosts" ]] || {
    echo "Missing trusted tablet host-key file: $known_hosts" >&2
    exit 1
}
ssh_options=(-o StrictHostKeyChecking=yes -o UserKnownHostsFile="$known_hosts")
if [[ -n "${RM_ANDROID_SSH_IDENTITY:-}" ]]; then
    ssh_options+=(-i "$RM_ANDROID_SSH_IDENTITY" -o IdentitiesOnly=yes)
fi

remote_base=/home/root/.local/share/remarkable-android/hotpatch/stock-menu
runtime_unit=/run/systemd/system/rm-android-sessiond.service
backup_unit=/run/rm-android-sessiond.service.before-stock-menu-hotpatch

if [[ "$action" == revert ]]; then
    ssh "${ssh_options[@]}" "$host" /bin/sh -s -- \
        "$runtime_unit" "$backup_unit" <<'REMOTE'
set -eu
runtime_unit="$1"
backup_unit="$2"
state="$(head -n 1 /run/rm-session/state 2>/dev/null || true)"
case "$state" in
    android|degraded-android) ;;
    *) echo 'Refusing to change the session broker outside Android.' >&2; exit 1 ;;
esac
if [ -f "$backup_unit" ]; then
    cp "$backup_unit" "$runtime_unit"
    rm -f "$backup_unit"
else
    rm -f "$runtime_unit"
fi
systemctl daemon-reload
systemctl --job-mode=ignore-dependencies restart rm-android-sessiond
systemctl -q is-active rm-android-sessiond
echo 'Stock-menu hot-patch reverted; staged files were retained for recovery.'
REMOTE
    exit 0
fi

"$workspace_root/scripts/build-stock-menu.sh"

menu_stage="$workspace_root/$RM_STOCK_MENU_BUILD_DIR"
sessiond="$workspace_root/$RM_HOST_TARGET_STAGE_DIR/usr/sbin/rm-android-sessiond"
session_unit_source="$workspace_root/packaging/rootfs/usr/lib/systemd/system/rm-android-sessiond.service"
for required in \
    "$menu_stage/SHA256SUMS" \
    "$menu_stage/usr/lib/remarkable-android/stock-menu/xovi.so" \
    "$menu_stage/usr/lib/remarkable-android/stock-menu/extensions.d/qt-resource-rebuilder.so" \
    "$menu_stage/usr/lib/remarkable-android/stock-menu/extensions.d/rm-android-session-bridge.so" \
    "$menu_stage/usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd" \
    "$sessiond" "$session_unit_source"; do
    [[ -f "$required" ]] || { echo "Missing hot-patch input: $required" >&2; exit 1; }
done
for marker in '/usr/lib/remarkable-android/stock-menu/xovi.so' \
              'menu-bridge-ready' 'packaged Android return menu'; do
    grep -aFq "$marker" "$sessiond" || {
        echo "Session broker is stale; run scripts/build-target.sh first: $marker" >&2
        exit 1
    }
done

digest="$({ sha256sum "$sessiond"; cat "$menu_stage/SHA256SUMS"; } |
    sha256sum | cut -d' ' -f1)"
remote_release="$remote_base/${digest:0:16}"
temporary="$(mktemp -d)"
trap 'rm -rf "$temporary"' EXIT
stage="$temporary/stock-menu-hotpatch"
mkdir -p "$stage"
cp -a "$menu_stage/." "$stage/"
install -m 0755 "$sessiond" "$stage/rm-android-sessiond"

remote_menu="$remote_release/usr/lib/remarkable-android/stock-menu"
sed \
    -e "s|^ExecStart=/usr/sbin/rm-android-sessiond |ExecStart=$remote_release/rm-android-sessiond |" \
    -e "/^ExecStart=/ s|$| --bundled-xovi-library $remote_menu/xovi.so --bundled-xovi-service-root $remote_menu/services/xochitl.service --bundled-xovi-bridge $remote_menu/extensions.d/rm-android-session-bridge.so --bundled-xovi-menu-patch $remote_menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd|" \
    "$session_unit_source" > "$stage/rm-android-sessiond.service"
grep -Fqx "ExecStart=$remote_release/rm-android-sessiond --power /dev/input/event0 --runc /usr/bin/runc --container rm-android --bundled-xovi-library $remote_menu/xovi.so --bundled-xovi-service-root $remote_menu/services/xochitl.service --bundled-xovi-bridge $remote_menu/extensions.d/rm-android-session-bridge.so --bundled-xovi-menu-patch $remote_menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd" \
    "$stage/rm-android-sessiond.service" || {
    echo 'Generated session-broker unit has an unexpected ExecStart.' >&2
    exit 1
}
(
    cd "$stage"
    find . -type f ! -path './HOTPATCH-SHA256SUMS' -print0 |
        sort -z | xargs -0 sha256sum > HOTPATCH-SHA256SUMS
)
archive="$temporary/stock-menu-hotpatch.tar"
tar --sort=name --mtime='UTC 1970-01-01' --owner=0 --group=0 --numeric-owner \
    -cf "$archive" -C "$stage" .
archive_digest="$(sha256sum "$archive" | cut -d' ' -f1)"
remote_archive="$remote_release.incoming.tar"
ssh "${ssh_options[@]}" "$host" /bin/sh -s -- "$remote_base" <<'REMOTE'
set -eu
remote_base="$1"
state="$(head -n 1 /run/rm-session/state 2>/dev/null || true)"
case "$state" in
    android|degraded-android) ;;
    *) echo 'Refusing to hot-patch while Android does not own the panel.' >&2; exit 1 ;;
esac
test -x /usr/lib/remarkable-android/appload/switch-to-android/backend/entry || {
    echo 'The installed Android root lacks the audited session request helper.' >&2
    exit 1
}
systemctl -q is-active rm-android-sessiond
mkdir -p "$remote_base"
chmod 0700 "$remote_base"
REMOTE
scp "${ssh_options[@]}" -q "$archive" "$host:$remote_archive"
ssh "${ssh_options[@]}" "$host" /bin/sh -s -- \
    "$remote_release" "$runtime_unit" "$backup_unit" "$archive_digest" <<'REMOTE'
set -eu
remote_release="$1"
runtime_unit="$2"
backup_unit="$3"
archive_digest="$4"
incoming="$remote_release.incoming"
remote_archive="$remote_release.incoming.tar"
state="$(head -n 1 /run/rm-session/state 2>/dev/null || true)"
case "$state" in
    android|degraded-android) ;;
    *) echo 'Refusing to hot-patch while Android does not own the panel.' >&2; exit 1 ;;
esac
got="$(sha256sum "$remote_archive" | cut -d' ' -f1)"
[ "$got" = "$archive_digest" ] || {
    echo 'Stock-menu hot-patch transfer failed its checksum.' >&2
    exit 1
}
rm -rf "$incoming"
mkdir -p "$incoming"
tar -xf "$remote_archive" -C "$incoming"
rm -f "$remote_archive"
(cd "$incoming" && sha256sum -c HOTPATCH-SHA256SUMS >/dev/null)
rm -rf "$remote_release"
mv "$incoming" "$remote_release"
if [ -e "$runtime_unit" ] && [ ! -e "$backup_unit" ]; then
    cp "$runtime_unit" "$backup_unit"
fi
cp "$remote_release/rm-android-sessiond.service" "$runtime_unit"
systemctl daemon-reload
systemctl --job-mode=ignore-dependencies restart rm-android-sessiond
systemctl -q is-active rm-android-sessiond
main_pid="$(systemctl show -p MainPID --value rm-android-sessiond)"
[ "$main_pid" -gt 1 ]
[ "$(readlink /proc/$main_pid/exe)" = "$remote_release/rm-android-sessiond" ]
[ "$(head -n 1 /run/rm-session/state)" = android ] ||
    [ "$(head -n 1 /run/rm-session/state)" = degraded-android ]
echo "Stock-menu hot-patch active: $remote_release"
REMOTE

echo 'The direct Android menu is staged. Switch to the same-slot stock session to test it.'
