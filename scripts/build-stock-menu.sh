#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

# Qt 6 tools require a UTF-8 locale.  Use the portable locale provided by the
# build host instead of inheriting a minimal CI shell's ASCII-only C locale.
export LC_ALL=C.UTF-8

# Build the minimal XOVI stack used only for the broker-owned same-slot stock
# session. The source revisions are deliberately local and immutable: this
# script never downloads anything. Restore the exact repositories named in
# manifests/stock-menu-sources.tsv if a clean checkout lacks them.

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
sdk_environment="$(find -H "$workspace_root/$RM_TARGET_SDK_DIR" -maxdepth 1 -type f \
    -name "$RM_TARGET_SDK_PATTERN" -print -quit 2>/dev/null || true)"
xovi_source="$workspace_root/sources/xovi-v0.3.3"
extensions_source="$workspace_root/sources/rm-xovi-extensions-v19-23052026"
qmldiff_source="$workspace_root/sources/qmldiff-25681c3"
output_root="$workspace_root/$RM_STOCK_MENU_BUILD_DIR"
host_cargo_home="${CARGO_HOME:-${HOME:-}/.cargo}"
if [[ -d "$qmldiff_source/.cargo-cache/registry/cache" ]]; then
    host_cargo_home="$qmldiff_source/.cargo-cache"
fi

xovi_revision=0c8d5269b55c851901d4e4a754dc2d7deab40b17
extensions_revision=7874154dba6793cc68a15fae0fb9dd272c4ed20a
qmldiff_revision=25681c3cc7addb93fdbb41ceac1f1bdce8b2625d

for command in git python3 cmake make readelf sha256sum; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing stock-menu build command: $command" >&2
        exit 1
    }
done
[[ -n "$sdk_environment" && -f "$sdk_environment" ]] || {
    echo "Missing $RM_DEVICE_MARKETING_NAME SDK environment" >&2
    exit 1
}

verify_source() {
    local path="$1" expected="$2" label="$3"
    [[ -d "$path/.git" ]] || {
        echo "Missing local $label source: $path" >&2
        exit 1
    }
    [[ "$(git -C "$path" rev-parse HEAD)" == "$expected" ]] || {
        echo "Wrong local $label revision (expected $expected)" >&2
        exit 1
    }
    git -C "$path" diff --quiet --exit-code -- . || {
        echo "Tracked local $label source is modified: $path" >&2
        exit 1
    }
    git -C "$path" diff --cached --quiet --exit-code -- . || {
        echo "Tracked local $label source has staged modifications: $path" >&2
        exit 1
    }
}
verify_source "$xovi_source" "$xovi_revision" XOVI
verify_source "$extensions_source" "$extensions_revision" rm-xovi-extensions
verify_source "$qmldiff_source" "$qmldiff_revision" QMLDiff

mkdir -p "$workspace_root/build"
work_root="$(mktemp -d "$workspace_root/build/.stock-menu.XXXXXX")"
trap 'rm -rf "$work_root"' EXIT
mkdir -p "$work_root/xovi" "$work_root/extensions" "$work_root/qmldiff"
git -C "$xovi_source" archive "$xovi_revision" | tar -x -C "$work_root/xovi"
git -C "$extensions_source" archive "$extensions_revision" |
    tar -x -C "$work_root/extensions"
git -C "$qmldiff_source" archive "$qmldiff_revision" |
    tar -x -C "$work_root/qmldiff"

# shellcheck disable=SC1090
source "$sdk_environment"
# Yocto SDK environments intentionally default to the portable C locale;
# restore UTF-8 before invoking qmake/rcc/moc.
export LC_ALL=C.UTF-8

# Temporary build-directory names must not leak into the linked payload or its
# build ID. Remap both C/C++ and Rust paths, then remove the linker note whose
# hash otherwise includes discarded debug sections. This makes two builds of
# the same pinned source byte-identical.
# SDK headers can also embed __FILE__ through Qt assertions, and a reused SDK
# may live outside this checkout. Give those paths a generic prefix too.
prefix_flags="-ffile-prefix-map=$workspace_root=/usr/src/remarkable-android -ffile-prefix-map=$work_root=/usr/src/remarkable-android-stock-menu -ffile-prefix-map=$SDKTARGETSYSROOT=/usr/src/remarkable-android-sdk"
export CFLAGS="${CFLAGS:-} $prefix_flags"
export CXXFLAGS="${CXXFLAGS:-} $prefix_flags"
export RUSTFLAGS="${RUSTFLAGS:-} --remap-path-prefix=$work_root=/usr/src/remarkable-android-stock-menu"

