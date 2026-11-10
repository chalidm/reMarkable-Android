#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Verify the public, key-free provenance of a production Android runtime."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import zipfile


DIGEST = re.compile(r"^[0-9a-f]{64}$")
PRIVATE_MARKERS = (
    b"-----BEGIN PRIVATE KEY-----",
    b"-----BEGIN RSA PRIVATE KEY-----",
    b"-----BEGIN EC PRIVATE KEY-----",
    b"-----BEGIN ENCRYPTED PRIVATE KEY-----",
)
PRIVATE_SUFFIXES = (".pk8", ".p12", ".pfx", ".jks", ".keystore")
PRIVATE_PATH_MARKERS = (
    b"rm-android-signing-view",
    b"/release-signing/",
    b"\\release-signing\\",
    b"android-signing.json",
)


def fail(message: str) -> "NoReturn":
    raise SystemExit(f"signed Android runtime: {message}")


def digest(path: pathlib.Path) -> str:
    value = hashlib.sha256()
    try:
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                value.update(block)
    except OSError as error:
        fail(f"cannot read {path}: {error}")
    return value.hexdigest()


def load_json(path: pathlib.Path) -> object:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        fail(f"cannot parse {path}: {error}")


def verify_sidecar(path: pathlib.Path) -> None:
    sidecar = pathlib.Path(str(path) + ".sha256")
    try:
        fields = sidecar.read_text(encoding="ascii").split()
    except (OSError, UnicodeError) as error:
        fail(f"cannot read checksum sidecar {sidecar}: {error}")
    if len(fields) != 2 or fields[1] != path.name or not DIGEST.fullmatch(fields[0]):
        fail(f"malformed checksum sidecar: {sidecar}")
    if fields[0] != digest(path):
        fail(f"checksum mismatch: {path}")


