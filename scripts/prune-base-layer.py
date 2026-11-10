#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Subtract a reviewed path set from the pinned reDroid layer, in stream.

The layer is piped from the pinned OCI archive straight into mksquashfs, so
this filter sits in that pipe and rewrites tar headers untouched: ownership,
modes and xattrs come from the pinned image exactly as before, and no part of
the build needs root.

Fail-closed by construction. Every manifest entry must match at least one
member of the stream; an entry that matches nothing means the pinned base is
not the image the prune set was reviewed against, and the build stops rather
than shipping a partially pruned root. A kept hard link pointing at a pruned
member is the same class of error.

usage: prune-base-layer.py MANIFEST REPORT < layer.tar > pruned.tar
"""

import sys
import tarfile


def load_manifest(path):
    files, directories = set(), []
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            entry = line.strip()
            if not entry or entry.startswith("#"):
                continue
            if entry.startswith("/") or ".." in entry.split("/"):
                raise SystemExit(f"unsafe prune entry: {entry}")
            if entry.endswith("/"):
                directories.append(entry.rstrip("/"))
            else:
                files.add(entry)
    if not files and not directories:
        raise SystemExit("prune manifest is empty")
    return files, directories


def normalize(name):
    while name.startswith("./"):
        name = name[2:]
    return name.lstrip("/").rstrip("/")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    manifest_path, report_path = sys.argv[1], sys.argv[2]
    files, directories = load_manifest(manifest_path)
    matched = {entry: 0 for entry in files}
    matched.update({entry + "/": 0 for entry in directories})

    dropped, dropped_bytes, kept_links = [], 0, {}
    # Streamed both ways: the layer never lands on disk uncompressed.
    with tarfile.open(fileobj=sys.stdin.buffer, mode="r|*") as source, \
            tarfile.open(fileobj=sys.stdout.buffer, mode="w|") as target:
        for member in source:
            name = normalize(member.name)
            key = None
            if name in files:
                key = name
            else:
                for directory in directories:
                    if name == directory or name.startswith(directory + "/"):
                        key = directory + "/"
                        break
            if key is not None:
                matched[key] += 1
                dropped.append(name)
                if member.isreg():
                    dropped_bytes += member.size
                continue
            if member.islnk():
                kept_links[name] = normalize(member.linkname)
            target.addfile(member, source.extractfile(member)
                           if member.isreg() else None)

    unmatched = sorted(entry for entry, count in matched.items() if count == 0)
    if unmatched:
        raise SystemExit(
            "pinned base does not contain these reviewed prune entries "
            "(the image changed; re-review before building): " + ", ".join(unmatched))

    dropped_set = set(dropped)
    broken = sorted(link for link, target_name in kept_links.items()
                    if target_name in dropped_set)
    if broken:
        raise SystemExit(
            "pruning would break kept hard links: " + ", ".join(broken))

    with open(report_path, "w", encoding="utf-8") as report:
        report.write(f"# {len(dropped)} members removed, "
                     f"{dropped_bytes} uncompressed bytes\n")
        for name in sorted(dropped):
            report.write(name + "\n")
    print(f"pruned {len(dropped)} members "
          f"({dropped_bytes / 1048576:.1f} MiB uncompressed) from the reDroid base",
          file=sys.stderr)


if __name__ == "__main__":
    main()
