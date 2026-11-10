#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Reject an E-Ink Center APK with missing or stale Refresh help content."""
from pathlib import Path
import sys
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "android/vendor/remarkable/ferrari/einkcenter"


def verify(apk):
    with zipfile.ZipFile(apk) as archive:
        for layout in ("dialog_refresh_help", "item_refresh_help"):
            if f"res/layout/{layout}.xml" not in archive.namelist():
                raise ValueError(f"missing {layout}")
        resources = archive.read("resources.arsc")
        for entry in ET.parse(APP / "res/values/refresh_help.xml").getroot():
            value = "".join(entry.itertext()).replace("\\'", "'")
            if not any(value.encode(encoding) in resources
                       for encoding in ("utf-8", "utf-16le")):
                raise ValueError(f"missing or stale string {entry.get('name')}")
        old = "Tap cleanup counts finger taps only"
        if any(old.encode(encoding) in resources for encoding in ("utf-8", "utf-16le")):
            raise ValueError("obsolete inline Refresh explanation remains")
        dex = b"".join(archive.read(name) for name in archive.namelist()
                       if name.endswith(".dex"))
        for marker in (b"E-Ink refresh help", b"refresh help open", b"refresh help close"):
            if marker not in dex:
                raise ValueError("missing task-less help window lifecycle")


if __name__ == "__main__":
    try:
        if len(sys.argv) != 2:
            raise ValueError("usage: verify-refresh-help.py EinkCenter.apk")
        verify(Path(sys.argv[1]))
    except (ValueError, KeyError, OSError, zipfile.BadZipFile) as error:
        raise SystemExit(f"INVALID  E-Ink Center Refresh help: {error}") from error
    print("OK       E-Ink Center: complete Refresh help and no obsolete inline paragraph")
