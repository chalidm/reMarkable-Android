#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Shared release gate: neither target may ship a development overlay.
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
android_output="$workspace_root/$RM_ANDROID_ARTIFACT_DIR"
runtime_output="$workspace_root/$RM_ANDROID_RUNTIME_DIR"
require_file() {
    [[ -f "$1" ]] || { echo "MISSING  $1" >&2; exit 1; }
}
require_file "$runtime_output/remarkable-android-overlay.squashfs"
release_marker="$(unsquashfs -cat "$runtime_output/remarkable-android-overlay.squashfs" \
    .remarkable-android-release 2>/dev/null || true)"
if [[ "$release_marker" != production-signed-full-rootfs ]]; then
    [[ "${RM_ALLOW_UNSIGNED_ANDROID_DEV:-0}" == 1 ]] || {
        echo "INVALID  $RM_DEVICE_FAMILY runtime is not the externally signed production image" >&2
        exit 1
    }
    echo "WARNING: explicitly permitted $RM_DEVICE_FAMILY development runtime; not publishable." >&2
    exit 0
fi
    [[ "$RM_ANDROID_VARIANT" == user ]] || {
        echo 'INVALID  a production runtime must be built from an Android user variant' >&2
        exit 1
    }
    signed_android_root="${RM_ANDROID_SIGNED_ROOT:-$aosp_root/$RM_ANDROID_OUT_DIR/target/product/$RM_ANDROID_PRODUCT/release-signed}"
    "$workspace_root/scripts/verify-signed-android-runtime.py" \
        --runtime-root "$runtime_output" \
        --signed-root "$signed_android_root" \
        --aosp-root "$aosp_root"
    "$workspace_root/scripts/verify-pristine-data-image.sh" \
        "$runtime_output/android-data.ext4"
    signature_checker="$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin/check_target_files_signatures"
    require_file "$signature_checker"
    # The distributable metadata deliberately uses non-key placeholders. Teach
    # AOSP's parser their suffixes instead of restoring private key paths or
    # skipping verification of the actual signed APK/APEX containers.
    PATH="$aosp_root/$RM_ANDROID_OUT_DIR/host/linux-x86/bin:$aosp_root/prebuilts/sdk/tools/linux/bin:$PATH" \
        "$signature_checker" \
        --public_key_suffix=_CERT_NOT_INCLUDED \
        --private_key_suffix=_KEY_NOT_INCLUDED \
        "$signed_android_root/signed-target-files.zip"

    # The release overlay is intentionally data-free: all Android code comes
    # from the complete externally signed image.  This makes it impossible to
    # replace a signed APK with a test-key hot-patch while keeping valid public
    # provenance beside it.
    python3 - "$runtime_output/remarkable-android-overlay.squashfs" <<'PY'
import subprocess
import sys

listing = subprocess.run(
    ["unsquashfs", "-ll", sys.argv[1]],
    check=True,
    capture_output=True,
    text=True,
).stdout
paths = set()
for line in listing.splitlines():
    marker = line.find("squashfs-root/")
    if marker >= 0:
        path = line[marker + len("squashfs-root/"):].split(" -> ", 1)[0].strip()
        if path:
            paths.add(path)
if paths != {".remarkable-android-release"}:
    raise SystemExit(f"production overlay contains unexpected members: {sorted(paths)}")
