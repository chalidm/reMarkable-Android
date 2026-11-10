#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

export LC_ALL=C.UTF-8

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
for command in openssl python3 sha256sum tar unsquashfs; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing host-payload build dependency: $command" >&2
        exit 1
    }
done
# The repository carries the editable QML, not the generated Qt resource
# container. Rebuild it before copying the packaging tree into the payload.
"$workspace_root/xovi/appload-apps/switch-to-android/build.sh"
# A same-slot stock session must retain a way back to Android even when the
# owner has never installed AppLoad. Build the pinned GPL XOVI/QMLDiff runtime
# and the project's fixed-function menu bridge from locally verified source.
"$workspace_root/scripts/build-stock-menu.sh"
runtime_root="$workspace_root/$RM_ANDROID_RUNTIME_DIR"
final_root="$workspace_root/$RM_ANDROID_PAYLOAD_DIR"
mkdir -p "$workspace_root/build"
build_root="$(mktemp -d "$workspace_root/build/.payload.XXXXXX")"
root="$build_root/rootfs"
archive="$build_root/remarkable-android-host-payload.tar"
trap 'rm -rf "$build_root"' EXIT

runtime_assets=(
    redroid-rootfs.squashfs
    remarkable-android-overlay.squashfs
    android-data.ext4
)
for name in "${runtime_assets[@]}"; do
    artifact="$runtime_root/$name"
    sidecar="$artifact.sha256"
    [[ -f "$artifact" && -f "$sidecar" ]] || {
        echo "Missing prerequisite artifact or checksum: $artifact" >&2
        exit 1
    }
    read -r expected listed extra < "$sidecar"
    [[ -z "${extra:-}" && "$listed" == "$name" && "$expected" =~ ^[0-9a-f]{64}$ ]] || {
        echo "Malformed checksum sidecar: $sidecar" >&2
        exit 1
    }
    [[ "$(sha256sum "$artifact" | cut -d' ' -f1)" == "$expected" ]] || {
        echo "Checksum mismatch: $artifact" >&2
        exit 1
    }
done

# Do not package an OCI policy that Android init cannot honor.  This reads the
# exact base and overlay images selected above, so a new/changed init service
# cannot silently acquire a capability outside the container bounding set.
python3 "$workspace_root/scripts/verify-runtime-oci-contract.py" \
    --rootfs "$runtime_root/redroid-rootfs.squashfs" \
    --overlay "$runtime_root/remarkable-android-overlay.squashfs" \
    --config "$workspace_root/runtime/oci/config.json"

signing_provenance="$runtime_root/android-signing-provenance.json"
signing_provenance_sidecar="$signing_provenance.sha256"
runtime_provenance="$runtime_root/android-runtime-provenance.json"
runtime_provenance_sidecar="$runtime_provenance.sha256"
signed_android_root="${RM_ANDROID_SIGNED_ROOT:-$workspace_root/$RM_ANDROID_WORKTREE/$RM_ANDROID_OUT_DIR/target/product/$RM_ANDROID_PRODUCT/release-signed}"
if [[ "${RM_ALLOW_UNSIGNED_PAYLOAD_DEV:-0}" != 1 ]]; then
    [[ "$RM_ANDROID_VARIANT" == user ]] || {
        echo 'Public payload packaging requires an Android user build.' >&2
        exit 1
    }
    [[ -f "$signing_provenance" && -f "$signing_provenance_sidecar" &&
       -f "$runtime_provenance" && -f "$runtime_provenance_sidecar" ]] || {
        echo 'Production Android signing provenance is missing; refusing a test-key payload.' >&2
        exit 1
    }
    for signed_artifact in SIGNING-PROVENANCE.json signed-target-files.zip \
            signed-images.zip images/system.img images/vendor.img; do
        [[ -f "$signed_android_root/$signed_artifact" ]] || {
            echo "Signed Android input is missing: $signed_android_root/$signed_artifact" >&2
            exit 1
        }
    done
    "$workspace_root/scripts/verify-signed-android-runtime.py" \
        --runtime-root "$runtime_root" \
        --signed-root "$signed_android_root" \
        --aosp-root "$workspace_root/$RM_ANDROID_WORKTREE"
    (
        cd "$runtime_root"
        sha256sum --strict -c "$(basename "$signing_provenance_sidecar")"
        sha256sum --strict -c "$(basename "$runtime_provenance_sidecar")"
    )
    python3 - "$signing_provenance" <<'PY'
