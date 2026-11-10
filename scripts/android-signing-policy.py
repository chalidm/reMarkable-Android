#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Generate and validate an external Android release-signing key set.

The production config and every private key deliberately live outside this
checkout and outside the AOSP checkout.  The checked-in JSON file is only an
unusable shape example.  This tool derives the complete key requirements from
an unsigned target-files package so no AOSP test key is accidentally retained.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shlex
import stat
import subprocess
import sys
import tempfile
import zipfile


SPECIAL_KEYS = {"PRESIGNED", "EXTERNAL"}
KNOWN_APK_KEYS = {
    "testkey": "releasekey",
    "devkey": "releasekey",
    "releasekey": "releasekey",
    "platform": "platform",
    "shared": "shared",
    "media": "media",
    "networkstack": "networkstack",
    "bluetooth": "bluetooth",
    "sdk_sandbox": "sdk_sandbox",
}
HEX64 = re.compile(r"^[0-9a-f]{64}$")
SAFE_NAME = re.compile(r"^[A-Za-z0-9._+-]+$")


def fail(message: str) -> "NoReturn":
    raise SystemExit(f"Android signing policy: {message}")


def run(command: list[str], *, input_bytes: bytes | None = None) -> bytes:
    try:
        return subprocess.run(
            command,
            input=input_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        ).stdout
    except (OSError, subprocess.CalledProcessError) as error:
        detail = getattr(error, "stderr", b"").decode("utf-8", "replace").strip()
        fail(f"command failed ({command[0]}): {detail or error}")


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def parse_assignments(text: str) -> list[dict[str, str]]:
    records: list[dict[str, str]] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        record: dict[str, str] = {}
        for token in shlex.split(line):
            key, separator, value = token.partition("=")
            if not separator or not key:
                fail(f"malformed target-files signing metadata: {raw_line}")
            record[key] = value
        records.append(record)
    return records


def strip_certificate_suffix(value: str) -> str:
    for suffix in (".x509.pem", ".pk8"):
        if value.endswith(suffix):
            return value[: -len(suffix)]
    return value


def apk_destination(source_key: str) -> str:
    basename = pathlib.PurePosixPath(source_key).name
    known = KNOWN_APK_KEYS.get(basename)
    if known:
        return f"apk/{known}"
    identity = hashlib.sha256(source_key.encode("utf-8")).hexdigest()[:20]
    return f"apk/extra-{identity}"


def apex_destination(name: str) -> str:
    readable = name[:-5] if name.endswith(".apex") else name
    if SAFE_NAME.fullmatch(readable) and len(readable) <= 120:
        return f"apex/{readable}.pem"
    identity = hashlib.sha256(name.encode("utf-8")).hexdigest()[:24]
    return f"apex/key-{identity}.pem"


