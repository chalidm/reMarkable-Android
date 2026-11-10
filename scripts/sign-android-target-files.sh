#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail
umask 077

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
aosp_root="$workspace_root/$RM_ANDROID_WORKTREE"
out_root="$aosp_root/$RM_ANDROID_OUT_DIR"
product_out="$out_root/target/product/$RM_ANDROID_PRODUCT"
unsigned_target_files="${1:-}"
release_root="$product_out/release-signed"
policy="$workspace_root/scripts/android-signing-policy.py"
config="${RM_ANDROID_SIGNING_CONFIG:-}"

[[ -n "$unsigned_target_files" && -f "$unsigned_target_files" ]] || {
    echo 'Usage: sign-android-target-files.sh UNSIGNED_TARGET_FILES' >&2
    exit 2
}
[[ "$#" == 1 ]] || {
    echo 'The signed output location is fixed under PRODUCT_OUT.' >&2
    exit 2
}
[[ -n "$config" ]] || {
    echo 'RM_ANDROID_SIGNING_CONFIG must name the external production signing sidecar.' >&2
    echo 'The checked-in config/android-signing.example.json is intentionally unusable.' >&2
    exit 1
}
release_tools_path="$workspace_root/tools/host-bin:$out_root/host/linux-x86/bin:$aosp_root/prebuilts/sdk/tools/linux/bin:$PATH"
for command in python3 realpath sha256sum zip unzip openssl; do
    PATH="$release_tools_path" command -v "$command" >/dev/null 2>&1 || {
        echo "Missing Android signing dependency: $command" >&2
        exit 1
    }
done
unsigned_target_files="$(realpath "$unsigned_target_files")"
[[ "$RM_ANDROID_VARIANT" == user ]] || {
    echo "Release signing refuses Android variant '$RM_ANDROID_VARIANT'; use a user build." >&2
    exit 1
}

signer="$out_root/host/linux-x86/bin/sign_target_files_apks"
image_builder="$out_root/host/linux-x86/bin/img_from_target_files"
signature_checker="$out_root/host/linux-x86/bin/check_target_files_signatures"
for tool in "$signer" "$image_builder" "$signature_checker"; do
    [[ -x "$tool" ]] || {
        echo "Missing AOSP release tool: $tool (build otatools-package first)." >&2
        exit 1
    }
done

python3 "$policy" validate \
    --config "$config" \
    --target-files "$unsigned_target_files" \
    --workspace-root "$workspace_root" \
    --aosp-root "$aosp_root" >/dev/null

mapfile -d '' -t signing_arguments < <(
    python3 "$policy" arguments \
        --config "$config" \
        --target-files "$unsigned_target_files" \
        --workspace-root "$workspace_root" \
        --aosp-root "$aosp_root"
)

parent="$product_out"
mkdir -p "$parent"
stage="$(mktemp -d "$parent/.release-signed.XXXXXX")"
key_view="$(mktemp -d "${TMPDIR:-/tmp}/rm-android-signing-view.XXXXXX")"
chmod 0700 "$key_view"
previous=""
cleanup() {
    local status=$?
    if (( status != 0 )) && [[ -n "$previous" && -d "$previous" && ! -e "$release_root" ]]; then
        mv -T "$previous" "$release_root" || true
        previous=""
    fi
    [[ -z "$previous" || ! -d "$previous" ]] || rm -rf -- "$previous"
    [[ ! -d "$stage" ]] || rm -rf -- "$stage"
    [[ ! -d "$key_view" ]] || rm -rf -- "$key_view"
    exit "$status"
}
trap cleanup EXIT
private_target_files="$stage/.signed-target-files.private-metadata.zip"
signed_target_files="$stage/signed-target-files.zip"
signed_images="$stage/signed-images.zip"

# The complete source build contains both generic reDroid defaults and the
# reMarkable replacements. Apply the reviewed runtime layout to the unsigned
# tree, before releasetools rebuilds images and replaces every signing key.
# No APK/APEX bytes or signing metadata are edited by this preparation step.
prepared_target_files="$stage/.runtime-target-files.zip"
python3 "$workspace_root/scripts/prepare-release-target-files.py" \
    --workspace-root "$workspace_root" --target "$RM_DEVICE_FAMILY" \
    --input "$unsigned_target_files" --output "$prepared_target_files"
