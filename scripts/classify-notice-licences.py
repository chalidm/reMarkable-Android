#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Classify the copyleft components inside an Android NOTICE.xml.

An AOSP system image is a mixed-licence build, and only the copyleft parts
carry a corresponding-source obligation on whoever redistributes the binary.
The image states its own licences in `system/etc/NOTICE.xml.gz`, so the reviewed
list is derived from the artifact rather than maintained by hand: a base image
bump changes this output, and `audit-redistributed-licences.sh` refuses to build
until the difference has been looked at.

Three families are distinguished:

  GPL      a copyleft program whose upstream source must be offered
  LGPL     likewise, for the weak-copyleft libraries
  GPL-CPE  GPL with the Classpath Exception - OpenJDK, libcore and ART. The
           exception changes linking terms, not the source-conveyance duty;
           those AOSP projects must therefore be archived too.

Reads one or more NOTICE.xml paths and writes `family<TAB>component` lines,
sorted, to stdout.
"""
from __future__ import annotations

import collections
import re
import sys

CONTENT = re.compile(
    r'<file-content contentId="([0-9a-f]+)"><!\[CDATA\[(.*?)\]\]></file-content>',
    re.S,
)
NAME = re.compile(r'<file-name contentId="([0-9a-f]+)" lib="([^"]*)">([^<]*)</file-name>')


def family(text: str) -> str | None:
    lowered = text.lower()
    if "gnu lesser general public" in lowered:
        return "LGPL"
    if "gnu general public license" in lowered:
        # The exception is granted in prose next to the licence text, so match
        # the pairing rather than the word "classpath" alone.
        if "classpath" in lowered and "exception" in lowered:
            return "GPL-CPE"
        return "GPL"
    return None


def classify(paths: list[str]) -> list[str]:
    found: dict[str, set[str]] = collections.defaultdict(set)
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as handle:
            document = handle.read()
        libraries: dict[str, set[str]] = collections.defaultdict(set)
        for content_id, library, _ in NAME.findall(document):
            if library:
                libraries[content_id].add(library)
        for content_id, text in CONTENT.findall(document):
            kind = family(text)
            if kind is None:
                continue
            found[kind] |= libraries.get(content_id, set())
    lines = []
    for kind in ("GPL", "LGPL", "GPL-CPE"):
        for component in sorted(found[kind]):
            lines.append(f"{kind}\t{component}")
    return lines


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(f"usage: {argv[0]} NOTICE.xml [NOTICE.xml ...]", file=sys.stderr)
        return 2
    lines = classify(argv[1:])
    if not lines:
        print("no copyleft components found; the NOTICE is probably not an "
              "Android NOTICE.xml", file=sys.stderr)
        return 1
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
