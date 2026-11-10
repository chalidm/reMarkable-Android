#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Build an ARM64 `ip` from the pinned AOSP iproute2 source.
#
# The stock Paper Pro root provides only BusyBox's `ip` applet, which supports
# address|route|link|tunnel and nothing else.  The Android container needs a
# named network namespace and a veth pair, so runtime-prepare requires the real
# iproute2 `ip`.
#
# The basename must stay exactly "ip": ip.c dispatches on argv[0], and for any
# basename longer than two characters it strips the first two and treats the
# rest as the object (that is how `iplink`/`ipaddr` work).  So it goes into a
# private directory rather than being renamed, leaving the stock BusyBox applet
# at /usr/sbin/ip to serve everything else on the slot.
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
source_root="$workspace_root/$RM_HOST_TOOLS_AOSP_WORKTREE/external/iproute2"
stage_root="${1:-$workspace_root/$RM_HOST_TARGET_STAGE_DIR}"
environment_file="$(find -H "$workspace_root/$RM_TARGET_SDK_DIR" -maxdepth 1 -type f \
    -name "$RM_TARGET_SDK_PATTERN" -print -quit 2>/dev/null || true)"
expected_revision=b9c39c3771ae478e4439cb261bfa8b40aa8813bc

[[ -n "$environment_file" ]] || { echo "Run scripts/install-sdk.sh first." >&2; exit 1; }
[[ "$(git -C "$source_root" rev-parse HEAD)" == "$expected_revision" ]] || {
    echo "AOSP iproute2 source is not at its pinned, device-proven host revision" >&2
    exit 1
}

mkdir -p "$workspace_root/build"
build_root="$(mktemp -d "$workspace_root/build/.iproute2.XXXXXX")"
source_copy="$build_root/source"
trap 'rm -rf "$build_root"' EXIT
mkdir -p "$source_copy"
cp -a "$source_root/." "$source_copy/"

unset LD_LIBRARY_PATH
# shellcheck disable=SC1090
source "$environment_file"
export LC_ALL=C LANG=C LANGUAGE=

(
    cd "$source_copy"
    # iproute2's configure probes with the host compiler unless told otherwise.
    # Only `ip` is needed, so the optional libmnl/libelf/libcap features are
    # deliberately left out to keep the binary self-contained.
    CC="${CC}" AR="${AR}" ./configure --libbpf_force off || true
    # Recurse through the subdirectory Makefiles; the per-directory include
    # paths are relative, so an explicit top-level ip/ip target would not
    # resolve them.
    # This snapshot predates GCC 10, which made -fno-common the default; several
    # of its globals (filter, listen_all_nsid) are tentative definitions shared
    # across translation units.
    # Not static: get_link_kind() resolves link types with dlsym(), falling
    # back to dlopen(NULL) on the running binary, which a static binary cannot
    # do -- so `type veth` would be unreachable even with link_veth.o linked in.
    # --export-dynamic puts veth_link_util in the dynamic symbol table.
    make -j"$(nproc)" CC="${CC}" AR="${AR}" LDFLAGS="-Wl,--export-dynamic" \
        CCOPTS="-O2 -fcommon" SUBDIRS="lib ip"
)

install -D -m 0755 "$source_copy/ip/ip" "$stage_root/usr/lib/remarkable-android/bin/ip"
"${CROSS_COMPILE:-aarch64-remarkable-linux-}strip" "$stage_root/usr/lib/remarkable-android/bin/ip" || true
(cd "$stage_root/usr/lib/remarkable-android/bin" && sha256sum ip > ip.sha256)
file "$stage_root/usr/lib/remarkable-android/bin/ip"
echo "ARM64 ip staged at $stage_root/usr/lib/remarkable-android/bin/ip"