import json
import pathlib
import re
import sys

path = pathlib.Path(sys.argv[1])
data = json.loads(path.read_text(encoding="utf-8"))
expected = {
    "schema", "target_files_sha256", "requirements_sha256",
    "apk_certificate_sha256", "apk_public_key_sha256", "apex_public_key_sha256",
    "avb_public_key_sha256", "presigned_packages",
}
if not isinstance(data, dict) or set(data) != expected or data.get("schema") != 2:
    raise SystemExit("Android signing provenance has an unexpected schema")
digest = re.compile(r"^[0-9a-f]{64}$")
if not digest.fullmatch(str(data.get("target_files_sha256", ""))) or not digest.fullmatch(
        str(data.get("requirements_sha256", ""))):
    raise SystemExit("Android signing provenance has malformed release digests")
for name in (
        "apk_certificate_sha256", "apk_public_key_sha256",
        "apex_public_key_sha256"):
    values = data.get(name)
    if not isinstance(values, dict) or not values or any(
            not isinstance(key, str) or not digest.fullmatch(str(value))
            for key, value in values.items()):
            raise SystemExit(f"Android signing provenance has invalid {name}")
if set(data["apk_certificate_sha256"]) != set(data["apk_public_key_sha256"]):
    raise SystemExit("Android APK certificate/public-key provenance differs")
for partition, value in data.get("avb_public_key_sha256", {}).items():
    if (not isinstance(partition, str) or not isinstance(value, dict)
            or set(value) != {"algorithm", "public_key_sha256"}
            or not isinstance(value["algorithm"], str)
            or not digest.fullmatch(str(value["public_key_sha256"]))):
        raise SystemExit("Android signing provenance has invalid AVB metadata")
if not isinstance(data.get("presigned_packages"), list) or any(
        not isinstance(value, str) for value in data["presigned_packages"]):
    raise SystemExit("Android signing provenance has invalid presigned-package metadata")
serialized = json.dumps(data, sort_keys=True)
for forbidden in ("key_root", "private_key", ".pk8", "android-signing.json"):
    if forbidden in serialized:
        raise SystemExit(f"Android signing provenance leaks forbidden material: {forbidden}")
PY
    python3 - "$runtime_provenance" "$signing_provenance" \
            "$runtime_root/redroid-rootfs.squashfs" \
            "$runtime_root/remarkable-android-overlay.squashfs" \
            "$signed_android_root" <<'PY'
import hashlib
import json
import pathlib
import re
import sys

runtime_path, signing_path, rootfs, overlay, signed = map(pathlib.Path, sys.argv[1:])
data = json.loads(runtime_path.read_text(encoding="utf-8"))
expected = {
    "schema", "signing_provenance_sha256", "signed_target_files_sha256",
    "signed_images_sha256", "system_image_sha256", "vendor_image_sha256",
    "rootfs_sha256", "overlay_sha256",
}
digest_pattern = re.compile(r"^[0-9a-f]{64}$")
if (not isinstance(data, dict) or set(data) != expected or data.get("schema") != 1
        or any(not digest_pattern.fullmatch(str(data.get(key, "")))
               for key in expected - {"schema"})):
    raise SystemExit("Android runtime provenance has an unexpected schema")

def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()

for field, path in {
    "signing_provenance_sha256": signing_path,
    "signed_target_files_sha256": signed / "signed-target-files.zip",
    "signed_images_sha256": signed / "signed-images.zip",
    "system_image_sha256": signed / "images/system.img",
    "vendor_image_sha256": signed / "images/vendor.img",
    "rootfs_sha256": rootfs,
    "overlay_sha256": overlay,
}.items():
    if data[field] != digest(path):
        raise SystemExit(f"Android runtime provenance does not bind {field}")
