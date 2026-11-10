#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Verify that every ELF the project ships can actually be executed inside the
# finished root image.
#
# The stock Paper Pro root is usr-merged: /lib, /bin and /sbin are symlinks
# into /usr.  A payload member named ./lib/ replaces that symlink with a real
# directory, which removes /lib/ld-linux-aarch64.so.1 and /lib/firmware from
# the image.  Stock binaries keep working because they request
# /usr/lib/ld-linux-aarch64.so.1, so the damage only shows up when the first
# project binary is executed -- during early boot, with no console attached.
#
# Interpreters are resolved against the image root, not the build host.
set -euo pipefail

root="${1:?usage: check-image-interpreters.sh IMAGE_ROOT}"
[[ -d "$root" ]] || { echo "Not a directory: $root" >&2; exit 1; }
command -v readelf >/dev/null || { echo "readelf is required." >&2; exit 1; }

failures=0

for merged in lib bin sbin; do
    if [[ -L "$root/$merged" && "$(readlink "$root/$merged")" == "usr/$merged" ]]; then
        printf '  ok       /%-5s -> usr/%s\n' "$merged" "$merged"
    else
        printf '  BROKEN   /%-5s is not the stock usr-merged symlink\n' "$merged" >&2
        failures=$((failures + 1))
    fi
done

# Resolve a path the way the kernel would, inside the image root.
resolve_in_image() {
    local target="$1" current="$root" part link hops=0
    IFS='/' read -r -a parts <<< "${target#/}"
    for part in "${parts[@]}"; do
        [[ -z "$part" ]] && continue
        current="$current/$part"
        while [[ -L "$current" ]]; do
            (( ++hops > 40 )) && return 1
            link="$(readlink "$current")"
            if [[ "$link" == /* ]]; then current="$root$link"; else current="${current%/*}/$link"; fi
        done
        [[ -e "$current" ]] || return 1
    done
    return 0
}

while IFS= read -r -d '' file; do
    interp="$(readelf -p .interp "$file" 2>/dev/null |
              grep -oE '/[[:print:]]*ld-linux[[:print:]]*' | head -1 || true)"
    [[ -n "$interp" ]] || continue        # static binaries need no loader
    if resolve_in_image "$interp"; then
        printf '  ok       %-46s %s\n' "${file#"$root"}" "$interp"
    else
        printf '  BROKEN   %-46s %s does not resolve in the image\n' \
            "${file#"$root"}" "$interp" >&2
        failures=$((failures + 1))
    fi
done < <(find "$root/usr/sbin" "$root/usr/bin" "$root/usr/lib/remarkable-android" \
              -type f -perm -u+x -print0 2>/dev/null)

if (( failures )); then
    echo "$failures interpreter/layout problem(s); refusing the image." >&2
    exit 1
fi
echo "All shipped ELF interpreters resolve inside the image."