PY

    rootfs="$runtime_output/redroid-rootfs.squashfs"
    # Both targets must carry the small helper, never the third-party APKs.
    starter_check="$(mktemp -d "${TMPDIR:-/tmp}/rm-app-starters-check.XXXXXXXX")"
    trap 'rm -rf -- "$starter_check"' EXIT
    unsquashfs -cat "$rootfs" system/product/app/AppStarters/AppStarters.apk > "$starter_check/AppStarters.apk"
    python3 "$workspace_root/scripts/verify-app-starters.py" \
        --apk "$starter_check/AppStarters.apk" --aapt "$aosp_root/prebuilts/sdk/tools/linux/bin/aapt2"
    rm -rf -- "$starter_check"
    trap - EXIT
    python3 "$workspace_root/scripts/prepare-release-target-files.py" \
        --workspace-root "$workspace_root" --target "$RM_DEVICE_FAMILY" \
        --check-runtime "$rootfs"
    rootfs_listing="$(unsquashfs -ll "$rootfs")"
    system_properties="$(unsquashfs -cat "$rootfs" system/build.prop)"
    vendor_properties="$(unsquashfs -cat "$rootfs" vendor/build.prop)"
    grep -Fqx "ro.build.version.release=$RM_ANDROID_VERSION" <<< "$system_properties"
    grep -Fqx 'ro.build.type=user' <<< "$system_properties"
    grep -Fqx 'ro.build.tags=release-keys' <<< "$system_properties"
    if grep -Fq 'test-keys' <<< "$system_properties$vendor_properties"; then
        echo 'INVALID  production Android runtime still advertises test keys' >&2
        exit 1
    fi
    grep -Fqx "ro.product.model=$RM_ANDROID_DEVICE_NAME" <<< "$vendor_properties"
    grep -Fqx "ro.sf.lcd_density=$RM_ANDROID_DPI" <<< "$vendor_properties"
    grep -Fqx 'ro.surface_flinger.default_composition_pixel_format=4' \
        <<< "$vendor_properties"
    grep -q '/system/etc/permissions/remarkable-host-control.xml$' \
        <<< "$rootfs_listing"
    unsquashfs -cat "$rootfs" \
        system/etc/permissions/remarkable-host-control.xml |
        cmp -s "$workspace_root/android/vendor/remarkable/ferrari/permissions/remarkable-host-control.xml" - || {
        echo 'INVALID  signed runtime has stale Android host-control permissions' >&2
        exit 1
    }
    if grep -q 'WaveformLab' <<< "$rootfs_listing"; then
        echo 'INVALID  signed runtime contains the retired Waveform Lab app' >&2
        exit 1
    fi

    frame_client_library=libremarkable_frame_client.so
    if [[ "$RM_DEVICE_FAMILY" == chiappa ]]; then
        frame_client_library=libremarkable_frame_client_chiappa.so
    fi
    critical_android_files=(
        system/bin/surfaceflinger
        system/lib64/libhwui.so
        system/framework/services.jar
        "vendor/lib64/hw/hwcomposer.$RM_DEVICE_FAMILY.so"
        vendor/lib64/libhwc2on1adapter.so
        "vendor/lib64/$frame_client_library"
        vendor/etc/init/redroid.common.rc
    )
    if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
        critical_android_files+=(
            vendor/lib64/hw/gralloc.ferrari_gbm.so
        )
    fi
    for path in "${critical_android_files[@]}"; do
        require_file "$android_output/$path"
        unsquashfs -cat "$rootfs" "$path" |
            cmp -s "$android_output/$path" - || {
            echo "INVALID  signed runtime differs from exported build artifact: $path" >&2
            exit 1
        }
    done
    if [[ "$RM_ANDROID_GPU_MODE" == hardware ]]; then
        for mapping in \
                'vendor/lib64/egl/libEGL_mesa.so.1.0.0:vendor/lib64/egl/libEGL_mesa_rm_preserved.so' \
                'vendor/lib64/dri/libgallium_dri.so:vendor/lib64/dri/libgallium_dri_rm_preserved.so'; do
            runtime_path="${mapping%%:*}"
            built_path="${mapping#*:}"
            require_file "$android_output/$built_path"
            unsquashfs -cat "$rootfs" "$runtime_path" |
                cmp -s "$android_output/$built_path" - || {
                echo "INVALID  signed runtime differs from exported build artifact: $runtime_path" >&2
                exit 1
            }
        done
    fi
    "$workspace_root/scripts/audit-redistributed-licences.sh" "$rootfs"

echo "Verified production Android runtime for $RM_DEVICE_FAMILY"
