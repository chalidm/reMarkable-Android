#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"

mode=compile
if [[ "${1:-}" == --check ]]; then
    mode=check
    shift
fi
artifact_root="${1:-$workspace_root/$RM_ANDROID_ARTIFACT_DIR}"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
android_out_root="$aosp_root/$RM_ANDROID_OUT_DIR"
archive="$workspace_root/$RM_ANDROID_OCI_ARCHIVE"
dex2oat="$android_out_root/host/linux-x86/bin/dex2oatd"
oatdump="$android_out_root/host/linux-x86/bin/oatdump"
services_profile="$android_out_root/soong/.intermediates/frameworks/base/services/services/android_common/dexpreopt/profile.prof"
cache_parent="$workspace_root/build/cache/redroid-base-preopt"
instruction_variant=cortex-a53
[[ "$RM_DEVICE_FAMILY" == chiappa ]] && instruction_variant=cortex-a55

for command in gzip python3 sha256sum tar; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing base-compatible dexpreopt command: $command" >&2
        exit 1
    }
done
for required in "$archive" "$dex2oat" "$oatdump"; do
    [[ -f "$required" ]] || {
        echo "Missing base-compatible dexpreopt input: $required" >&2
        exit 1
    }
done

manifest_digest="$(
    tar -xOf "$archive" ./index.json |
        python3 -c 'import json, sys; data=json.load(sys.stdin); manifests=data.get("manifests", []); print(manifests[0]["digest"] if len(manifests) == 1 else "")'
)"
[[ "$manifest_digest" == "$RM_ANDROID_OCI_DIGEST" ]] || {
    echo 'Pinned reDroid OCI manifest no longer matches target.env.' >&2
    exit 1
}
manifest_blob="./blobs/sha256/${manifest_digest#sha256:}"
readarray -t layer_fields < <(
    tar -xOf "$archive" "$manifest_blob" |
        python3 -c 'import json, sys; data=json.load(sys.stdin); layers=data.get("layers", []); layer=layers[0] if len(layers) == 1 else {}; print(layer.get("digest", "")); print(layer.get("mediaType", ""))'
)
layer_digest="${layer_fields[0]:-}"
layer_media_type="${layer_fields[1]:-}"
[[ "$layer_digest" =~ ^sha256:[0-9a-f]{64}$ &&
   "$layer_media_type" == application/vnd.oci.image.layer.v1.tar+gzip ]] || {
    echo 'Pinned reDroid OCI does not contain the expected single gzip layer.' >&2
    exit 1
}

header_value() {
    local oat_file="$1" key="$2"
    "$oatdump" --header-only --oat-file="$oat_file" 2>/dev/null |
        sed -n "s/^${key} = //p" | head -n 1
}