def validate_signing_provenance(path: pathlib.Path, aosp_root: pathlib.Path) -> dict[str, object]:
    data = load_json(path)
    expected = {
        "schema",
        "target_files_sha256",
        "requirements_sha256",
        "apk_certificate_sha256",
        "apk_public_key_sha256",
        "apex_public_key_sha256",
        "avb_public_key_sha256",
        "presigned_packages",
    }
    if not isinstance(data, dict) or set(data) != expected or data.get("schema") != 2:
        fail("signing provenance has an unexpected schema")
    for field in ("target_files_sha256", "requirements_sha256"):
        if not DIGEST.fullmatch(str(data.get(field, ""))):
            fail(f"signing provenance has a malformed {field}")

    public_identities: list[str] = []
    for field in (
        "apk_certificate_sha256",
        "apk_public_key_sha256",
        "apex_public_key_sha256",
    ):
        values = data.get(field)
        if not isinstance(values, dict) or not values:
            fail(f"signing provenance has no {field}")
        for name, value in values.items():
            if not isinstance(name, str) or not DIGEST.fullmatch(str(value)):
                fail(f"signing provenance has invalid {field}")
            if field != "apk_certificate_sha256":
                public_identities.append(str(value))
    if set(data["apk_certificate_sha256"]) != set(data["apk_public_key_sha256"]):
        fail("APK certificate and public-key provenance maps differ")
    avb = data.get("avb_public_key_sha256")
    if not isinstance(avb, dict):
        fail("signing provenance has invalid AVB metadata")
    for partition, value in avb.items():
        if (
            not isinstance(partition, str)
            or not isinstance(value, dict)
            or set(value) != {"algorithm", "public_key_sha256"}
            or value.get("algorithm") not in {"SHA256_RSA4096", "SHA512_RSA4096"}
            or not DIGEST.fullmatch(str(value.get("public_key_sha256", "")))
        ):
            fail("signing provenance has invalid AVB metadata")
        public_identities.append(str(value["public_key_sha256"]))
    if len(public_identities) != len(set(public_identities)):
        fail("two independent Android release identities reuse one public key")
    presigned = data.get("presigned_packages")
    if not isinstance(presigned, list) or any(not isinstance(item, str) for item in presigned):
        fail("signing provenance has invalid presigned-package metadata")

    serialized = json.dumps(data, sort_keys=True)
    for forbidden in (
        "key_root",
        "private_key",
        ".pk8",
        "android-signing.json",
        "/home/",
        "\\Users\\",
    ):
        if forbidden in serialized:
            fail(f"signing provenance leaks private build material: {forbidden}")

    # This second, payload-side check means a release cannot become eligible
    # merely because somebody bypassed the key-generation wrapper.  Every
    # certificate shipped as an AOSP development fixture is rejected again.
    forbidden_certificates: set[str] = set()
    forbidden_public_keys: set[str] = set()
    default_root = aosp_root / "build/make/target/product/security"
    for certificate in sorted(default_root.glob("*.x509.pem")):
        der = subprocess.run(
            ["openssl", "x509", "-in", str(certificate), "-outform", "DER"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        ).stdout
        forbidden_certificates.add(hashlib.sha256(der).hexdigest())
        public_pem = subprocess.run(
            ["openssl", "x509", "-in", str(certificate), "-pubkey", "-noout"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        ).stdout
        public_der = subprocess.run(
            ["openssl", "pkey", "-pubin", "-outform", "DER"],
            input=public_pem,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        ).stdout
        forbidden_public_keys.add(hashlib.sha256(public_der).hexdigest())
    if forbidden_certificates.intersection(data["apk_certificate_sha256"].values()):
        fail("signing provenance contains an AOSP development certificate")
    if forbidden_public_keys.intersection(data["apk_public_key_sha256"].values()):
        fail("signing provenance contains an AOSP development public key")
    return data


def verify_sha256s(root: pathlib.Path) -> None:
    required = {
        "signed-target-files.zip",
        "signed-images.zip",
        "images/system.img",
        "images/vendor.img",
        "SIGNING-PROVENANCE.json",
    }
    try:
        lines = (root / "SHA256SUMS").read_text(encoding="ascii").splitlines()
    except (OSError, UnicodeError) as error:
        fail(f"cannot read signed SHA256SUMS: {error}")
    found: dict[str, str] = {}
    for line in lines:
        fields = line.split()
        if len(fields) != 2 or not DIGEST.fullmatch(fields[0]) or fields[1] in found:
            fail("signed SHA256SUMS is malformed or contains a duplicate")
        found[fields[1]] = fields[0]
    if set(found) != required:
        fail("signed SHA256SUMS has a missing or unexpected artifact")
    for name, expected in found.items():
        path = root / name
        if not path.is_file() or path.is_symlink() or digest(path) != expected:
            fail(f"signed artifact does not match SHA256SUMS: {name}")


def verify_target_files_archive(path: pathlib.Path) -> None:
    try:
        archive = zipfile.ZipFile(path)
    except (OSError, zipfile.BadZipFile) as error:
        fail(f"cannot read signed target-files archive: {error}")
    with archive:
        names = set(archive.namelist())
        metadata_names = (
            "META/apkcerts.txt",
            "META/apexkeys.txt",
            "META/misc_info.txt",
            "META/otakeys.txt",
        )
        for required in metadata_names:
            if required not in names:
                fail(f"signed target-files archive omits {required}")
        for info in archive.infolist():
            name = info.filename
            if name.startswith("META/") and name.endswith("filesystem_config.txt"):
                if info.file_size > 8 * 1024 * 1024:
                    fail(f"filesystem metadata is unexpectedly large: {name}")
                for line in archive.read(info).splitlines():
                    fields = line.split()
                    if fields and fields[0].startswith((b".repo", b".git", b"out/")):
                        fail(f"filesystem metadata contains source checkout paths: {name}")
            if name.lower().endswith(PRIVATE_SUFFIXES):
                fail(f"signed target-files contains a private-key member: {name}")
            if info.is_dir():
                continue
            needles = (*PRIVATE_MARKERS, *PRIVATE_PATH_MARKERS)
            overlap = max(map(len, needles)) - 1
            tail = b""
            with archive.open(info) as stream:
                while block := stream.read(1024 * 1024):
                    data = tail + block
                    if any(marker in data for marker in PRIVATE_MARKERS):
                        fail(f"signed target-files contains a private PEM block: {name}")
                    if any(marker in data for marker in PRIVATE_PATH_MARKERS):
                        fail(f"signed target-files contains a signing-store path: {name}")
                    tail = data[-overlap:] if overlap else b""
        metadata = b"\n".join(archive.read(name) for name in metadata_names)
        for forbidden in (
            b".pk8",
            b"target/product/security",
            b"/home/",
            b"\\Users\\",
        ):
            if forbidden in metadata:
                fail(f"signed target-files retains private/default build metadata: {forbidden!r}")
        for required in (
            b"EXTERNAL_RELEASE_KEY_NOT_INCLUDED",
            b"EXTERNAL_RELEASE_CERT_NOT_INCLUDED",
        ):
            if required not in metadata:
                fail(f"signed target-files omits external-key placeholder: {required!r}")


def validate_runtime_provenance(
    path: pathlib.Path,
    signing_path: pathlib.Path,
    runtime_root: pathlib.Path,
    signed_root: pathlib.Path,
) -> None:
    data = load_json(path)
    expected = {
        "schema",
        "signing_provenance_sha256",
        "signed_target_files_sha256",
        "signed_images_sha256",
        "system_image_sha256",
        "vendor_image_sha256",
        "rootfs_sha256",
        "overlay_sha256",
    }
    if (
        not isinstance(data, dict)
        or set(data) != expected
        or data.get("schema") != 1
        or any(not DIGEST.fullmatch(str(data.get(field, ""))) for field in expected - {"schema"})
    ):
        fail("runtime provenance has an unexpected schema")
    bindings = {
        "signing_provenance_sha256": signing_path,
        "signed_target_files_sha256": signed_root / "signed-target-files.zip",
        "signed_images_sha256": signed_root / "signed-images.zip",
        "system_image_sha256": signed_root / "images/system.img",
        "vendor_image_sha256": signed_root / "images/vendor.img",
        "rootfs_sha256": runtime_root / "redroid-rootfs.squashfs",
        "overlay_sha256": runtime_root / "remarkable-android-overlay.squashfs",
    }
    for field, artifact in bindings.items():
        if data[field] != digest(artifact):
            fail(f"runtime provenance does not bind {field}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--runtime-root", required=True, type=pathlib.Path)
    parser.add_argument("--signed-root", required=True, type=pathlib.Path)
    parser.add_argument("--aosp-root", required=True, type=pathlib.Path)
    args = parser.parse_args()

    runtime_root = args.runtime_root.resolve(strict=True)
    signed_root = args.signed_root.resolve(strict=True)
    aosp_root = args.aosp_root.resolve(strict=True)
    for name in (
        "redroid-rootfs.squashfs",
        "remarkable-android-overlay.squashfs",
        "android-data.ext4",
        "android-signing-provenance.json",
        "android-runtime-provenance.json",
    ):
        verify_sidecar(runtime_root / name)
    verify_sha256s(signed_root)
    signing = runtime_root / "android-signing-provenance.json"
    validate_signing_provenance(signing, aosp_root)
    validate_runtime_provenance(
        runtime_root / "android-runtime-provenance.json",
        signing,
        runtime_root,
        signed_root,
    )
    verify_target_files_archive(signed_root / "signed-target-files.zip")
    print("Verified externally signed, key-free Android runtime provenance")


if __name__ == "__main__":
    main()