unsigned_target_files="$prepared_target_files"

# AOSP's ZipWrite helper temporarily chmods and retimes every public
# certificate it adds to otacerts.zip.  Release key stores should be read-only
# to the build, so expose disposable certificate copies and private-key
# symlinks in a mode-0700 temporary view.  Private key bytes are never copied
# into the checkout or PRODUCT_OUT.
rewritten_arguments=()
for ((index = 0; index < ${#signing_arguments[@]}; index++)); do
    argument="${signing_arguments[$index]}"
    case "$argument" in
        -k)
            index=$((index + 1))
            mapping="${signing_arguments[$index]}"
            source_key="${mapping%%=*}"
            external_base="${mapping#*=}"
            proxy_name="apk-$index"
            proxy_base="$key_view/$proxy_name"
            install -m 0600 -- "$external_base.x509.pem" "$proxy_base.x509.pem"
            ln -s -- "$external_base.pk8" "$proxy_base.pk8"
            rewritten_arguments+=("-k" "$source_key=$proxy_name")
            ;;
        --extra_apex_payload_key)
            index=$((index + 1))
            mapping="${signing_arguments[$index]}"
            apex_name="${mapping%%=*}"
            external_key="${mapping#*=}"
            proxy_name="apex-$index.pem"
            ln -s -- "$external_key" "$key_view/$proxy_name"
            rewritten_arguments+=("--extra_apex_payload_key" "$apex_name=$proxy_name")
            ;;
        --avb_*_key)
            index=$((index + 1))
            external_key="${signing_arguments[$index]}"
            proxy_name="avb-$index.pem"
            ln -s -- "$external_key" "$key_view/$proxy_name"
            rewritten_arguments+=("$argument" "$proxy_name")
            ;;
        *)
            rewritten_arguments+=("$argument")
            ;;
    esac
done
signing_arguments=("${rewritten_arguments[@]}")

(
    cd "$key_view"
    PATH="$release_tools_path" \
        "$signer" "${signing_arguments[@]}" \
        "$unsigned_target_files" "$private_target_files"
)

# Build images while releasetools can still see its ephemeral signing paths.
# The distributable target-files copy then replaces those paths with an
# explicit non-key placeholder.  It retains signed APK/APEX payloads and public
# certificates, but cannot reveal or silently reuse a release private key.
(
    cd "$key_view"
    PATH="$release_tools_path" \
        "$image_builder" "$private_target_files" "$signed_images"
)

# Validate the actual signed containers before removing the private build
# metadata that this AOSP tool expects. The public target-files artifact below
# is intentionally suitable for signature/source audit, not for re-signing.
(
    cd "$key_view"
    PATH="$release_tools_path" \
        "$signature_checker" "$private_target_files"
)

# Preserve the already-compressed payload instead of inflating every member
# into memory merely to scrub one small releasetools metadata file.  The copy
# is reflinked where the filesystem supports it; zip then rewrites only its
# directory and the replacement META/misc_info.txt member.
cp --reflink=auto -- "$private_target_files" "$signed_target_files"
mkdir -p "$key_view/META"
python3 - "$private_target_files" "$key_view" "$workspace_root" "$config" <<'PY'
import json
import pathlib
import re
import sys
import zipfile

source = pathlib.Path(sys.argv[1])
output = pathlib.Path(sys.argv[2]) / "META"
workspace = pathlib.Path(sys.argv[3]).resolve(strict=True)
config_path = pathlib.Path(sys.argv[4]).resolve(strict=True)
config = json.loads(config_path.read_text(encoding="utf-8"))
key_root = pathlib.Path(config["key_root"]).resolve(strict=True)