serialized = json.dumps(data, sort_keys=True)
for forbidden in ("key_root", "private_key", ".pk8", "android-signing.json"):
    if forbidden in serialized:
        raise SystemExit(f"Android runtime provenance leaks forbidden material: {forbidden}")
PY
    [[ "$(unsquashfs -cat "$runtime_root/remarkable-android-overlay.squashfs" \
            .remarkable-android-release 2>/dev/null)" == \
        production-signed-full-rootfs ]] || {
        echo 'Release payload still contains the development Android overlay.' >&2
        exit 1
    }
    # Authentic is not the same as current: a previously signed image can
    # predate the APK identity/permission repair in the source being packaged.
    # Inspect the exact signed target-files inputs already bound to this
    # runtime, not whatever unsigned APKs happen to be in PRODUCT_OUT.
    auth_root="$build_root/signed-auth-check"
    python3 - "$signed_android_root/signed-target-files.zip" "$auth_root" \
        "$workspace_root/packaging/rootfs/usr/share/remarkable-android/host-app-auth.tsv" <<'PY'
from pathlib import Path
import re
import sys
import zipfile
archive, root, contract = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
members = ["framework/framework-res.apk", "app/EinkProvision/EinkProvision.apk"]
for line in contract.read_text().splitlines():
    if not line or line.startswith("#"):
        continue
    artifact = line.split("\t")[0]
    if not re.fullmatch(r"[A-Za-z]+", artifact):
        raise SystemExit("Invalid host-app contract artifact")
    members.append(f"priv-app/{artifact}/{artifact}.apk")
with zipfile.ZipFile(archive) as source:
    for member in members:
        target = root / "system" / member
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(source.read("SYSTEM/" + member))
PY
    python3 "$workspace_root/scripts/verify-host-app-auth.py" \
        --aapt2 "$workspace_root/$RM_ANDROID_WORKTREE/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/aapt2" \
        --android-output "$auth_root"
else
    echo 'WARNING: explicit development payload may contain public Android test keys.' >&2
fi

kernel_artifact="$workspace_root/$RM_KERNEL_ARTIFACT_DIR/$RM_KERNEL_FIT_OUTPUT"
target_stage="$workspace_root/$RM_HOST_TARGET_STAGE_DIR"
stock_menu="$workspace_root/$RM_STOCK_MENU_BUILD_DIR"
for required in "$kernel_artifact" \
                "$target_stage/usr/sbin/rm-slotctl" \
                "$target_stage/usr/sbin/rm-slotctl.sha256" \
                "$target_stage/usr/sbin/rm-androidd" \
                "$target_stage/usr/sbin/rm-androidd.sha256" \
                "$target_stage/usr/sbin/rm-android-displayd" \
                "$target_stage/usr/sbin/rm-android-displayd.sha256" \
                "$target_stage/usr/sbin/rm-android-startup-gate" \
                "$target_stage/usr/sbin/rm-android-startup-gate.sha256" \
                "$target_stage/usr/sbin/rm-android-home-unlock" \
                "$target_stage/usr/sbin/rm-android-home-unlock.sha256" \
                "$target_stage/usr/sbin/rm-inkd" \
                "$target_stage/usr/sbin/rm-inkd.sha256" \
                "$target_stage/usr/sbin/rm-android-sleepd" \
                "$target_stage/usr/sbin/rm-android-sleepd.sha256" \
                "$target_stage/usr/sbin/iptables" \
                "$target_stage/usr/sbin/xtables-legacy-multi" \
                "$target_stage/usr/sbin/xtables-legacy-multi.sha256" \
                "$target_stage/usr/lib/remarkable-android/bin/ip" \
                "$target_stage/usr/lib/remarkable-android/bin/ip.sha256" \
                "$stock_menu/usr/lib/remarkable-android/stock-menu/xovi.so" \
                "$stock_menu/usr/lib/remarkable-android/stock-menu/extensions.d/qt-resource-rebuilder.so" \
                "$stock_menu/usr/lib/remarkable-android/stock-menu/extensions.d/rm-android-session-bridge.so" \
                "$stock_menu/usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd"; do
    [[ -f "$required" ]] || { echo "Missing prerequisite artifact: $required" >&2; exit 1; }