def read_requirements(target_files: pathlib.Path) -> dict[str, object]:
    try:
        archive = zipfile.ZipFile(target_files)
    except (OSError, zipfile.BadZipFile) as error:
        fail(f"cannot read target-files archive {target_files}: {error}")
    with archive:
        names = set(archive.namelist())
        if "META/apkcerts.txt" not in names or "META/apexkeys.txt" not in names:
            fail("target-files archive lacks APK/APEX signing metadata")
        apk_records = parse_assignments(
            archive.read("META/apkcerts.txt").decode("utf-8", "strict")
        )
        apex_records = parse_assignments(
            archive.read("META/apexkeys.txt").decode("utf-8", "strict")
        )
        misc: dict[str, str] = {}
        if "META/misc_info.txt" in names:
            for line in archive.read("META/misc_info.txt").decode("utf-8", "strict").splitlines():
                key, separator, value = line.partition("=")
                if separator:
                    misc[key] = value
        ota_keys: list[str] = []
        if "META/otakeys.txt" in names:
            ota_keys = shlex.split(
                archive.read("META/otakeys.txt").decode("utf-8", "strict")
            )

    apk_sources: set[str] = set()
    presigned_packages: list[str] = []
    for record in apk_records:
        name = record.get("name", "<unnamed APK>")
        certificate = record.get("certificate", "")
        private_key = record.get("private_key", "")
        if certificate == "PRESIGNED" and private_key in {"", "PRESIGNED"}:
            presigned_packages.append(f"APK:{name}")
            continue
        if certificate in SPECIAL_KEYS or private_key in SPECIAL_KEYS:
            fail(f"unsupported external or inconsistent signing metadata for {name}")
        source = strip_certificate_suffix(certificate)
        if not source or strip_certificate_suffix(private_key) != source:
            fail(f"inconsistent certificate/private key metadata for {name}")
        apk_sources.add(source)

    apex_payloads: dict[str, str] = {}
    for record in apex_records:
        name = record.get("name", "")
        payload_public = record.get("public_key", "")
        payload_key = record.get("private_key", "")
        container_cert = record.get("container_certificate", "")
        container_private = record.get("container_private_key", "")
        if not name:
            fail("APEX signing metadata contains an empty name")
        if payload_public == "PRESIGNED" and payload_key == "PRESIGNED":
            presigned_packages.append(f"APEX-PAYLOAD:{name}")
        elif payload_public in SPECIAL_KEYS or payload_key in SPECIAL_KEYS:
            fail(f"unsupported external or inconsistent APEX payload key for {name}")
        else:
            apex_payloads[name] = payload_key
        if container_cert == "PRESIGNED" and container_private == "PRESIGNED":
            presigned_packages.append(f"APEX-CONTAINER:{name}")
            continue
        if container_cert in SPECIAL_KEYS or container_private in SPECIAL_KEYS:
            fail(f"unsupported external or inconsistent APEX container key for {name}")
        source = strip_certificate_suffix(container_cert)
        if not source or strip_certificate_suffix(container_private) != source:
            fail(f"inconsistent APEX container keys for {name}")
        apk_sources.add(source)

    for ota_key in ota_keys:
        if ota_key not in SPECIAL_KEYS:
            apk_sources.add(strip_certificate_suffix(ota_key))

    avb: dict[str, dict[str, str]] = {}
    for key, value in misc.items():
        match = re.fullmatch(r"avb_([a-z0-9_]+)_key_path", key)
        if not match or not value:
            continue
        partition = match.group(1)
        algorithm = misc.get(f"avb_{partition}_algorithm", "")
        if not algorithm:
            fail(f"AVB key for {partition} has no declared algorithm")
        avb[partition] = {"source": value, "algorithm": algorithm}

    legacy_verity = sorted(
        key for key, value in misc.items()
        if value and (key.startswith("verity_") or key.startswith("vboot_"))
        and key.endswith(("key", "key_path"))
    )
    if legacy_verity:
        fail(
            "legacy verity/vboot signing is present but unsupported by the external-key "
            f"policy: {', '.join(legacy_verity)}"
        )

    requirement_identity = {
        "apk_sources": sorted(apk_sources),
        "apex_payloads": dict(sorted(apex_payloads.items())),
        "avb": dict(sorted(avb.items())),
    }
    requirements_sha256 = hashlib.sha256(
        json.dumps(
            requirement_identity, separators=(",", ":"), sort_keys=True
        ).encode("utf-8")
    ).hexdigest()
    return {
        "target_files_sha256": sha256_file(target_files),
        "requirements_sha256": requirements_sha256,
        "apk_sources": sorted(apk_sources),
        "apex_payloads": dict(sorted(apex_payloads.items())),
        "avb": dict(sorted(avb.items())),
        "presigned_packages": sorted(set(presigned_packages)),
    }


def ensure_external(path: pathlib.Path, forbidden_roots: list[pathlib.Path], label: str) -> pathlib.Path:
    try:
        resolved = path.resolve(strict=True)
    except OSError as error:
        fail(f"{label} does not exist: {error}")
    for root in forbidden_roots:
        try:
            resolved.relative_to(root.resolve(strict=True))
        except ValueError:
            continue
        fail(f"{label} must be outside the published source tree: {resolved}")
    return resolved


def require_private_path(path: pathlib.Path, label: str, *, directory: bool = False) -> None:
    info = path.lstat()
    expected = stat.S_ISDIR if directory else stat.S_ISREG
    if path.is_symlink() or not expected(info.st_mode):
        fail(f"{label} must be a non-symlink {'directory' if directory else 'regular file'}")
    if info.st_uid != os.getuid():
        fail(f"{label} must be owned by the build user")
    if info.st_mode & 0o077:
        fail(f"{label} must not be accessible by group or other users")


def certificate_fingerprint(key_base: pathlib.Path) -> str:
    der = run(["openssl", "x509", "-in", str(key_base) + ".x509.pem", "-outform", "DER"])
    return hashlib.sha256(der).hexdigest()