# Keep only the proprietary base files dex2oat needs, under ignored build/.
# The cache key is the checksum-addressed OCI layer, so a base update cannot
# silently reuse the old boot image or class path.
cache_root="$cache_parent/${layer_digest#sha256:}"
cache_marker="$cache_root/.complete"
if [[ ! -f "$cache_marker" ||
      "$(<"$cache_marker")" != "schema=1 layer=$layer_digest" ]]; then
    mkdir -p "$cache_parent"
    temporary_cache="$(mktemp -d "$cache_parent/.extract.XXXXXX")"
    trap 'rm -rf "${temporary_cache:-}" "${preopt_stage:-}"' EXIT
    layer_archive="$temporary_cache/layer.tar.gz"
    tar -xOf "$archive" "./blobs/sha256/${layer_digest#sha256:}" > "$layer_archive"
    [[ "$(sha256sum "$layer_archive" | cut -d' ' -f1)" == "${layer_digest#sha256:}" ]] || {
        echo 'Pinned reDroid layer checksum failed during dexpreopt extraction.' >&2
        exit 1
    }
    mkdir -p "$temporary_cache/root"
    tar -xzf "$layer_archive" -C "$temporary_cache/root" system/framework

    base_services_odex="$temporary_cache/root/system/framework/oat/arm64/services.odex"
    [[ -f "$base_services_odex" ]] || {
        echo 'Pinned reDroid layer omits the system-server dexpreopt witness.' >&2
        exit 1
    }
    bootclasspath_locations="$(header_value "$base_services_odex" bootclasspath)"
    [[ -n "$bootclasspath_locations" ]] || {
        echo 'Cannot read the pinned base boot class path.' >&2
        exit 1
    }
    IFS=: read -r -a device_bootclasspath <<< "$bootclasspath_locations"
    apex_inputs=()
    for location in "${device_bootclasspath[@]}"; do
        if [[ "$location" == /apex/* ]]; then
            apex_inputs+=("system$location")
        elif [[ "$location" != /system/* ]]; then
            echo "Unsupported boot-classpath location in pinned base: $location" >&2
            exit 1
        fi
    done
    if (( ${#apex_inputs[@]} )); then
        tar -xzf "$layer_archive" -C "$temporary_cache/root" "${apex_inputs[@]}"
    fi
    rm -f "$layer_archive"
    printf 'schema=1 layer=%s\n' "$layer_digest" > "$temporary_cache/root/.complete"
    rm -rf "$cache_root"
    mv "$temporary_cache/root" "$cache_root"
    rm -rf "$temporary_cache"
    temporary_cache=
    trap - EXIT
fi

base_services_odex="$cache_root/system/framework/oat/arm64/services.odex"
bootclasspath_locations="$(header_value "$base_services_odex" bootclasspath)"
base_bootclasspath_checksums="$(header_value "$base_services_odex" bootclasspath-checksums)"
[[ -n "$bootclasspath_locations" && -n "$base_bootclasspath_checksums" ]] || {
    echo 'Pinned base dexpreopt cache is incomplete.' >&2
    exit 1
}
IFS=: read -r -a device_bootclasspath <<< "$bootclasspath_locations"
host_bootclasspath=()
for location in "${device_bootclasspath[@]}"; do
    if [[ "$location" == /apex/* ]]; then
        host_path="$cache_root/system$location"
    else
        host_path="$cache_root${location}"
    fi
    [[ -f "$host_path" ]] || {
        echo "Pinned base boot class path is missing $location" >&2
        exit 1
    }
    host_bootclasspath+=("$host_path")
done
host_bootclasspath_joined="$(IFS=:; echo "${host_bootclasspath[*]}")"
base_boot_image="$cache_root/system/framework/boot.art:$cache_root/system/framework/boot-framework.art"
for boot_image in "${base_boot_image%%:*}" "${base_boot_image##*:}"; do
    architecture_image="$(dirname "$boot_image")/arm64/$(basename "$boot_image")"
    [[ -f "$architecture_image" ]] || {
        echo "Pinned base boot image is missing: $architecture_image" >&2
        exit 1
    }
done

services_jar="$artifact_root/system/framework/services.jar"
services_art="$artifact_root/system/framework/oat/arm64/services.art"
services_odex="$artifact_root/system/framework/oat/arm64/services.odex"
services_vdex="$artifact_root/system/framework/oat/arm64/services.vdex"
settings_apk="$artifact_root/system/system_ext/priv-app/Settings/Settings.apk"
settings_odex="$artifact_root/system/system_ext/priv-app/Settings/oat/arm64/Settings.odex"
settings_vdex="$artifact_root/system/system_ext/priv-app/Settings/oat/arm64/Settings.vdex"
# APKs replaced by the overlay must be compiled against the boot image that
# will actually be below them at runtime. Soong compiles these against the
# local AOSP framework build; the pinned reDroid base has a different
# framework checksum and ART silently throws those outputs away on first boot.
# Every app in this list has the empty PCL[] class-loader context. Settings and
# services retain their explicit contexts below.
overlay_app_apks=(
    system/app/EinkProvision/EinkProvision.apk
    system/priv-app/RemarkableAndroidCompanion/RemarkableAndroidCompanion.apk
    system/priv-app/EinkCenter/EinkCenter.apk
    system/priv-app/EinkMetricsHud/EinkMetricsHud.apk
    system/priv-app/InkPad/InkPad.apk
    system/priv-app/MarginNotes/MarginNotes.apk
    system/product/app/Gallery2/Gallery2.apk
    system/product/priv-app/InkLauncher/InkLauncher.apk
    system/system_ext/priv-app/Launcher3QuickStep/Launcher3QuickStep.apk
    system/system_ext/priv-app/SystemUI/SystemUI.apk
)

for required in "$services_jar" "$settings_apk"; do
    [[ -f "$required" ]] || {
        echo "Missing USB framework artifact: $required" >&2
        exit 1
    }
done

app_outputs() {
    local relative_apk="$1"
    local base="${relative_apk##*/}"
    local stem="${base%.apk}"
    local directory="${relative_apk%/*}"
    printf '%s\n%s\n%s\n' \
        "$artifact_root/$relative_apk" \
        "$artifact_root/$directory/oat/arm64/$stem.odex" \
        "$artifact_root/$directory/oat/arm64/$stem.vdex"
}

