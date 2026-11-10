#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_root="$workspace_root/$RM_HOST_TOOLS_AOSP_WORKTREE/external/iptables"
stage_root="${1:-$workspace_root/$RM_HOST_TARGET_STAGE_DIR}"
environment_file="$(find -H "$workspace_root/$RM_TARGET_SDK_DIR" -maxdepth 1 -type f \
    -name "$RM_TARGET_SDK_PATTERN" -print -quit 2>/dev/null || true)"
expected_revision=d7e841223db62591406168316c989f5dbd39bdb1

[[ -n "$environment_file" ]] || { echo "Run scripts/install-sdk.sh first." >&2; exit 1; }
[[ "$(git -C "$source_root" rev-parse HEAD)" == "$expected_revision" ]] || {
    echo "AOSP iptables source is not at its pinned, device-proven host revision" >&2
    exit 1
}

mkdir -p "$workspace_root/build"
build_root="$(mktemp -d "$workspace_root/build/.iptables.XXXXXX")"
source_copy="$build_root/source"
object_root="$build_root/object"
cleanup() {
    rm -rf "$build_root"
}
trap cleanup EXIT
mkdir -p "$source_copy" "$object_root"
cp -a "$source_root/." "$source_copy/"

unset LD_LIBRARY_PATH
# shellcheck disable=SC1090
source "$environment_file"
export LC_ALL=C LANG=C LANGUAGE=

(
    cd "$source_copy"
    ./autogen.sh
)
(
    cd "$object_root"
    # CONFIGURE_FLAGS is intentionally split into the target/build/host words
    # exported by the pinned target SDK.
    # shellcheck disable=SC2086
    "$source_copy/configure" $CONFIGURE_FLAGS \
        --prefix=/usr --sbindir=/usr/sbin --with-xtlibdir=/usr/lib/xtables \
        --enable-ipv4 --disable-ipv6 --disable-nftables \
        --enable-static --disable-shared \
        CFLAGS="-O2 -pipe -ffile-prefix-map=$build_root=/usr/src/iptables"
    # -all-static is a libtool link mode. Plain -static only selected static
    # extension archives while still leaving an ELF interpreter dependency.
    make --jobs="$(nproc)" LDFLAGS="$LDFLAGS -all-static"
)

built_binary="$object_root/iptables/xtables-legacy-multi"
"$STRIP" --strip-all "$built_binary"
file "$built_binary"
readelf -h "$built_binary" | grep -q 'Machine:.*AArch64'
program_headers="$(readelf -l "$built_binary")"
if grep -q 'Requesting program interpreter' <<< "$program_headers"; then
    echo "Refusing a target iptables binary with a runtime loader dependency" >&2
    exit 1
fi

install -D -m 0755 "$built_binary" "$stage_root/usr/sbin/xtables-legacy-multi"
ln -sfn xtables-legacy-multi "$stage_root/usr/sbin/iptables"
(
    cd "$stage_root/usr/sbin"
    sha256sum xtables-legacy-multi > xtables-legacy-multi.sha256
)
echo "Pinned static ARM64 iptables staged at $stage_root/usr/sbin/iptables"