def certificate_public_fingerprint(key_base: pathlib.Path) -> str:
    public = run(
        ["openssl", "x509", "-in", str(key_base) + ".x509.pem", "-pubkey", "-noout"]
    )
    der = run(["openssl", "pkey", "-pubin", "-outform", "DER"], input_bytes=public)
    return hashlib.sha256(der).hexdigest()


def private_public_fingerprint(path: pathlib.Path, *, der: bool = False) -> str:
    command = ["openssl", "pkey", "-in", str(path), "-pubout", "-outform", "DER"]
    if der:
        command[2:2] = ["-inform", "DER"]
    return hashlib.sha256(run(command)).hexdigest()


def require_strong_private_key(path: pathlib.Path, *, der: bool = False) -> None:
    command = ["openssl", "pkey", "-in", str(path), "-text", "-noout"]
    if der:
        command[2:2] = ["-inform", "DER"]
    description = run(command).decode("utf-8", "replace")
    match = re.search(r"(?:Private-Key|Public-Key): \((\d+) bit", description)
    if not match or int(match.group(1)) < 3072:
        fail(f"release key is weaker than RSA-3072 (or unrecognized): {path}")


def source_key_fingerprints(aosp_root: pathlib.Path, requirements: dict[str, object]) -> set[str]:
    fingerprints: set[str] = set()
    # Reject every well-known certificate shipped in AOSP's development-key
    # directory, not only the subset referenced by this particular product.
    # Otherwise a copied `platform` key could be substituted for a product
    # identity that originally used `shared`, and an exact source-key check
    # would miss that it is still publicly known material.
    default_key_root = aosp_root / "build/make/target/product/security"
    if default_key_root.is_dir():
        for cert in sorted(default_key_root.glob("*.x509.pem")):
            base = pathlib.Path(str(cert)[: -len(".x509.pem")])
            fingerprints.add(certificate_fingerprint(base))
            fingerprints.add(certificate_public_fingerprint(base))
    for source in requirements["apk_sources"]:
        base = aosp_root / str(source)
        cert = pathlib.Path(str(base) + ".x509.pem")
        if cert.is_file():
            fingerprints.add(certificate_fingerprint(base))
            fingerprints.add(certificate_public_fingerprint(base))
    for source in requirements["apex_payloads"].values():
        key = aosp_root / str(source)
        if key.is_file():
            fingerprints.add(private_public_fingerprint(key))
    for entry in requirements["avb"].values():
        key = aosp_root / str(entry["source"])
        if key.is_file():
            fingerprints.add(private_public_fingerprint(key))
    return fingerprints


def load_config(path: pathlib.Path) -> dict[str, object]:
    try:
        config = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        fail(f"cannot parse signing config {path}: {error}")
    if not isinstance(config, dict) or config.get("schema") != 1:
        fail("signing config must be a schema-1 JSON object")
    expected = {
        "schema", "key_root", "requirements_sha256", "apk_certificates",
        "apex_payload_keys", "avb_keys", "presigned_packages",
    }
    if set(config) != expected:
        fail("signing config has missing or unexpected top-level fields")
    return config


def safe_avb_algorithm(source_algorithm: str) -> str:
    if source_algorithm in {"SHA256_RSA4096", "SHA512_RSA4096"}:
        return source_algorithm
    if source_algorithm.startswith("SHA512_RSA"):
        return "SHA512_RSA4096"
    if source_algorithm.startswith("SHA256_RSA"):
        return "SHA256_RSA4096"
    fail(f"unsupported AVB algorithm: {source_algorithm}")