for relative_apk in "${overlay_app_apks[@]}"; do
    readarray -t outputs < <(app_outputs "$relative_apk")
    [[ -f "${outputs[0]}" ]] || {
        echo "Missing overlay APK for base-compatible dexpreopt: ${outputs[0]}" >&2
        exit 1
    }
done

check_outputs() {
    local services_checksums settings_checksums relative_apk
    for required in "$services_odex" "$services_vdex" \
                    "$settings_odex" "$settings_vdex"; do
        [[ -s "$required" ]] || {
            echo "Missing base-compatible dexpreopt output: $required" >&2
            return 1
        }
    done
    services_checksums="$(header_value "$services_odex" bootclasspath-checksums)"
    settings_checksums="$(header_value "$settings_odex" bootclasspath-checksums)"
    [[ "$services_checksums" == "$base_bootclasspath_checksums" ]] || {
        echo 'services.odex was not compiled against the pinned reDroid boot image.' >&2
        return 1
    }
    [[ "$settings_checksums" == "$base_bootclasspath_checksums" ]] || {
        echo 'Settings.odex was not compiled against the pinned reDroid boot image.' >&2
        return 1
    }
    [[ "$(header_value "$services_odex" compiler-filter)" == speed &&
       "$(header_value "$services_odex" requires-image)" == true &&
       "$(header_value "$settings_odex" compiler-filter)" == speed ]] || {
        echo 'USB framework artifacts lost their required ahead-of-time compilation.' >&2
        return 1
    }
    for relative_apk in "${overlay_app_apks[@]}"; do
        readarray -t outputs < <(app_outputs "$relative_apk")
        [[ -s "${outputs[1]}" && -s "${outputs[2]}" ]] || {
            echo "Overlay app dexpreopt is incomplete: $relative_apk" >&2
            return 1
        }
        [[ "$(header_value "${outputs[1]}" bootclasspath-checksums)" == "$base_bootclasspath_checksums" ]] || {
            echo "Overlay app was not compiled against the pinned reDroid boot image: $relative_apk" >&2
            return 1
        }
        [[ "$(header_value "${outputs[1]}" compiler-filter)" == speed &&
           "$(header_value "${outputs[1]}" classpath)" == 'PCL[]' &&
           "$(header_value "${outputs[1]}" requires-image)" == false ]] || {
            echo "Overlay app lost its required PCL[] speed dexpreopt: $relative_apk" >&2
            return 1
        }
    done
}

if [[ "$mode" == check ]]; then
    check_outputs
    echo 'USB framework dexpreopt matches the pinned reDroid boot image.'
    exit 0
fi

[[ -f "$services_profile" ]] || {
    echo "Missing services dexpreopt profile: $services_profile" >&2
    exit 1
}
for context_jar in \
    "$cache_root/system/framework/com.android.location.provider.jar" \
    "$cache_root/system/framework/org.apache.http.legacy.jar" \
    "$artifact_root/system/system_ext/framework/androidx.window.extensions.jar" \
    "$artifact_root/system/system_ext/framework/androidx.window.sidecar.jar"; do
    [[ -f "$context_jar" ]] || {
        echo "Pinned base class-loader context is missing: $context_jar" >&2
        exit 1
    }
done