done
(cd "$target_stage/usr/sbin" && sha256sum --strict -c rm-slotctl.sha256)
(cd "$target_stage/usr/sbin" && sha256sum --strict -c rm-androidd.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c rm-android-displayd.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c rm-android-startup-gate.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c rm-android-home-unlock.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c rm-inkd.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c rm-android-sleepd.sha256)
(cd "$target_stage/usr/sbin" && \
    sha256sum --strict -c xtables-legacy-multi.sha256)
(cd "$target_stage/usr/lib/remarkable-android/bin" && \
    sha256sum --strict -c ip.sha256)

# The target stage is intentionally separate for Ferrari and Chiappa, but an
# old or manually copied stage can still be internally valid.  Reject that
# cross-device mix before it enters a privileged host payload: sleepd keeps a
# fail-closed wake lock until this exact panel PMIC reports its settle boundary.
panel_i2c_device=1-0048
other_panel_i2c_device=0-0048
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    panel_i2c_device=0-0048
    other_panel_i2c_device=1-0048
fi
sleepd_binary="$target_stage/usr/sbin/rm-android-sleepd"
if ! {
    grep -aFxq "/sys/bus/i2c/devices/$panel_i2c_device/vpdd_timeout_ms" \
        < <(strings "$sleepd_binary") &&
        grep -aFxq "$panel_i2c_device" < <(strings "$sleepd_binary") &&
        ! grep -aFxq "/sys/bus/i2c/devices/$other_panel_i2c_device/vpdd_timeout_ms" \
            < <(strings "$sleepd_binary") &&
        ! grep -aFxq "$other_panel_i2c_device" < <(strings "$sleepd_binary")
}; then
    echo "Sleep coordinator in the host stage does not match $RM_DEVICE_FAMILY." >&2
    exit 1
fi

# The stock root is usr-merged: /lib, /bin and /sbin are symlinks into /usr.
# A tar member named ./lib/ replaces that symlink with a real directory on
# extraction, which removes /lib/ld-linux-aarch64.so.1 and /lib/firmware from
# the deployed image.  Everything this payload ships therefore lives under
# /usr, and the archive is asserted to contain no usr-merged top-level name.
mkdir -p "$root/usr/sbin" "$root/usr/lib" "$root/usr/lib/remarkable-android/oci"
cp -a "$workspace_root/packaging/rootfs/." "$root/"
# Behaviour that depends on the stock release is an explicit overlay selected
# by the stock base (packaging/stock-overlays/README.md), never a silent
# difference inside the common tree.
case "${RM_STOCK_CGROUP_HIERARCHY:-}" in
    hybrid) ;;
    unified)
        cp -a "$workspace_root/packaging/stock-overlays/cgroup-unified/." "$root/"
        ;;
    *)
        echo "Stock base $RM_STOCK_BASE_OS does not declare its cgroup hierarchy" >&2
        exit 1
        ;;
esac
cp -a "$target_stage/." "$root/"
cp -a "$stock_menu/usr/." "$root/usr/"
cp "$workspace_root/runtime/oci/config.json" "$root/usr/lib/remarkable-android/oci/config.json"
if [[ "${RM_ALLOW_UNSIGNED_PAYLOAD_DEV:-0}" != 1 ]]; then
    install -D -m 0444 "$signing_provenance" \
        "$root/usr/share/doc/remarkable-android/android-signing-provenance.json"
    install -D -m 0444 "$runtime_provenance" \
        "$root/usr/share/doc/remarkable-android/android-runtime-provenance.json"
fi
python3 - "$root/usr/lib/remarkable-android/oci/config.json" \
    "$RM_ANDROID_WIDTH" "$RM_ANDROID_HEIGHT" "$RM_ANDROID_DPI" \
    "$RM_ANDROID_FPS" "$RM_ANDROID_GPU_MODE" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