# A build host may keep its shared Cargo cache read-only. Reuse the
# immutable package/index cache through symlinks while giving Cargo a private
# writable extraction directory. Offline mode also prevents a payload build
# from silently fetching a different dependency set.
cargo_home="$work_root/cargo-home"
mkdir -p "$cargo_home/registry/src"
if [[ -d "$host_cargo_home/registry/cache" &&
      -d "$host_cargo_home/registry/index" ]]; then
    ln -s "$host_cargo_home/registry/cache" "$cargo_home/registry/cache"
    ln -s "$host_cargo_home/registry/index" "$cargo_home/registry/index"
fi
export CARGO_HOME="$cargo_home"
export CARGO_NET_OFFLINE=true

cmake -S "$work_root/xovi" -B "$work_root/xovi-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_TOOLCHAIN_FILE="$OECORE_NATIVE_SYSROOT/usr/share/cmake/OEToolchainConfig.cmake"
cmake --build "$work_root/xovi-build" --parallel

qrb="$work_root/extensions/qt-resource-rebuilder"
rm -rf "$qrb/qmldiff"
mkdir -p "$qrb/qmldiff"
cp -a "$work_root/qmldiff/." "$qrb/qmldiff/"
make -C "$qrb" clean >/dev/null 2>&1 || true
make -C "$qrb" XOVI_REPO="$work_root/xovi"