preopt_stage="$(mktemp -d "$(dirname "$artifact_root")/.usb-preopt.XXXXXX")"
trap 'rm -rf "${preopt_stage:-}"' EXIT
mkdir -p "$preopt_stage/services" "$preopt_stage/settings" "$preopt_stage/apps"
common_args=(
    --avoid-storing-invocation
    --runtime-arg -Xms64m
    --runtime-arg -Xmx512m
    --runtime-arg "-Xbootclasspath:$host_bootclasspath_joined"
    --runtime-arg "-Xbootclasspath-locations:$bootclasspath_locations"
    "--boot-image=$base_boot_image"
    "--android-root=$android_out_root/empty"
    --instruction-set=arm64
    "--instruction-set-variant=$instruction_variant"
    --instruction-set-features=default
    --no-generate-debug-info
    --generate-build-id
    --abort-on-hard-verifier-error
    --force-determinism
    --no-inline-from=core-oj.jar
    --copy-dex-files=false
    --compiler-filter=speed
    --generate-mini-debug-info
    --compilation-reason=prebuilt
)

ANDROID_LOG_TAGS='*:e' "$dex2oat" "${common_args[@]}" \
    "--class-loader-context=PCL[$cache_root/system/framework/com.android.location.provider.jar]" \
    '--stored-class-loader-context=PCL[/system/framework/com.android.location.provider.jar]' \
    "--dex-file=$services_jar" \
    --dex-location=/system/framework/services.jar \
    "--oat-file=$preopt_stage/services/services.odex" \
    "--app-image-file=$preopt_stage/services/services.art" \
    --image-format=lz4 \
    --resolve-startup-const-strings=true \
    "--profile-file=$services_profile"

settings_context="PCL[]{PCL[$cache_root/system/framework/org.apache.http.legacy.jar]#PCL[$artifact_root/system/system_ext/framework/androidx.window.extensions.jar]#PCL[$artifact_root/system/system_ext/framework/androidx.window.sidecar.jar]}"
ANDROID_LOG_TAGS='*:e' "$dex2oat" "${common_args[@]}" \
    "--class-loader-context=$settings_context" \
    '--stored-class-loader-context=PCL[]{PCL[/system/framework/org.apache.http.legacy.jar]#PCL[/system/system_ext/framework/androidx.window.extensions.jar]#PCL[/system/system_ext/framework/androidx.window.sidecar.jar]}' \
    "--dex-file=$settings_apk" \
    --dex-location=/system/system_ext/priv-app/Settings/Settings.apk \
    "--oat-file=$preopt_stage/settings/Settings.odex"

app_index=0
for relative_apk in "${overlay_app_apks[@]}"; do
    readarray -t outputs < <(app_outputs "$relative_apk")
    app_stage="$preopt_stage/apps/$app_index"
    mkdir -p "$app_stage"
    app_name="${relative_apk##*/}"
    app_name="${app_name%.apk}"
    ANDROID_LOG_TAGS='*:e' "$dex2oat" "${common_args[@]}" \
        '--class-loader-context=PCL[]' \
        '--stored-class-loader-context=PCL[]' \
        "--dex-file=${outputs[0]}" \
        "--dex-location=/$relative_apk" \
        "--oat-file=$app_stage/$app_name.odex"
    for output in "$app_stage/$app_name.odex" "$app_stage/$app_name.vdex"; do
        [[ -s "$output" ]] || {
            echo "dex2oat omitted overlay app output: $output" >&2
            exit 1
        }
    done
    install -D -m 0644 "$app_stage/$app_name.odex" "${outputs[1]}"
    install -D -m 0644 "$app_stage/$app_name.vdex" "${outputs[2]}"
    app_index=$((app_index + 1))
done

for output in \
    "$preopt_stage/services/services.art" \
    "$preopt_stage/services/services.odex" \
    "$preopt_stage/services/services.vdex" \
    "$preopt_stage/settings/Settings.odex" \
    "$preopt_stage/settings/Settings.vdex"; do
    [[ -s "$output" ]] || {
        echo "dex2oat omitted base-compatible output: $output" >&2
        exit 1
    }
done
install -m 0644 "$preopt_stage/services/services.art" "$services_art"
install -m 0644 "$preopt_stage/services/services.odex" "$services_odex"
install -m 0644 "$preopt_stage/services/services.vdex" "$services_vdex"
install -m 0644 "$preopt_stage/settings/Settings.odex" "$settings_odex"
install -m 0644 "$preopt_stage/settings/Settings.vdex" "$settings_vdex"
check_outputs
echo 'Recompiled framework and overlay app artifacts against the pinned reDroid boot image.'