values = {
    "androidboot.redroid_width": sys.argv[2],
    "androidboot.redroid_height": sys.argv[3],
    "androidboot.redroid_dpi": sys.argv[4],
    "androidboot.redroid_fps": sys.argv[5],
    "androidboot.redroid_gpu_mode": sys.argv[6],
}
config = json.loads(path.read_text(encoding="utf-8"))
args = config["process"]["args"]
seen = set()
for index, argument in enumerate(args):
    key, separator, _ = argument.partition("=")
    if separator and key in values:
        args[index] = f"{key}={values[key]}"
        seen.add(key)
missing = set(values) - seen
if missing:
    raise SystemExit(f"OCI template lacks target settings: {sorted(missing)}")
path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
PY
asset_manifest="$root/usr/lib/remarkable-android/runtime-assets.sha256"
for name in redroid-rootfs.squashfs remarkable-android-overlay.squashfs; do
    read -r expected listed extra < "$runtime_root/$name.sha256"
    printf '%s  %s\n' "$expected" "$name" >> "$asset_manifest"
done
chmod 0444 "$asset_manifest"

# The transparent standby marker displayd composites over the panel backend's
# last successfully submitted frame. Generated here instead of checked in: it
# is a target-sized raw RGBA
# frame fully determined by the generator script and the pinned DejaVu face.
# It must land in the image's own /var/lib - at runtime the host mounts a
# volatile overlay (upperdir on the /var/volatile tmpfs) over that directory,
# so anything written there after boot disappears on the next reboot; only
# the lower, image-resident copy this payload ships is durable.
python3 "$workspace_root/scripts/make-standby-overlay.py" \
    --width "$RM_ANDROID_WIDTH" --height "$RM_ANDROID_HEIGHT" \
    --output "$root/var/lib/remarkable-android/standby-overlay.rgba" || {
    echo "Standby overlay generation failed (needs python3-pillow and DejaVu Sans)" >&2
    exit 1
}
chmod 0644 "$root/var/lib/remarkable-android/standby-overlay.rgba"

runc="$workspace_root/downloads/runc.arm64"
expected_runc=ea54032310588e115633aa2f4bba8bf9500257f657e1deca88df5778775138db
[[ -f "$runc" ]] || { echo "Missing pinned ARM64 OCI runtime: $runc" >&2; exit 1; }
actual_runc="$(sha256sum "$runc" | cut -d' ' -f1)"
[[ "$actual_runc" == "$expected_runc" ]] || { echo "Pinned runc hash mismatch" >&2; exit 1; }
install -D -m 0755 "$runc" "$root/usr/bin/runc"

install -D -m 0644 "$kernel_artifact" "$root/$RM_KERNEL_BOOT_PATH"
cp -a "$workspace_root/$RM_KERNEL_ARTIFACT_DIR/modules/lib/modules" "$root/usr/lib/"
readarray -t kernel_release_dirs < <(
    find "$workspace_root/$RM_KERNEL_ARTIFACT_DIR/modules/lib/modules" \
        -mindepth 1 -maxdepth 1 -type d -printf '%f\n'
)
[[ "${#kernel_release_dirs[@]}" == 1 && "${kernel_release_dirs[0]}" =~ ^[A-Za-z0-9._+-]+$ ]] || {
    echo "Kernel artifact must contain exactly one safe module release directory" >&2
    exit 1
}
printf '%s\n' "${kernel_release_dirs[0]}" > "$root/usr/lib/remarkable-android/kernel-release"
# modules_install creates development-only build/source links. They either
# expose the builder's absolute workspace or point at source unavailable on a
# user's tablet; neither belongs in a release payload.
rm -f \
    "$root/usr/lib/modules/${kernel_release_dirs[0]}/build" \
    "$root/usr/lib/modules/${kernel_release_dirs[0]}/source"

# Root extracts this tar with privilege. Keep its link graph entirely
# relative and lexically inside the archive root so a signed payload cannot
# redirect a later member into the stock filesystem outside its staging tree.
python3 - "$root" <<'PY'
import os
import pathlib
import posixpath
import sys