bridge="$work_root/bridge"
mkdir -p "$bridge"
cp "$workspace_root"/xovi/stock-menu/bridge/* "$bridge/"
python3 "$work_root/xovi/util/xovigen.py" \
    -o "$bridge/rm-android-session-bridge-xovi.cpp" \
    -H "$bridge/rm-android-session-bridge-xovi.hpp" \
    "$bridge/rm-android-session-bridge.xovi"
mkdir -p "$work_root/bridge-build"
(
    cd "$work_root/bridge-build"
    qmake "$bridge/rm-android-session-bridge.pro" \
        "QMAKE_CFLAGS+=$prefix_flags" "QMAKE_CXXFLAGS+=$prefix_flags"
    make -j"$(getconf _NPROCESSORS_ONLN)"
)

stage="$work_root/stage"
menu_root="$stage/usr/lib/remarkable-android/stock-menu"
service_root="$menu_root/services/xochitl.service"
install -D -m 0755 "$work_root/xovi-build/xovi.so" "$menu_root/xovi.so"
install -D -m 0755 "$qrb/qt-resource-rebuilder.so" \
    "$menu_root/extensions.d/qt-resource-rebuilder.so"
install -D -m 0755 "$work_root/bridge-build/rm-android-session-bridge.so" \
    "$menu_root/extensions.d/rm-android-session-bridge.so"
"$STRIP" --strip-debug \
    "$menu_root/xovi.so" \
    "$menu_root/extensions.d/qt-resource-rebuilder.so" \
    "$menu_root/extensions.d/rm-android-session-bridge.so"
for binary in \
    "$menu_root/xovi.so" \
    "$menu_root/extensions.d/qt-resource-rebuilder.so" \
    "$menu_root/extensions.d/rm-android-session-bridge.so"; do
    "$OBJCOPY" --remove-section .note.gnu.build-id "$binary"
done
# The menu patch follows the stock sidebar's QML structure, so it is selected by
# the stock base. Its installed name stays fixed for the session broker.
menu_patch="$workspace_root/$RM_STOCK_MENU_PATCH"
[[ "$RM_STOCK_MENU_PATCH" == xovi/stock-menu/*.qmd && -f "$menu_patch" ]] || {
    echo "Stock base $RM_STOCK_BASE_OS has no reviewed sidebar menu patch." >&2
    exit 1
}
install -D -m 0644 "$menu_patch" \
    "$menu_root/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd"
mkdir -p "$service_root"
ln -s ../../extensions.d "$service_root/extensions.d"
ln -s ../../exthome "$service_root/exthome"

licence_root="$stage/usr/share/licenses/remarkable-android-stock-menu"
install -D -m 0644 "$work_root/xovi/LICENSE" "$licence_root/XOVI-GPL-3.0.txt"
install -D -m 0644 "$work_root/extensions/LICENSE" \
    "$licence_root/rm-xovi-extensions-GPL-3.0.txt"
install -D -m 0644 "$work_root/qmldiff/LICENSE" \
    "$licence_root/QMLDiff-GPL-3.0.txt"
metadata="$work_root/qmldiff-metadata.json"
CARGO_NET_OFFLINE=true cargo metadata \
    --manifest-path "$qrb/qmldiff/Cargo.toml" --locked \
    --filter-platform aarch64-unknown-linux-gnu --format-version 1 \
    > "$metadata"
python3 - "$metadata" "$licence_root" <<'PY'
import json
import pathlib
import shutil
import sys

metadata_path, output_path = map(pathlib.Path, sys.argv[1:])
data = json.loads(metadata_path.read_text(encoding="utf-8"))
records = []
for package in sorted(data["packages"], key=lambda item: (item["name"], item["version"])):
    source = package.get("source") or ""
    if not source.startswith("registry+"):
        continue
    name = f'{package["name"]}-{package["version"]}'
    records.append(
        f'{name}\t{package.get("license") or "see included files"}\t{source}\n'
    )
    source_root = pathlib.Path(package["manifest_path"]).parent
    licence_files = sorted({
        path
        for pattern in ("LICENSE*", "LICENCE*", "COPYING*", "NOTICE*")
        for path in source_root.glob(pattern)
        if path.is_file()
    })
    if not licence_files:
        raise SystemExit(f"Rust dependency has no distributable licence file: {name}")
    destination = output_path / "Rust" / name
    destination.mkdir(parents=True, exist_ok=True)
    for path in licence_files:
        shutil.copy2(path, destination / path.name)
if not records:
    raise SystemExit("QMLDiff metadata contained no Rust dependencies")
(output_path / "RUST-DEPENDENCIES.tsv").write_text("".join(records), encoding="utf-8")
PY
cat > "$licence_root/NOTICE" <<EOF
The broker-owned stock-menu runtime includes:

XOVI                  $xovi_revision
https://github.com/asivery/xovi.git
GPL version 3

qt-resource-rebuilder $extensions_revision
https://github.com/asivery/rm-xovi-extensions.git
GPL version 3

QMLDiff               $qmldiff_revision
https://github.com/asivery/QMLDiff.git
GPL version 3 (statically linked into qt-resource-rebuilder)

The reMarkable Android QMLDiff patch and fixed-function session bridge are
original project code licensed under GPL-3.0-or-later. Corresponding source is
included with the release source archive.
EOF
chmod 0644 "$licence_root/NOTICE"

for binary in \
    "$menu_root/xovi.so" \
    "$menu_root/extensions.d/qt-resource-rebuilder.so" \
    "$menu_root/extensions.d/rm-android-session-bridge.so"; do
    readelf -h "$binary" | grep -Fq 'Machine:                           AArch64' || {
        echo "Stock-menu binary is not AArch64: $binary" >&2
        exit 1
    }
done
readelf -S "$menu_root/extensions.d/rm-android-session-bridge.so" |
    grep -Fq '.xovi' || {
        echo 'Stock-menu bridge lacks XOVI metadata sections' >&2
        exit 1
    }

rm -rf "$output_root"
mv "$stage" "$output_root"
trap - EXIT
rm -rf "$work_root"

checksum_tmp="$(mktemp "$workspace_root/build/.stock-menu-sha.XXXXXX")"
trap 'rm -f "$checksum_tmp"' EXIT
(
    cd "$output_root"
    find . -type f ! -name SHA256SUMS -print0 | sort -z |
        xargs -0 sha256sum
) > "$checksum_tmp"
mv "$checksum_tmp" "$output_root/SHA256SUMS"
trap - EXIT
echo "Stock-menu runtime written to $output_root"
