#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
archive="$workspace_root/$RM_ANDROID_OCI_ARCHIVE"
build_root="${RM_RUNTIME_BUILD_DIR:-$workspace_root/$RM_ANDROID_RUNTIME_DIR}"
rootfs_image="$build_root/redroid-rootfs.squashfs"
data_image="$build_root/android-data.ext4"

if [[ "${RM_ALLOW_UNSIGNED_ANDROID_DEV:-0}" != 1 ]]; then
    # Release path: the complete Android user image is rebuilt by AOSP
    # releasetools with the external production key set. It must never be
    # combined with the pinned public test-key OCI image below.
    "$workspace_root/scripts/build-signed-android-rootfs.sh" \
        "${RM_ANDROID_SIGNED_ROOT:-}" "$build_root"
else
    echo 'WARNING: building the explicit unsigned/test-key development runtime.' >&2
    rm -f "$build_root/android-signing-provenance.json" \
        "$build_root/android-signing-provenance.json.sha256" \
        "$build_root/android-runtime-provenance.json" \
        "$build_root/android-runtime-provenance.json.sha256"

for command in python3 tar gzip mksquashfs; do
    command -v "$command" >/dev/null 2>&1 || { echo "Missing runtime build dependency: $command" >&2; exit 1; }
done
"$workspace_root/scripts/verify-assets.sh"
mkdir -p "$build_root"
temporary_dir="$(mktemp -d "$build_root/.runtime-image.XXXXXX")"
trap 'rm -rf "$temporary_dir"' EXIT
oci_root="$temporary_dir/oci"
layer_file="$temporary_dir/redroid-layer.tar.gz"
mkdir -p "$oci_root"
tar xf "$archive" -C "$oci_root"

readarray -t digests < <(python3 - "$oci_root" <<'PY'
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
index = json.loads((root / "index.json").read_text())
if len(index.get("manifests", [])) != 1:
    raise SystemExit("OCI archive must contain exactly one platform manifest")
manifest_digest = index["manifests"][0]["digest"]
manifest = json.loads((root / "blobs" / "sha256" / manifest_digest.split(":", 1)[1]).read_text())
layers = manifest.get("layers", [])
if len(layers) != 1 or layers[0].get("mediaType") != "application/vnd.oci.image.layer.v1.tar+gzip":
    raise SystemExit("Pinned reDroid image no longer has the expected single gzip layer")
print(manifest_digest)
print(layers[0]["digest"])
PY
)
if [[ "${digests[0]}" != "$RM_ANDROID_OCI_DIGEST" ]]; then
    echo "OCI platform digest does not match the pinned target manifest" >&2
    exit 1
fi
cp "$oci_root/blobs/sha256/${digests[1]#sha256:}" "$layer_file"
# Subtract the reviewed prune set as the layer streams past. The pinned OCI
# archive is untouched; this only shapes the squashfs built from it, and the
# filter fails the build if the pinned image no longer matches the reviewed
# set. Both targets use the same pinned reDroid base layer, so this manifest is
# intentionally shared even though its historical filename contains ferrari.
prune_manifest="$workspace_root/manifests/redroid-base-prune-ferrari.txt"
prune_report="$build_root/redroid-base-prune.report.txt"
[[ -f "$prune_manifest" ]] || {
    echo "Missing reviewed reDroid base prune manifest: $prune_manifest" >&2
    exit 1
}
set -o pipefail
gzip -dc "$layer_file" \
    | python3 "$workspace_root/scripts/prune-base-layer.py" "$prune_manifest" "$prune_report" \
    | mksquashfs - "$temporary_dir/rootfs.squashfs" \
    -tar -noappend -comp zstd -all-time 0 -mkfs-time 0 -no-progress
mv -f "$temporary_dir/rootfs.squashfs" "$rootfs_image"
(
    cd "$(dirname "$rootfs_image")"
    sha256sum "$(basename "$rootfs_image")" > "$(basename "$rootfs_image").sha256"
)
echo "Prepared immutable reDroid root filesystem: $rootfs_image"

if [[ -d "$workspace_root/$RM_ANDROID_ARTIFACT_DIR" ]]; then
    "$workspace_root/scripts/build-android-overlay.sh"
else
    echo "Android integration output is not built yet; custom runtime overlay deferred." >&2
fi
fi

if [[ ! -e "$data_image" ]]; then
    "$workspace_root/scripts/create-data-image.sh" "$data_image"
else
    sidecar="$data_image.sha256"
    [[ -f "$sidecar" ]] || {
        echo "Existing persistent data image has no checksum sidecar: $data_image" >&2
        exit 1
    }
    read -r expected listed extra < "$sidecar"
    [[ -z "${extra:-}" && "$listed" == "$(basename "$data_image")" &&
       "$expected" =~ ^[0-9a-f]{64}$ &&
       "$(sha256sum "$data_image" | cut -d' ' -f1)" == "$expected" ]] || {
        echo "Existing persistent data image checksum is invalid; refusing to replace it." >&2
        exit 1
    }
    echo "Preserved verified persistent Android data image: $data_image"
fi
if [[ "${RM_ALLOW_UNSIGNED_ANDROID_DEV:-0}" != 1 ]]; then
    "$workspace_root/scripts/verify-pristine-data-image.sh" "$data_image"
fi
