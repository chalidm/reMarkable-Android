#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Verify source and compiled app identities against the host role contract."""

import argparse
from pathlib import Path
import re
import subprocess
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
VENDOR = ROOT / "android/vendor/remarkable/ferrari"
CONTRACT = ROOT / "packaging/rootfs/usr/share/remarkable-android/host-app-auth.tsv"
ANDROID = "{http://schemas.android.com/apk/res/android}"
PREFIX = "com.remarkable.permission.HOST_"
ROLE_GIDS = {"CONTROL": "oem_2900", "EINK_CONTROL": "oem_2901",
             "POWER_CONTROL": "oem_2902", "DISPLAY_METRICS": "oem_2903",
             "INK_CONTROL": "oem_2905"}


def contracts():
    result = {}
    for line in CONTRACT.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        artifact, package, roles = line.split("\t")
        if (package in result or not re.fullmatch(r"[A-Za-z]+", artifact)
                or not re.fullmatch(r"com\.remarkable\.[a-z.]+", package)
                or not re.fullmatch(r"[A-Z_]+(?:,[A-Z_]+)*", roles)
                or len(roles.split(",")) != len(set(roles.split(",")))
                or not set(roles.split(",")) <= ROLE_GIDS.keys()):
            raise ValueError("invalid or duplicate host-app contract")
        result[package] = (artifact, {PREFIX + role for role in roles.split(",")})
    if not result:
        raise ValueError("empty host-app contract")
    return result


def source_manifests():
    found = {}
    for path in VENDOR.rglob("AndroidManifest.xml"):
        manifest = ET.parse(path).getroot()
        requested = {item.get(ANDROID + "name")
                     for item in manifest.findall("uses-permission")}
        host_roles = {name for name in requested if name and name.startswith(PREFIX)}
        if host_roles:
            if manifest.get("package") in found:
                raise ValueError("duplicate host-client source package")
            found[manifest.get("package")] = (path, manifest, host_roles)
    return found


def validate_badging(package, version, required, badging, tree):
    if not re.search(r"package: name='" + re.escape(package)
                     + r"' versionCode='" + re.escape(version) + "'", badging):
        raise ValueError(f"{package}: compiled identity/version is stale")
    granted = set(re.findall(r"uses-permission: name='(" + re.escape(PREFIX)
                             + r"[A-Z_]+)'", badging))
    if granted != required:
        raise ValueError(f"{package}: compiled host roles do not match its contract")
    if "android:sharedUserId(" in tree and not re.search(
            r"android:sharedUserMaxSdkVersion\([^)]*\)=32(?:\s|$)", tree):
        raise ValueError(f"{package}: compiled manifest retains a shared UID on clean Android 13")


def signer_digests(apksigner, apk):
    report = subprocess.check_output([str(apksigner), "verify", "--print-certs",
                                      str(apk)], text=True)
    digests = set(re.findall(r"^Signer #[0-9]+ certificate SHA-256 digest: ([a-f0-9]{64})$",
                             report, re.MULTILINE))
    if not digests:
        raise ValueError(f"{apk.name}: cannot verify the APK signer")
    return digests


def validate_provisioner(badging, tree, manifest):
    version = manifest.get(ANDROID + "versionCode")
    if f"package: name='com.remarkable.eink.provision' versionCode='{version}'" not in badging:
        raise ValueError("provisioner APK is stale")
    query_block = re.search(r"(?m)^( +)E: queries[^\n]*\n", tree)
    names = set()
    if query_block:
        indent = len(query_block.group(1))
        for line in tree[query_block.end():].splitlines():
            if line.strip() and len(line) - len(line.lstrip()) <= indent:
                break
            match = re.search(r'android:name\([^)]*\)="([^"]+)"', line)
            if match:
                names.add(match.group(1))
    expected = {node.get(ANDROID + "name") for node in manifest.findall("queries/package")}
    if names != expected or names != {"com.android.nfc", "com.android.printspooler"}:
        raise ValueError("provisioner lacks narrow resident-package visibility")


def verify(aapt2=None, output=None):
    expected = contracts()
    sources = source_manifests()
    if sources.keys() != expected.keys():
        raise ValueError("published host clients and authentication contract differ")
    publisher = ET.parse(VENDOR / "provision/AndroidManifest.xml").getroot()
    permissions = {item.get(ANDROID + "name"): item.get(ANDROID + "protectionLevel")
                   for item in publisher.findall("permission")}
    mapping = ET.parse(VENDOR / "permissions/remarkable-host-control.xml").getroot()
    mapped = {item.get("name"): {group.get("gid") for group in item.findall("group")}
              for item in mapping.findall("permission")}
    for role, gid in ROLE_GIDS.items():
        if (permissions.get(PREFIX + role) != "signature"
                or mapped.get(PREFIX + role) != {gid}):
            raise ValueError(f"{role}: signature-only permission/GID mapping differs from host")
    if aapt2 and output:
        # The permission owner and all clients must use the platform signer.
        # This consistency check complements, not replaces, the production
        # signing gate that rejects public/development keys in release images.
        apksigner = aapt2.parent / "apksigner"
        platform = signer_digests(apksigner, output / "system/framework/framework-res.apk")
        publisher_apk = output / "system/app/EinkProvision/EinkProvision.apk"
        if signer_digests(apksigner, publisher_apk) != platform:
            raise ValueError("host permission publisher has a different platform signer")
        validate_provisioner(
            subprocess.check_output([str(aapt2), "dump", "badging", str(publisher_apk)], text=True),
            subprocess.check_output([str(aapt2), "dump", "xmltree", str(publisher_apk),
                                     "--file", "AndroidManifest.xml"], text=True), publisher)
    for package, (artifact, required) in expected.items():
        path, manifest, requested = sources[package]
        if requested != required:
            raise ValueError(f"{path}: host roles exceed or omit the app's contract")
        if manifest.get(ANDROID + "sharedUserId") and manifest.get(
                ANDROID + "sharedUserMaxSdkVersion") != "32":
            raise ValueError(f"{path}: must use an isolated UID on clean Android 13")
        for permission in required:
            if permissions.get(permission) != "signature" or permission not in mapped:
                raise ValueError(f"{permission}: missing signature-only definition/GID mapping")
        if aapt2 and output:
            apk = output / "system/priv-app" / artifact / (artifact + ".apk")
            badging = subprocess.check_output([str(aapt2), "dump", "badging", str(apk)], text=True)
            tree = subprocess.check_output([str(aapt2), "dump", "xmltree", str(apk),
                                            "--file", "AndroidManifest.xml"], text=True)
            validate_badging(package, manifest.get(ANDROID + "versionCode"),
                             required, badging, tree)
            if signer_digests(apksigner, apk) != platform:
                raise ValueError(f"{package}: platform/host permission signer mismatch")
        print(f"OK       {package}: isolated-install identity and least-privilege roles")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aapt2", type=Path)
    parser.add_argument("--android-output", type=Path)
    args = parser.parse_args()
    if bool(args.aapt2) != bool(args.android_output):
        parser.error("--aapt2 and --android-output must be supplied together")
    try:
        verify(args.aapt2, args.android_output)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"INVALID  host-app authentication: {error}\n")


if __name__ == "__main__":
    main()
