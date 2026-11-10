# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Prepare a narrow, offline Android 13 shared-UID migration; never edit live data.

The ABX format is described by the pinned AOSP BinaryXmlSerializer and
BinaryXmlPullParser. This implementation changes fixed-width fields only:
all other bytes, including certificates, interned strings and typed values,
remain exactly as backed up. Unknown or ambiguous layouts are rejected.
"""

import argparse
from dataclasses import dataclass, field
import hashlib
import json
from pathlib import Path
import struct


PACKAGES = ("com.remarkable.android", "com.remarkable.eink.metrics",
            "com.remarkable.inkpad", "com.remarkable.marginnotes")


@dataclass
class Attribute:
    value: object
    kind: int
    name_start: int
    name_end: int
    value_start: int
    value_end: int


@dataclass
class Element:
    tag: bytes
    parent: object
    attrs: dict = field(default_factory=dict)

    def get(self, name, default=None):
        attr = self.attrs.get(name.encode("ascii"))
        return default if attr is None else attr.value


class Abx:
    """Bounded ABX-v0 reader retaining exact attribute byte locations."""
    def __init__(self, data):
        if not data.startswith(b"ABX\0") or len(data) > 16 * 1024 * 1024:
            raise ValueError("expected bounded Android binary XML version 0")
        self.data, self.pos = data, 4
        self.strings, self.definitions, self.elements = [], [], []
        stack = []
        root_count = 0
        attributes_allowed = False
        ended = False
        while self.pos < len(data):
            event = self.take(1)[0]
            token, kind = event & 15, event & 240
            if token in (0, 1):
                if kind != 16 or stack:
                    raise ValueError("invalid ABX document boundary")
                if token == 1:
                    ended = True
                    break
            elif token == 2:
                if kind != 48:
                    raise ValueError("invalid ABX element type")
                node = Element(self.intern(), stack[-1] if stack else None)
                root_count += not stack
                self.elements.append(node)
                stack.append(node)
                attributes_allowed = True
            elif token == 3:
                if kind != 48 or not stack or self.intern() != stack[-1].tag:
                    raise ValueError("unbalanced ABX element")
                stack.pop()
                attributes_allowed = False
            elif token == 15:
                if not stack or not attributes_allowed:
                    raise ValueError("orphan ABX attribute")
                name_start = self.pos
                name = self.intern()
                name_end = self.pos
                value_start = self.pos
                if kind in (16, 192, 208):
                    value = {16: None, 192: True, 208: False}[kind]
                elif kind == 48:
                    value = self.intern()
                elif kind in (32, 64, 80):
                    value = self.sized_bytes()
                elif kind in (96, 112):
                    value = struct.unpack(">i", self.take(4))[0]
                elif kind in (128, 144):
                    value = struct.unpack(">q", self.take(8))[0]
                elif kind in (160, 176):
                    value = self.take(4 if kind == 160 else 8)
                else:
                    raise ValueError("unknown ABX value type")
                if name in stack[-1].attrs:
                    raise ValueError("duplicate ABX attribute")
                stack[-1].attrs[name] = Attribute(value, kind, name_start,
                                                  name_end, value_start, self.pos)
            elif 4 <= token <= 10 and kind == 32:
                self.sized_bytes()
                attributes_allowed = False
            else:
                raise ValueError("unknown ABX token")
        if not ended or self.pos != len(data) or stack or root_count != 1:
            raise ValueError("incomplete or ambiguous ABX document")

    def take(self, size):
        if self.pos + size > len(self.data):
            raise ValueError("truncated ABX value")
        result = self.data[self.pos:self.pos + size]
        self.pos += size
        return result

    def sized_bytes(self):
        return self.take(struct.unpack(">H", self.take(2))[0])

    def intern(self):
        offset = self.pos
        reference = struct.unpack(">H", self.take(2))[0]
        if reference == 65535:
            value = self.sized_bytes()
            if len(self.strings) < 65535:
                self.strings.append(value)
                self.definitions.append(offset)
            return value
        if reference >= len(self.strings):
            raise ValueError("invalid ABX string reference")
        return self.strings[reference]

    def change_uid(self, result, node, attribute, uid, rename=None):
        attr = node.attrs[attribute.encode("ascii")]
        if attr.kind != 96 or attr.value != 1000 or attr.value_end - attr.value_start != 4:
            raise ValueError("UID is not the expected typed legacy system identity")
        if rename:
            target = rename.encode("ascii")
            if target in node.attrs or attr.name_end - attr.name_start != 2:
                raise ValueError("cannot safely rename an interned UID definition")
            references = [i for i, name in enumerate(self.strings)
                          if name == target and self.definitions[i] < attr.name_start]
            if not references:
                raise ValueError("replacement UID name was not previously interned")
            result[attr.name_start:attr.name_end] = struct.pack(">H", references[0])
        result[attr.value_start:attr.value_end] = struct.pack(">i", uid)


def migrate_packages(data, occupied=()):
    document = Abx(data)
    if document.elements[0].tag != b"packages":
        raise ValueError("wrong PackageManager document")
    used = set(occupied)
    selected = {name: [] for name in PACKAGES}
    for node in document.elements:
        if node.tag in (b"package", b"updated-package", b"shared-user"):
            for attribute in ("userId", "sharedUserId"):
                value = node.get(attribute)
                if isinstance(value, int):
                    used.add(value)
        if node.parent is document.elements[0] and node.tag in (b"package", b"updated-package"):
            name = node.get("name")
            for target in PACKAGES:
                if name == target.encode("ascii"):
                    selected[target].append(node)
    next_uid = max([9999] + [uid for uid in used if 10000 <= uid < 20000]) + 1
    if next_uid + len(PACKAGES) > 20000:
        raise ValueError("no unused application UID range")
    assignments = {name: next_uid + i for i, name in enumerate(PACKAGES)}
    result = bytearray(data)
    for name, nodes in selected.items():
        if (sum(node.tag == b"package" for node in nodes) != 1
                or sum(node.tag == b"updated-package" for node in nodes) > 1):
            raise ValueError(f"{name}: missing or duplicate package records")
        for node in nodes:
            if node.get("sharedUserId") != 1000 or node.get("userId") is not None:
                raise ValueError(f"{name}: not the expected shared system UID")
            document.change_uid(result, node, "sharedUserId", assignments[name], "userId")
    verify = Abx(bytes(result))
    selected_nodes = {id(node) for nodes in selected.values() for node in nodes}
    for before, after in zip(document.elements, verify.elements):
        if id(before) in selected_nodes:
            expected = {key: attr.value for key, attr in before.attrs.items()}
            del expected[b"sharedUserId"]
            expected[b"userId"] = assignments[before.get("name").decode("ascii")]
        else:
            expected = {key: attr.value for key, attr in before.attrs.items()}
        if (before.tag != after.tag
                or expected != {key: attr.value for key, attr in after.attrs.items()}):
            raise ValueError("migration altered an unrelated package attribute")
    return bytes(result), assignments


def migrate_appops(data, assignments):
    document = Abx(data)
    if document.elements[0].tag != b"app-ops":
        raise ValueError("wrong app-ops document")
    result = bytearray(data)
    for node in document.elements:
        if node.tag != b"uid" or node.parent is None or node.parent.tag != b"pkg":
            continue
        package = node.parent.get("n")
        for name, uid in assignments.items():
            if package == name.encode("ascii"):
                document.change_uid(result, node, "n", uid)
    Abx(bytes(result))
    return bytes(result)


def migrate_list(data, assignments):
    result, seen = [], set()
    for line in data.decode("utf-8").splitlines(keepends=True):
        fields = line.split()
        if fields and fields[0] in assignments:
            if len(fields) < 6 or fields[1] != "1000" or fields[0] in seen:
                raise ValueError("ambiguous packages.list identity")
            seen.add(fields[0])
            fields[1] = str(assignments[fields[0]])
            # Never copy the shared system UID's permission union. PMS writes
            # the correct supplementary groups from signature grants at boot.
            fields[5] = "none"
            line = " ".join(fields) + "\n"
        result.append(line)
    if seen != assignments.keys():
        raise ValueError("packages.list omits a migration target")
    return "".join(result).encode("utf-8")


def prepare(source, output):
    if output.exists():
        raise ValueError("output directory already exists; never overwrite a prior transaction")
    before = {name: (source / name).read_bytes()
              for name in ("packages.xml", "packages.list", "appops.xml")}
    occupied = {int(line) for line in (source / "occupied-uids.txt").read_text().splitlines()}
    package_data, assignments = migrate_packages(before["packages.xml"], occupied)
    after = {"packages.xml": package_data,
             "packages.list": migrate_list(before["packages.list"], assignments),
             "appops.xml": migrate_appops(before["appops.xml"], assignments)}
    manifest = {"schema": 1, "android_user": 0, "old_uid": 1000,
                "assignments": assignments, "files": {}}
    for name in before:
        manifest["files"][name] = {
            "before_sha256": hashlib.sha256(before[name]).hexdigest(),
            "after_sha256": hashlib.sha256(after[name]).hexdigest()}
    output.mkdir(mode=0o700)
    for name, data in after.items():
        (output / name).write_bytes(data)
    (output / "assignments.tsv").write_text("".join(
        f"{name}\t1000\t{uid}\n" for name, uid in assignments.items()))
    (output / "files.tsv").write_text("".join(
        f"{name}\t{values['before_sha256']}\t{values['after_sha256']}\n"
        for name, values in manifest["files"].items()))
    (output / "migration.json").write_text(json.dumps(manifest, indent=2) + "\n")
    names = [*after, "assignments.tsv", "files.tsv", "migration.json"]
    (output / "SHA256SUMS").write_text("".join(
        f"{hashlib.sha256((output / name).read_bytes()).hexdigest()}  {name}\n"
        for name in names))
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(prepare(args.input, args.output), indent=2))
    except (ValueError, OSError) as error:
        parser.exit(1, f"Identity migration refused: {error}\n")