def validate_config(
    config_path: pathlib.Path,
    target_files: pathlib.Path,
    workspace_root: pathlib.Path,
    aosp_root: pathlib.Path,
) -> tuple[dict[str, object], dict[str, object], pathlib.Path]:
    forbidden = [workspace_root, aosp_root]
    config_path = ensure_external(config_path, forbidden, "signing config")
    require_private_path(config_path, "signing config")
    config = load_config(config_path)
    key_root_value = config.get("key_root")
    if not isinstance(key_root_value, str) or not pathlib.Path(key_root_value).is_absolute():
        fail("key_root must be an absolute path")
    key_root = ensure_external(pathlib.Path(key_root_value), forbidden, "key root")
    require_private_path(key_root, "key root", directory=True)
    requirements = read_requirements(target_files)
    if config.get("requirements_sha256") != requirements["requirements_sha256"]:
        fail("signing config does not cover this build's exact signing identities")
    if config.get("presigned_packages") != requirements["presigned_packages"]:
        fail("presigned package allowlist does not exactly match this target-files archive")

    apk_config = config.get("apk_certificates")
    apex_config = config.get("apex_payload_keys")
    avb_config = config.get("avb_keys")
    if not isinstance(apk_config, dict) or not isinstance(apex_config, dict) or not isinstance(avb_config, dict):
        fail("signing config key maps must be JSON objects")
    if set(apk_config) != set(requirements["apk_sources"]):
        fail("APK certificate map does not exactly match this target-files archive")
    if set(apex_config) != set(requirements["apex_payloads"]):
        fail("APEX payload-key map does not exactly match this target-files archive")
    if set(avb_config) != set(requirements["avb"]):
        fail("AVB key map does not exactly match this target-files archive")

    forbidden_fingerprints = source_key_fingerprints(aosp_root, requirements)
    seen_private_paths: set[pathlib.Path] = set()
    seen_public_keys: set[str] = set()

    for source, entry in apk_config.items():
        if not isinstance(entry, dict):
            fail(f"APK key entry for {source} is not an object")
        relative = entry.get("key_base")
        expected = entry.get("certificate_sha256")
        if not isinstance(relative, str) or pathlib.Path(relative).is_absolute() or not HEX64.fullmatch(str(expected)):
            fail(f"APK key entry for {source} has invalid path or fingerprint")
        base = (key_root / relative).resolve(strict=False)
        try:
            base.relative_to(key_root)
        except ValueError:
            fail(f"APK key entry for {source} escapes key_root")
        cert = pathlib.Path(str(base) + ".x509.pem")
        private = pathlib.Path(str(base) + ".pk8")
        for path, label in ((cert, "certificate"), (private, "private key")):
            ensure_external(path, forbidden, f"APK {label}")
            require_private_path(path, f"APK {label}")
        actual = certificate_fingerprint(base)
        public = certificate_public_fingerprint(base)
        run([
            "openssl", "x509", "-checkend", str(365 * 24 * 60 * 60),
            "-noout", "-in", str(cert),
        ])
        require_strong_private_key(private, der=True)
        private_public = private_public_fingerprint(private, der=True)
        if actual != expected:
            fail(f"certificate fingerprint mismatch for {source}")
        if public != private_public:
            fail(f"certificate and private key do not match for {source}")
        if actual in forbidden_fingerprints or public in forbidden_fingerprints:
            fail(f"replacement for {source} is an AOSP/default signing key")
        if private in seen_private_paths or public in seen_public_keys:
            fail(f"APK identity {source} reuses another release key")
        seen_private_paths.add(private)
        seen_public_keys.add(public)

    for name, entry in apex_config.items():
        if not isinstance(entry, dict):
            fail(f"APEX key entry for {name} is not an object")
        relative = entry.get("private_key")
        expected = entry.get("public_key_sha256")
        if not isinstance(relative, str) or pathlib.Path(relative).is_absolute() or not HEX64.fullmatch(str(expected)):
            fail(f"APEX key entry for {name} has invalid path or fingerprint")
        private = (key_root / relative).resolve(strict=False)
        try:
            private.relative_to(key_root)
        except ValueError:
            fail(f"APEX key entry for {name} escapes key_root")
        ensure_external(private, forbidden, "APEX private key")
        require_private_path(private, "APEX private key")
        require_strong_private_key(private)
        actual = private_public_fingerprint(private)
        if actual != expected:
            fail(f"APEX public-key fingerprint mismatch for {name}")
        if actual in forbidden_fingerprints:
            fail(f"replacement payload key for {name} is an AOSP/default key")
        if private in seen_private_paths or actual in seen_public_keys:
            fail(f"APEX payload identity {name} reuses another release key")
        seen_private_paths.add(private)
        seen_public_keys.add(actual)

    for partition, entry in avb_config.items():
        if not isinstance(entry, dict):
            fail(f"AVB key entry for {partition} is not an object")
        relative = entry.get("private_key")
        expected = entry.get("public_key_sha256")
        algorithm = entry.get("algorithm")
        if algorithm != safe_avb_algorithm(
                requirements["avb"][partition]["algorithm"]):
            fail(f"AVB algorithm mismatch for {partition}")
        if not isinstance(relative, str) or pathlib.Path(relative).is_absolute() or not HEX64.fullmatch(str(expected)):
            fail(f"AVB key entry for {partition} has invalid path or fingerprint")
        private = (key_root / relative).resolve(strict=False)
        try:
            private.relative_to(key_root)
        except ValueError:
            fail(f"AVB key entry for {partition} escapes key_root")
        ensure_external(private, forbidden, "AVB private key")
        require_private_path(private, "AVB private key")
        require_strong_private_key(private)
        actual = private_public_fingerprint(private)
        if actual != expected or actual in forbidden_fingerprints:
            fail(f"invalid or default AVB key for {partition}")
        if private in seen_private_paths or actual in seen_public_keys:
            fail(f"AVB identity {partition} reuses another release key")
        seen_private_paths.add(private)
        seen_public_keys.add(actual)

    return config, requirements, key_root