external_key = "EXTERNAL_RELEASE_KEY_NOT_INCLUDED"
external_cert = "EXTERNAL_RELEASE_CERT_NOT_INCLUDED"
external_public = "EXTERNAL_RELEASE_PUBLIC_KEY_NOT_INCLUDED"
source_tree = "SOURCE_TREE_NOT_INCLUDED"

def scrub_field(line: str, field: str, replacement: str) -> str:
    pattern = re.compile(rf'{re.escape(field)}="([^"]*)"')
    def substitute(match: re.Match[str]) -> str:
        value = match.group(1)
        if value in {"", "PRESIGNED"}:
            return match.group(0)
        return f'{field}="{replacement}"'
    return pattern.sub(substitute, line)

with zipfile.ZipFile(source, "r") as archive:
    misc_lines = archive.read("META/misc_info.txt").decode("utf-8", "strict").splitlines()
    sanitized_misc = []
    for line in misc_lines:
        key, separator, value = line.partition("=")
        if separator and (key.endswith("_key_path") or key == "default_system_dev_certificate"):
            value = external_key
        else:
            value = value.replace(str(config_path), external_key)
            value = value.replace(str(key_root), external_key)
            value = value.replace(str(output.parent), external_key)
            value = value.replace(str(workspace), source_tree)
        sanitized_misc.append(key + separator + value)
    (output / "misc_info.txt").write_text(
        "\n".join(sanitized_misc) + "\n", encoding="utf-8"
    )

    apk_lines = archive.read("META/apkcerts.txt").decode("utf-8", "strict").splitlines()
    apk_lines = [
        scrub_field(scrub_field(line, "certificate", external_cert),
                    "private_key", external_key)
        for line in apk_lines
    ]
    (output / "apkcerts.txt").write_text("\n".join(apk_lines) + "\n", encoding="utf-8")

    apex_lines = archive.read("META/apexkeys.txt").decode("utf-8", "strict").splitlines()
    sanitized_apex = []
    for line in apex_lines:
        line = scrub_field(line, "public_key", external_public)
        line = scrub_field(line, "private_key", external_key)
        line = scrub_field(line, "container_certificate", external_cert)
        line = scrub_field(line, "container_private_key", external_key)
        sanitized_apex.append(line)
    (output / "apexkeys.txt").write_text(
        "\n".join(sanitized_apex) + "\n", encoding="utf-8"
    )

    ota_lines = archive.read("META/otakeys.txt").decode("utf-8", "strict").splitlines()
    (output / "otakeys.txt").write_text(
        "\n".join(external_cert for line in ota_lines if line.strip())
        + ("\n" if any(line.strip() for line in ota_lines) else ""),
        encoding="utf-8",
    )
PY
PATH="$release_tools_path" zip -q -d "$signed_target_files" \
    META/misc_info.txt META/apkcerts.txt META/apexkeys.txt META/otakeys.txt
(
    cd "$key_view"
    PATH="$release_tools_path" zip -q "$signed_target_files" \
        META/misc_info.txt META/apkcerts.txt META/apexkeys.txt META/otakeys.txt
)
rm -f -- "$private_target_files"

# Releasetools needs the external private paths while signing, but neither a
# path nor key material may survive in the distributable target-files archive.
# Public certificates and public APEX/AVB keys are expected and necessary;
# private key containers and private PEM blocks are not.
python3 - "$config" "$signed_target_files" "$signed_images" \
        "$key_view" "$workspace_root" <<'PY'
import json
import pathlib
import sys
import zipfile

config_path = pathlib.Path(sys.argv[1]).resolve(strict=True)
archive_path = pathlib.Path(sys.argv[2])
images_path = pathlib.Path(sys.argv[3])
ephemeral_view = pathlib.Path(sys.argv[4])
workspace_root = pathlib.Path(sys.argv[5]).resolve(strict=True)
config = json.loads(config_path.read_text(encoding="utf-8"))
key_root = pathlib.Path(config["key_root"]).resolve(strict=True)
forbidden_signing_literals = {
    str(config_path).encode(),
    str(key_root).encode(),
    str(ephemeral_view).encode(),
}
private_suffixes = (".pk8", ".p12", ".pfx", ".jks", ".keystore")
private_markers = (
    b"-----BEGIN PRIVATE KEY-----",
    b"-----BEGIN RSA PRIVATE KEY-----",
    b"-----BEGIN EC PRIVATE KEY-----",
    b"-----BEGIN ENCRYPTED PRIVATE KEY-----",
)

