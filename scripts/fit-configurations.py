#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""List the boot configurations offered by a FIT boot image.

usage: fit-configurations.py BOOT_IMAGE

The stock bootloader selects one configuration of the boot image by name, per
board revision. An Android boot image that lacks a name the bootloader asks for
does not boot, so each stock base records the names of its stock boot image in
RM_STOCK_FIT_CONFIGURATIONS and the build is checked against them.

BOOT_IMAGE is a plain FIT (Paper Pro) or a FIT inside an AHAB container (Paper
Pro Move). The names are printed one per line in image order. Nothing but the
flattened-tree structure is read; no payload is executed or unpacked.
"""
import struct
import sys

FDT_MAGIC = b"\xd0\x0d\xfe\xed"
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


def locate_tree(data):
    """Return the first embedded flattened tree that has a /configurations node."""
    position = data.find(FDT_MAGIC)
    while position != -1:
        header = data[position:position + 40]
        if len(header) == 40:
            (_, total, structure, strings, _, version, _, _, strings_size,
             structure_size) = struct.unpack(">10I", header)
            if (version >= 16 and structure + structure_size <= len(data) - position
                    and strings + strings_size <= len(data) - position
                    and total >= structure + structure_size):
                tree = data[position:]
                names = configurations(
                    tree[structure:structure + structure_size],
                    tree[strings:strings + strings_size])
                if names:
                    return names
        position = data.find(FDT_MAGIC, position + 1)
    return []


def configurations(structure, strings):
    names, path, offset = [], [], 0
    while offset + 4 <= len(structure):
        (token,) = struct.unpack_from(">I", structure, offset)
        offset += 4
        if token == FDT_BEGIN_NODE:
            end = structure.index(b"\0", offset)
            name = structure[offset:end].decode("ascii")
            offset = (end + 4) & ~3
            if path == ["", "configurations"]:
                names.append(name)
            path.append(name)
        elif token == FDT_END_NODE:
            if not path:
                return []
            path.pop()
        elif token == FDT_PROP:
            length, _ = struct.unpack_from(">II", structure, offset)
            offset = (offset + 8 + length + 3) & ~3
        elif token == FDT_NOP:
            continue
        elif token == FDT_END:
            break
        else:
            return []
    del strings  # property names are not needed to list node names
    return names


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__.split("\n\n")[1])
    with open(sys.argv[1], "rb") as stream:
        names = locate_tree(stream.read())
    if not names:
        sys.exit(f"No FIT boot configurations found in {sys.argv[1]}")
    for name in names:
        if not all(character.isalnum() or character in "._-@," for character in name):
            sys.exit(f"Unexpected boot configuration name: {name!r}")
        print(name)


if __name__ == "__main__":
    main()
