#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The two products share one source checkout and a generated target selector.
# Serialize the entire selector/build/export boundary so a Ferrari build can
# never change family underneath a concurrent Chiappa build (or vice versa).
command -v flock >/dev/null 2>&1 || {
    echo 'Missing Android build dependency: flock' >&2
    exit 1
}
mkdir -p "$workspace_root/build"
exec 9>"$workspace_root/build/.android-target-build.lock"
flock -n 9 || {
    echo 'Another Android target build is already using the shared AOSP checkout.' >&2
    exit 1
}
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"

if [[ "${RM_ANDROID_UNSIGNED_ONLY:-0}" != 1 && -z "${RM_ANDROID_SIGNING_CONFIG:-}" ]]; then
    echo 'Release Android builds require RM_ANDROID_SIGNING_CONFIG.' >&2
    echo 'It must point to the owner-only sidecar and keys outside both source trees.' >&2
    echo 'Use RM_ANDROID_UNSIGNED_ONLY=1 only to produce target-files for first-time key generation.' >&2
    exit 1
fi
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
product="$RM_ANDROID_PRODUCT"
variant="$RM_ANDROID_VARIANT"
jobs="${RM_ANDROID_BUILD_JOBS:-$(nproc)}"
webview_apk="$aosp_root/external/chromium-webview/prebuilt/arm64/webview.apk"
export PATH="$workspace_root/tools/host-bin:$aosp_root/prebuilts/build-tools/linux-x86/bin:$PATH"
# shellcheck disable=SC1091
source "$workspace_root/scripts/android-build-environment.sh"
# AOSP's interactive wrapper probes terminal capabilities after every build.
# Complete release builds also run from non-interactive CI/installer shells,
# where that cosmetic probe can fail after a successful compile and suppress
# artifact validation.  Keep the underlying build output while bypassing only
# the colour/timing wrapper.
export ANDROID_QUIET_BUILD=true

[[ -f "$pinned_manifest" ]] || {
    echo "Pinned source manifest is missing; complete scripts/sync-aosp.sh first." >&2
    exit 1
}
for command in bash git make python3 zip ninja bison flex gperf realpath; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing Android build dependency: $command" >&2
        exit 1
    }
done

[[ -f "$webview_apk" ]] || {
    echo "ARM64 WebView APK is missing; run scripts/sync-aosp.sh first." >&2
    exit 1
}
if ! unzip -tqq "$webview_apk"; then
    echo "ARM64 WebView is still a Git LFS pointer; run scripts/sync-aosp.sh first." >&2
    exit 1
fi

"$workspace_root/scripts/apply-redroid-patches.sh"
"$workspace_root/scripts/apply-local-android-patches.sh"
"$workspace_root/scripts/install-aosp-overlay.sh"
"$workspace_root/scripts/install-aosp-host-compat.sh"
if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
    # These five modules are now part of the complete Ferrari product rather
    # than relying on stale output from a previous focused module build.
    RM_ANDROID_MESON_BIN="$(command -v meson || true)"
    RM_ANDROID_NINJA_BIN="$(command -v ninja || true)"
    [[ -n "$RM_ANDROID_MESON_BIN" && -n "$RM_ANDROID_NINJA_BIN" ]] || {
        echo 'Missing Mesa build tools: meson and ninja' >&2
        exit 1
    }
    export RM_ANDROID_MESON_BIN RM_ANDROID_NINJA_BIN
    "$workspace_root/scripts/prepare-mesa-preserved.sh"
fi

cd "$aosp_root"
# AOSP's envsetup and its generated shell functions intentionally probe unset
# variables; keep errexit/pipefail, but do not impose nounset on that interface.
set +u
# shellcheck disable=SC1091
source build/envsetup.sh
lunch "$product-$variant"
# Product output is not self-cleaning: files installed by an earlier lunch can
# remain under PRODUCT_OUT even when the current product no longer selects the
# module, and image assembly may then pick up a target-inappropriate library.
# Keep all expensive Soong intermediates, but rebuild the installed staging
# tree at every complete product boundary so Ferrari GPU modules can never
# leak into a Chiappa image (or vice versa).
m installclean
m -j"$jobs"
# A release is signed from target-files, never from individual APKs copied out
# of PRODUCT_OUT. This lets releasetools consistently replace platform, OTA,
# APEX-container and APEX-payload identities before it rebuilds the images.
m -j"$jobs" target-files-package otatools-package