root = pathlib.Path(sys.argv[1])
for link in sorted(path for path in root.rglob("*") if path.is_symlink()):
    target = os.readlink(link)
    relative = link.relative_to(root).as_posix()
    if not target or target.startswith("/") or "\0" in target:
        raise SystemExit(f"Payload has an unsafe symlink: {relative} -> {target}")
    resolved = posixpath.normpath(posixpath.join(posixpath.dirname(relative), target))
    if resolved == ".." or resolved.startswith("../"):
        raise SystemExit(f"Payload symlink escapes the archive root: {relative} -> {target}")
PY

# Fail closed on the usr-merge trap: a member named ./lib, ./bin or ./sbin
# would replace the stock symlink with a real directory on extraction and take
# the dynamic loader and /lib/firmware out of the deployed image.
for merged in lib bin sbin; do
    [[ -e "$root/$merged" ]] && {
        echo "Payload must not contain a top-level /$merged; the stock root is usr-merged." >&2
        exit 1
    }
done
[[ -d "$root/usr/lib/modules" ]] || {
    echo "Kernel modules must be staged under usr/lib/modules." >&2
    exit 1
}

# The host payload is a separate release artifact from corresponding source,
# so enforce the no-secret boundary here too.  Public fingerprints are copied
# above; production sidecars and any private-key representation are forbidden.
python3 - "$root" <<'PY'
import json
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
private_suffixes = {
    ".pk8", ".pem", ".key", ".jks", ".keystore", ".p12", ".pfx",
}
private_markers = re.compile(
    br"-----BEGIN (?:RSA |EC |ENCRYPTED )?PRIVATE KEY-----"
)
for path in root.rglob("*"):
    if not path.is_file() or path.is_symlink():
        continue
    relative = path.relative_to(root).as_posix()
    if path.suffix.lower() in private_suffixes:
        raise SystemExit(f"Payload contains signing-key material: {relative}")
    if path.name in {"android-signing.json", "release-signing.json"}:
        raise SystemExit(f"Payload contains a private signing sidecar: {relative}")
    if path.stat().st_size <= 16 * 1024 * 1024:
        data = path.read_bytes()
        if private_markers.search(data):
            raise SystemExit(f"Payload contains a private PEM block: {relative}")
        if data.lstrip().startswith(b"{"):
            try:
                candidate = json.loads(data)
            except (UnicodeDecodeError, json.JSONDecodeError):
                candidate = None
            if isinstance(candidate, dict) and {
                    "key_root", "requirements_sha256", "apk_certificates",
                    "apex_payload_keys", "avb_keys",
            }.issubset(candidate):
                raise SystemExit(f"Payload contains an Android signing sidecar: {relative}")
PY

# Private build stages may be 0700. Those modes must never become tablet /.
python3 "$workspace_root/scripts/host-payload-permissions.py" --normalize-stage "$root"
tar --sort=name --mtime='UTC 1970-01-01' --owner=0 --group=0 --numeric-owner \
    -cf "$archive" -C "$root" .
python3 "$workspace_root/scripts/host-payload-permissions.py" --verify-archive "$archive"

tar tf "$archive" | grep -qE '^\./(lib|bin|sbin)/' && {
    echo "Payload archive shadows a usr-merged top-level symlink." >&2
    exit 1
}
rm -rf "$root"
(
    cd "$build_root"
    sha256sum "$(basename "$archive")" > "$(basename "$archive").sha256"
)
for name in "${runtime_assets[@]}"; do
    cp --sparse=always "$runtime_root/$name" "$build_root/$name"
    (cd "$build_root" && sha256sum "$name" > "$name.sha256")
done
(
    cd "$build_root"
    sha256sum remarkable-android-host-payload.tar redroid-rootfs.squashfs \
        remarkable-android-overlay.squashfs android-data.ext4 \
        > SHA256SUMS
)
rm -rf "$final_root"
mkdir -p "$(dirname "$final_root")"
mv "$build_root" "$final_root"
trap - EXIT
echo "Host payload and encrypted-home assets written to $final_root"
