#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Check tracked source, staged bytes and Git history without logging secrets.

This publication gate complements manual review; it cannot replace rotation
of any credential already disclosed or identify every possible secret.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess


PATTERNS = {
    "private key material": re.compile(
        rb"-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----\s*"
        rb"(?:[A-Za-z0-9+/=]{32,}\s*)+"),
    "provider access token": re.compile(
        rb"\b(?:gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{50,}|"
        rb"AKIA[A-Z0-9]{16}|xox[baprs]-[A-Za-z0-9-]{20,})\b"),
    "URL contains credentials": re.compile(
        rb"https?://[^\s/\x22\x27<>]+:[^\s/@\x22\x27<>]+@"),
    "stored device password": re.compile(rb"(?m)^DeveloperPassword=[A-Za-z0-9]{8,64}\s*$"),
    "Unix password hash": re.compile(rb"\$[156y]\$[A-Za-z0-9./]{8,}\$[A-Za-z0-9./]{20,}"),
    "release download/signing secret": re.compile(
        rb"[\x22\x27](?:secret_key_base64|token_secret_hex|derived_key_hex)[\x22\x27]"
        rb"\s*:\s*[\x22\x27][A-Za-z0-9+/=]{32,}[\x22\x27]"),
}
PRIVATE_PARTS = {".ssh", ".gnupg", ".aws", ".azure", ".kube", ".release-private"}
PRIVATE_NAMES = {".netrc", "_netrc", ".git-credentials", "id_rsa", "id_ed25519",
                 "id_ecdsa", "authorized_keys", "known_hosts", "shadow", "xochitl.conf"}
PRIVATE_SUFFIXES = {".pem", ".der", ".pk8", ".key", ".jks", ".keystore", ".p12", ".pfx"}
SIGNING_FIELDS = {"key_root", "requirements_sha256", "apk_certificates",
                  "apex_payload_keys", "avb_keys"}


def findings(path: str, data: bytes) -> set[str]:
    parts = Path(path).parts
    name = Path(path).name.lower()
    found = {label for label, pattern in PATTERNS.items() if pattern.search(data)}
    if data.startswith(b"\xff\xd8") and any(marker in data for marker in
            (b"Exif\0\0", b"http://ns.adobe.com/xap/1.0/\0")):
        found.add("JPEG contains EXIF/XMP tracking metadata")
    if (PRIVATE_PARTS.intersection(parts) or name in PRIVATE_NAMES
            or Path(name).suffix in PRIVATE_SUFFIXES
            or ((name == ".env" or name.startswith(".env."))
                and name not in {".env.example", ".env.sample"})):
        found.add("private configuration/key path")
    if data.lstrip().startswith(b"{"):
        try:
            document = json.loads(data)
        except (UnicodeError, ValueError, RecursionError):
            document = None
        if isinstance(document, dict) and SIGNING_FIELDS.issubset(document):
            if path != "config/android-signing.example.json" or any(
                    marker not in json.dumps(document) for marker in
                    ("REPLACE_WITH_", "/absolute/path/outside/all/source-trees/")):
                found.add("production Android signing configuration")
    return found


def git(root: Path, *arguments: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(root), *arguments])


def verify(root: Path, history: bool = False) -> int:
    if history and git(root, "rev-parse", "--is-shallow-repository").strip() != b"false":
        print("INVALID  history scan requires a full clone; fetch the complete "
              "history (git fetch --unshallow) or clone without --depth")
        return 1
    violations = set()
    objects = {}
    paths = set()
    for entry in git(root, "ls-files", "--stage", "-z").split(b"\0"):
        if not entry:
            continue
        metadata, encoded = entry.split(b"\t", 1)
        mode, oid, stage = metadata.split()
        name = encoded.decode("utf-8", "surrogateescape")
        paths.add(name)
        if mode not in (b"100644", b"100755") or stage != b"0":
            violations.add((name, "non-regular or unresolved publication entry"))
            continue
        objects.setdefault(oid, set()).add(name)
        path = root / name
        if path.is_symlink() or not path.is_file():
            violations.add((name, "missing or redirected publication file"))
            continue
        for category in findings(name, path.read_bytes()):
            violations.add((name, category))
    if history:
        for entry in git(root, "rev-list", "--objects", "--all").splitlines():
            fields = entry.split(b" ", 1)
            oid = fields[0]
            name = (fields[1].decode("utf-8", "surrogateescape") if len(fields) == 2
                    else "commit-or-tag")
            objects.setdefault(oid, set()).add(name)
    # A clean working file must not conceal an already staged credential.
    with subprocess.Popen(["git", "-C", str(root), "cat-file", "--batch"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        for oid, names in objects.items():
            process.stdin.write(oid + b"\n")
            process.stdin.flush()
            header = process.stdout.readline().split()
            if len(header) != 3:
                raise ValueError("cannot inspect a publication Git object")
            data = process.stdout.read(int(header[2]))
            if process.stdout.read(1) != b"\n":
                raise ValueError("truncated publication Git object")
            if header[1] not in (b"blob", b"commit", b"tag"):
                continue
            for name in names:
                for category in findings(name, data):
                    violations.add((f"{name} [object {oid.decode()[:12]}]", category))
        process.stdin.close()
        if process.wait() != 0:
            raise ValueError("Git object inspection failed")
    for name, category in sorted(violations):
        print(f"INVALID  {category}: {name!r}")
    if violations:
        return 1
    print(f"OK       secret/privacy scan: {len(paths)} tracked files, "
          f"{len(objects)} Git objects; matched values never logged")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--history", action="store_true")
    args = parser.parse_args()
    try:
        return verify(args.root.resolve(), args.history)
    except (OSError, ValueError, subprocess.CalledProcessError):
        print("INVALID  publication source or Git objects could not be inspected")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