# The cache may be reached through a symlink from a clean publication checkout.
# Compare canonical paths on both sides of the archive containment check below.
output="$(realpath -e "$OUT_DIR/target/product/$product")"
# AOSP does not expose BUILT_TARGET_FILES_PACKAGE through get_build_var for
# this product. Resolve it only after the goal succeeds, within the exact
# product intermediate directory, and bind it byte-for-byte to the generated
# system/vendor build properties plus the emitted image geometry. AOSP rebuilds
# the ext images while assembling target-files, so their filesystem bytes are
# intentionally not stable even though their input trees are identical. The
# build-property files carry the unique build timestamp/fingerprint and remain
# byte-identical in both outputs. This rejects stale userdebug/user packages
# even if a shared OUT_DIR happens to retain them.
unsigned_target_files="$(python3 - "$output" "$product" "$variant" <<'PY'
import pathlib
import sys
import zipfile

product_out = pathlib.Path(sys.argv[1]).resolve(strict=True)
product, variant = sys.argv[2:]
candidate_root = product_out / "obj/PACKAGING/target_files_intermediates"

expected_properties = {
    "SYSTEM/build.prop": (product_out / "system/build.prop").read_bytes(),
    "VENDOR/build.prop": (product_out / "vendor/build.prop").read_bytes(),
}
expected_image_sizes = {
    "IMAGES/system.img": (product_out / "system.img").stat().st_size,
    "IMAGES/vendor.img": (product_out / "vendor.img").stat().st_size,
}
matches = []
for candidate in sorted(candidate_root.glob("*.zip")):
    if candidate.is_symlink() or not candidate.is_file():
        continue
    try:
        with zipfile.ZipFile(candidate) as archive:
            names = set(archive.namelist())
            build_prop_name = next(
                (name for name in ("SYSTEM/build.prop", "SYSTEM/system/build.prop")
                 if name in names),
                None,
            )
            if (
                build_prop_name is None
                or not set(expected_properties) <= names
                or not set(expected_image_sizes) <= names
            ):
                continue
            properties = {}
            for line in archive.read(build_prop_name).decode("utf-8", "strict").splitlines():
                key, separator, value = line.partition("=")
                if separator:
                    properties[key] = value
            if properties.get("ro.build.type") != variant:
                continue
            if properties.get("ro.product.name") not in {product, None}:
                continue
            properties_match = all(
                archive.read(name) == expected
                for name, expected in expected_properties.items()
            )
            image_geometry_matches = all(
                archive.getinfo(name).file_size == expected
                for name, expected in expected_image_sizes.items()
            )
            if properties_match and image_geometry_matches:
                matches.append(candidate.resolve(strict=True))
    except (OSError, UnicodeError, zipfile.BadZipFile):
        continue
if len(matches) != 1:
    raise SystemExit(
        f"expected one target-files archive bound to current {variant} images, found {len(matches)}"
    )
print(matches[0])
PY
)"
case "$unsigned_target_files" in
    "$output"/obj/PACKAGING/target_files_intermediates/*.zip) ;;
    *) echo "Unsafe target-files output path: $unsigned_target_files" >&2; exit 1 ;;
esac
frame_client_library=libremarkable_frame_client.so
if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
    frame_client_library=libremarkable_frame_client_chiappa.so
fi
for required in "$output/system.img" "$output/vendor.img" \
                "$output/vendor/lib64/hw/hwcomposer.$RM_DEVICE_FAMILY.so" \
                "$output/vendor/lib64/libhwc2on1adapter.so" \
                "$output/vendor/lib64/$frame_client_library"; do
    [[ -f "$required" ]] || { echo "Android build omitted required artifact: $required" >&2; exit 1; }
done
if [[ "$RM_DEVICE_FAMILY" == chiappa &&
      -e "$output/vendor/lib64/hw/gralloc.ferrari_gbm.so" ]]; then
    echo "Chiappa build incorrectly installed the etnaviv-only Ferrari gralloc." >&2
    exit 1
fi
"$workspace_root/scripts/export-android-artifacts.sh" "$output"

[[ -f "$unsigned_target_files" ]] || {
    echo "Android build omitted the configured target-files package: $unsigned_target_files" >&2
    exit 1
}
if [[ "${RM_ANDROID_UNSIGNED_ONLY:-0}" == 1 ]]; then
    echo "Unsigned target-files package: $unsigned_target_files"
    echo 'No deployable payload was produced. Generate or update an external key set with:'
    echo "  scripts/android-signing-policy.py generate --target-files '$unsigned_target_files' --workspace-root '$workspace_root' --aosp-root '$aosp_root' --output /absolute/private/key/directory"
else
    "$workspace_root/scripts/sign-android-target-files.sh" "$unsigned_target_files"
fi
echo "$RM_DEVICE_MARKETING_NAME Android $RM_ANDROID_VERSION build completed at $output"