def scan_archive(path: pathlib.Path, *, require_metadata: bool) -> None:
  with zipfile.ZipFile(path) as archive:
    for info in archive.infolist():
        name = info.filename
        if name.lower().endswith(private_suffixes):
            raise SystemExit(f"signed archive contains a private-key member: {name}")
        if info.is_dir():
            continue
        # Stream even multi-gigabyte filesystem images.  A signing path inside
        # an image (for example as an otacerts.zip member name) is still a
        # disclosure and must not hide behind a size cutoff.
        needles = tuple(
            value for value in (*private_markers, *forbidden_signing_literals)
            if value
        )
        overlap = max(map(len, needles)) - 1
        tail = b""
        with archive.open(info) as stream:
            while block := stream.read(1024 * 1024):
                data = tail + block
                if any(marker in data for marker in private_markers):
                    raise SystemExit(f"signed archive contains a private PEM block: {name}")
                if any(literal in data for literal in forbidden_signing_literals):
                    raise SystemExit(f"signed archive leaks an external signing path: {name}")
                tail = data[-overlap:] if overlap else b""
    if not require_metadata:
        return
    metadata = b"\n".join(
        archive.read(name)
        for name in (
            "META/misc_info.txt", "META/apkcerts.txt",
            "META/apexkeys.txt", "META/otakeys.txt",
        )
    )
    # Android binaries may carry compiler source paths from the unsigned build.
    # They are unrelated to signing.  Releasetools metadata, however, must not
    # expose either the source checkout or any key-store location.
    if str(workspace_root).encode() in metadata:
        raise SystemExit("signed target-files retains the source-tree path in META")
    for forbidden in (b".pk8", b"target/product/security", b"/home/", b"\\Users\\"):
        if forbidden in metadata:
            raise SystemExit(
                f"signed target-files retains private/default build metadata: {forbidden!r}"
            )
    for required in (
        b"EXTERNAL_RELEASE_KEY_NOT_INCLUDED",
        b"EXTERNAL_RELEASE_CERT_NOT_INCLUDED",
    ):
        if required not in metadata:
            raise SystemExit(f"signed target-files omitted key placeholder: {required!r}")

scan_archive(archive_path, require_metadata=True)
scan_archive(images_path, require_metadata=False)
PY

unzip -tqq "$signed_target_files"
unzip -tqq "$signed_images"
unzip -q "$signed_images" -d "$stage/images"
for image in system.img vendor.img; do
    [[ -s "$stage/images/$image" ]] || {
        echo "Signed image archive omitted $image" >&2
        exit 1
    }
done

python3 "$policy" public-manifest \
    --config "$config" \
    --target-files "$unsigned_target_files" \
    --workspace-root "$workspace_root" \
    --aosp-root "$aosp_root" > "$stage/SIGNING-PROVENANCE.json"
rm -f -- "$prepared_target_files"
(
    cd "$stage"
    sha256sum signed-target-files.zip signed-images.zip images/system.img \
        images/vendor.img SIGNING-PROVENANCE.json > SHA256SUMS
)
chmod -R go-w "$stage"
if [[ -e "$release_root" ]]; then
    [[ -d "$release_root" && ! -L "$release_root" ]] || {
        echo "Refusing to replace unsafe signed-output path: $release_root" >&2
        exit 1
    }
    previous="$(mktemp -d "$parent/.release-signed.previous.XXXXXX")"
    rmdir "$previous"
    mv -T "$release_root" "$previous"
fi
mv -T "$stage" "$release_root"
stage=""
[[ -z "$previous" ]] || rm -rf -- "$previous"
previous=""
rm -rf -- "$key_view"
key_view=""
trap - EXIT
echo "Signed Android release artifacts: $release_root"