def generate_apk_key(base: pathlib.Path, subject: str) -> None:
    base.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.NamedTemporaryFile(prefix="android-key-", dir=base.parent, delete=False) as temp:
        private_pem = pathlib.Path(temp.name)
    try:
        private_pem.chmod(0o600)
        run([
            "openssl", "genpkey", "-algorithm", "RSA",
            "-pkeyopt", "rsa_keygen_bits:4096", "-out", str(private_pem),
        ])
        run([
            "openssl", "req", "-new", "-x509", "-sha256", "-days", "3650",
            "-key", str(private_pem), "-out", str(base) + ".x509.pem",
            "-subj", subject,
        ])
        run([
            "openssl", "pkcs8", "-topk8", "-inform", "PEM", "-outform", "DER",
            "-in", str(private_pem), "-out", str(base) + ".pk8", "-nocrypt",
        ])
        pathlib.Path(str(base) + ".x509.pem").chmod(0o600)
        pathlib.Path(str(base) + ".pk8").chmod(0o600)
    finally:
        private_pem.unlink(missing_ok=True)


def generate_private_key(path: pathlib.Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    run([
        "openssl", "genpkey", "-algorithm", "RSA",
        "-pkeyopt", "rsa_keygen_bits:4096", "-out", str(path),
    ])
    path.chmod(0o600)


def command_generate(args: argparse.Namespace) -> None:
    # Key generation must stay private even when the invoking shell has a
    # permissive umask.  Individual files and directories are chmod'd again
    # below, but setting the umask first closes the creation-time window too.
    os.umask(0o077)
    target_files = pathlib.Path(args.target_files).resolve(strict=True)
    output = pathlib.Path(args.output)
    if not output.is_absolute():
        fail("key output must be an absolute path")
    forbidden = [pathlib.Path(args.workspace_root), pathlib.Path(args.aosp_root)]
    for root in forbidden:
        try:
            output.resolve(strict=False).relative_to(root.resolve(strict=True))
        except ValueError:
            continue
        fail("key output must be outside every source tree")
    if output.exists() and any(output.iterdir()):
        fail(f"refusing to modify non-empty key directory: {output}")
    output.mkdir(parents=True, exist_ok=True, mode=0o700)
    output.chmod(0o700)
    requirements = read_requirements(target_files)
    apk_config: dict[str, object] = {}
    used_destinations: set[str] = set()
    for source in requirements["apk_sources"]:
        relative = apk_destination(source)
        if relative in used_destinations:
            # Known Android identities intentionally converge only when the
            # original identity is the same. Different source keys must not.
            identity = hashlib.sha256(source.encode("utf-8")).hexdigest()[:20]
            relative = f"apk/extra-{identity}"
        used_destinations.add(relative)
        base = output / relative
        cn = pathlib.PurePosixPath(source).name.replace("/", "_")
        generate_apk_key(base, f"/O=reMarkable Android/OU=Release Signing/CN={cn}")
        apk_config[source] = {
            "key_base": relative,
            "certificate_sha256": certificate_fingerprint(base),
        }

    apex_config: dict[str, object] = {}
    for name in requirements["apex_payloads"]:
        relative = apex_destination(name)
        private = output / relative
        generate_private_key(private)
        apex_config[name] = {
            "private_key": relative,
            "public_key_sha256": private_public_fingerprint(private),
        }

    avb_config: dict[str, object] = {}
    for partition, source in requirements["avb"].items():
        relative = f"avb/{partition}.pem"
        private = output / relative
        generate_private_key(private)
        avb_config[partition] = {
            "private_key": relative,
            "public_key_sha256": private_public_fingerprint(private),
            "algorithm": safe_avb_algorithm(source["algorithm"]),
        }

    config = {
        "schema": 1,
        "key_root": str(output.resolve()),
        "requirements_sha256": requirements["requirements_sha256"],
        "apk_certificates": apk_config,
        "apex_payload_keys": apex_config,
        "avb_keys": avb_config,
        "presigned_packages": requirements["presigned_packages"],
    }
    config_path = output / "android-signing.json"
    config_path.write_text(json.dumps(config, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    config_path.chmod(0o600)
    print(config_path)
    if requirements["presigned_packages"]:
        print(
            "Presigned packages retained and requiring provenance review: "
            + ", ".join(requirements["presigned_packages"]),
            file=sys.stderr,
        )


def command_validate(args: argparse.Namespace) -> None:
    config, requirements, _ = validate_config(
        pathlib.Path(args.config),
        pathlib.Path(args.target_files).resolve(strict=True),
        pathlib.Path(args.workspace_root),
        pathlib.Path(args.aosp_root),
    )
    result = {
        "schema": 1,
        "target_files_sha256": requirements["target_files_sha256"],
        "requirements_sha256": requirements["requirements_sha256"],
        "apk_key_count": len(config["apk_certificates"]),
        "apex_key_count": len(config["apex_payload_keys"]),
        "avb_key_count": len(config["avb_keys"]),
        "presigned_packages": requirements["presigned_packages"],
    }
    print(json.dumps(result, sort_keys=True))


def command_arguments(args: argparse.Namespace) -> None:
    config, requirements, key_root = validate_config(
        pathlib.Path(args.config),
        pathlib.Path(args.target_files).resolve(strict=True),
        pathlib.Path(args.workspace_root),
        pathlib.Path(args.aosp_root),
    )
    values: list[str] = ["-o"]
    for source in requirements["apk_sources"]:
        key_base = key_root / config["apk_certificates"][source]["key_base"]
        values.extend(["-k", f"{source}={key_base}"])
    for name in requirements["apex_payloads"]:
        private = key_root / config["apex_payload_keys"][name]["private_key"]
        values.extend(["--extra_apex_payload_key", f"{name}={private}"])
    for partition in requirements["avb"]:
        entry = config["avb_keys"][partition]
        private = key_root / entry["private_key"]
        values.extend([
            f"--avb_{partition}_algorithm", entry["algorithm"],
            f"--avb_{partition}_key", str(private),
        ])
    # NUL-delimited output is consumed directly into a Bash array and cannot
    # be reinterpreted as shell syntax, even if an external path has spaces.
    sys.stdout.buffer.write(b"\0".join(value.encode("utf-8") for value in values) + b"\0")


def command_public_manifest(args: argparse.Namespace) -> None:
    config, requirements, key_root = validate_config(
        pathlib.Path(args.config),
        pathlib.Path(args.target_files).resolve(strict=True),
        pathlib.Path(args.workspace_root),
        pathlib.Path(args.aosp_root),
    )
    public = {
        "schema": 2,
        "target_files_sha256": requirements["target_files_sha256"],
        "requirements_sha256": requirements["requirements_sha256"],
        "apk_certificate_sha256": {
            source: entry["certificate_sha256"]
            for source, entry in sorted(config["apk_certificates"].items())
        },
        "apk_public_key_sha256": {
            source: certificate_public_fingerprint(key_root / entry["key_base"])
            for source, entry in sorted(config["apk_certificates"].items())
        },
        "apex_public_key_sha256": {
            name: entry["public_key_sha256"]
            for name, entry in sorted(config["apex_payload_keys"].items())
        },
        "avb_public_key_sha256": {
            partition: {
                "algorithm": entry["algorithm"],
                "public_key_sha256": entry["public_key_sha256"],
            }
            for partition, entry in sorted(config["avb_keys"].items())
        },
        "presigned_packages": requirements["presigned_packages"],
    }
    print(json.dumps(public, indent=2, sort_keys=True))


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    for command in ("generate", "validate", "arguments", "public-manifest"):
        child = subparsers.add_parser(command)
        child.add_argument("--target-files", required=True)
        child.add_argument("--workspace-root", required=True)
        child.add_argument("--aosp-root", required=True)
        if command == "generate":
            child.add_argument("--output", required=True)
            child.set_defaults(function=command_generate)
        else:
            child.add_argument("--config", required=True)
            child.set_defaults(
                function=(
                    command_validate
                    if command == "validate"
                    else command_public_manifest
                    if command == "public-manifest"
                    else command_arguments
                )
            )
    return parser


def main() -> None:
    args = build_parser().parse_args()
    args.function(args)


if __name__ == "__main__":
    main()
