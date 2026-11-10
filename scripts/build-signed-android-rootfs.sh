#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -Eeuo pipefail
umask 077

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
product_out="$aosp_root/$RM_ANDROID_OUT_DIR/target/product/$RM_ANDROID_PRODUCT"
signed_root="${1:-$product_out/release-signed}"
runtime_root="${2:-$workspace_root/$RM_ANDROID_RUNTIME_DIR}"
images="$signed_root/images"
rootfs="$runtime_root/redroid-rootfs.squashfs"
overlay="$runtime_root/remarkable-android-overlay.squashfs"

for command in mount umount tar mksquashfs sha256sum e2fsck file sudo python3; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing signed-rootfs build dependency: $command" >&2
        exit 1
    }
done
[[ "$RM_ANDROID_VARIANT" == user ]] || {
    echo 'A deployable rootfs requires an Android user build.' >&2
    exit 1
}
for required in "$signed_root/SHA256SUMS" "$signed_root/SIGNING-PROVENANCE.json" \
                "$images/system.img" "$images/vendor.img"; do
    [[ -f "$required" ]] || { echo "Missing signed Android artifact: $required" >&2; exit 1; }
done
(
    cd "$signed_root"
    sha256sum --strict -c SHA256SUMS
)
for image in system vendor; do
    file "$images/$image.img" | grep -Eq 'Linux rev 1\.0 ext[234] filesystem' || {
        echo "Signed $image image is not a raw ext filesystem." >&2
        exit 1
    }
    # Status 0 is clean; status 1 means e2fsck would make benign corrections.
    # Release images must be clean and immutable, so even status 1 is rejected.
    sudo e2fsck -fn "$images/$image.img" >/dev/null
done

mkdir -p "$runtime_root"
stage="$(mktemp -d "$runtime_root/.signed-rootfs.XXXXXX")"
mount_root="$stage/mounts"
mkdir -p "$mount_root/system" "$mount_root/vendor" "$stage/overlay"
system_mounted=0
vendor_mounted=0
cleanup() {
    local status=$?
    if (( vendor_mounted )); then sudo umount "$mount_root/vendor" || true; fi
    if (( system_mounted )); then sudo umount "$mount_root/system" || true; fi
    rm -rf -- "$stage"
    exit "$status"
}
trap cleanup EXIT

sudo mount -o loop,ro,nosuid,nodev "$images/system.img" "$mount_root/system"
system_mounted=1
sudo mount -o loop,ro,nosuid,nodev "$images/vendor.img" "$mount_root/vendor"
vendor_mounted=1

# Run tar as root only for read access to Android's ownership/xattrs. Private
# signing keys are not arguments, inputs or environment to this phase. The
# two mounted images are combined exactly as reDroid documents: the vendor
# partition replaces system's empty /vendor mountpoint. mksquashfs consumes
# numeric ownership and security xattrs directly from the stream.
(
    cd "$mount_root"
    sudo tar --numeric-owner --xattrs --xattrs-include='*' --acls --selinux \
        --exclude='vendor/lost+found' --exclude='./lost+found' \
        --exclude='./vendor' -cf - vendor -C system .
) | mksquashfs - "$stage/redroid-rootfs.squashfs" \
        -tar -noappend -comp zstd -all-time 0 -mkfs-time 0 -no-progress

sudo umount "$mount_root/vendor"
vendor_mounted=0
sudo umount "$mount_root/system"
system_mounted=0

# The release overlay intentionally contains no Android binaries. Development
# hot-patches may still supply a separately verified overlay at runtime, but
# the installer payload always boots this complete production-signed image.
printf '%s\n' 'production-signed-full-rootfs' > "$stage/overlay/.remarkable-android-release"
mksquashfs "$stage/overlay" "$stage/remarkable-android-overlay.squashfs" \
    -noappend -comp zstd -all-root -all-time 0 -mkfs-time 0 -no-progress

python3 - "$signed_root" "$stage/redroid-rootfs.squashfs" \
        "$stage/remarkable-android-overlay.squashfs" \
        > "$stage/ANDROID-RUNTIME-PROVENANCE.json" <<'PY'
import hashlib
import json
import pathlib
import sys

signed, rootfs, overlay = map(pathlib.Path, sys.argv[1:])

def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()

document = {
    "schema": 1,
    "signing_provenance_sha256": digest(signed / "SIGNING-PROVENANCE.json"),
    "signed_target_files_sha256": digest(signed / "signed-target-files.zip"),
    "signed_images_sha256": digest(signed / "signed-images.zip"),
    "system_image_sha256": digest(signed / "images/system.img"),
    "vendor_image_sha256": digest(signed / "images/vendor.img"),
    "rootfs_sha256": digest(rootfs),
    "overlay_sha256": digest(overlay),
}
print(json.dumps(document, indent=2, sort_keys=True))
PY

mv -f "$stage/redroid-rootfs.squashfs" "$rootfs"
mv -f "$stage/remarkable-android-overlay.squashfs" "$overlay"
install -m 0444 "$signed_root/SIGNING-PROVENANCE.json" \
    "$runtime_root/android-signing-provenance.json"
install -m 0444 "$stage/ANDROID-RUNTIME-PROVENANCE.json" \
    "$runtime_root/android-runtime-provenance.json"
(
    cd "$runtime_root"
    sha256sum "$(basename "$rootfs")" > "$(basename "$rootfs").sha256"
    sha256sum "$(basename "$overlay")" > "$(basename "$overlay").sha256"
    sha256sum android-signing-provenance.json > android-signing-provenance.json.sha256
    sha256sum android-runtime-provenance.json > android-runtime-provenance.json.sha256
)
trap - EXIT
rm -rf -- "$stage"
echo "Built production-signed Android rootfs: $rootfs"
