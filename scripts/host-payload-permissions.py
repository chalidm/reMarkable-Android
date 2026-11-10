#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deployment permissions are independent of private builder-directory modes.

Only the disposable, secret-free host payload staging tree may be normalized.
Private build directories, keys and generated on-device credentials are outside
this contract. Never apply this recursively to a workspace or a live tablet.
"""
import argparse
import os
from pathlib import Path, PurePosixPath
import stat
import tarfile

FILE_MODES = {0o444, 0o644, 0o555, 0o755}


def check_mode(name, mode, directory=False):
    if (directory and mode != 0o755) or (not directory and mode not in FILE_MODES):
        raise ValueError(f"unsafe host payload permissions at {name}: {mode:04o}")


def normalize_tree(root):
    root = Path(root)
    if root.is_symlink() or not root.is_dir():
        raise ValueError("payload stage must be a real directory")
    entries = [root]
    for directory, children, files in os.walk(root, followlinks=False):
        entries.extend(Path(directory, name) for name in children + files)
    for path in entries:
        mode = path.lstat().st_mode
        if stat.S_ISLNK(mode):
            continue
        if mode & 0o7000:
            raise ValueError(f"special permission bits in payload stage: {path.relative_to(root)}")
        if stat.S_ISDIR(mode):
            desired = 0o755
        elif stat.S_ISREG(mode):
            if path.stat().st_nlink != 1:
                raise ValueError("payload normalization must not affect hard-linked build inputs")
            # Preserve executable intent and deliberately read-only artifacts.
            desired = (0o555 if mode & stat.S_IXUSR else 0o444) | (mode & stat.S_IWUSR)
        else:
            raise ValueError("special file in host payload stage")
        path.chmod(desired)


def verify_archive(archive):
    seen = set()
    links = set()
    with tarfile.open(archive) as source:
        for member in source:
            name = member.name
            if name.startswith('./'):
                name = name[2:]
            name = name.rstrip('/') or '.'
            if name != '.' and (name.startswith('/') or any(
                    part in ('', '.', '..') for part in name.split('/'))):
                raise ValueError("unsafe host payload path")
            if name in seen:
                raise ValueError(f"duplicate host payload path: {name}")
            seen.add(name)
            if member.uid != 0 or member.gid != 0:
                raise ValueError(f"host payload is not root-owned: {name}")
            if any(str(parent) in links for parent in PurePosixPath(name).parents):
                raise ValueError("host payload writes through a symlink")
            if member.isdir():
                check_mode(name, member.mode, directory=True)
            elif member.isfile():
                check_mode(name, member.mode)
            elif member.issym():
                if member.linkname.startswith('/') or not member.linkname:
                    raise ValueError("unsafe host payload symlink")
                depth = len(PurePosixPath(name).parent.parts)
                for part in member.linkname.split('/'):
                    if part == '..':
                        depth -= 1
                    elif part not in ('', '.'):
                        depth += 1
                    if depth < 0:
                        raise ValueError("host payload symlink escapes the root")
                if name == '.' or any(path.startswith(name + '/') for path in seen):
                    raise ValueError("host payload symlink replaces a directory")
                links.add(name)
            else:
                raise ValueError("special file in host payload archive")
    if '.' not in seen:
        raise ValueError("host payload lacks the audited root-directory entry")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--normalize-stage', type=Path)
    group.add_argument('--verify-archive', type=Path)
    args = parser.parse_args()
    try:
        if args.normalize_stage:
            normalize_tree(args.normalize_stage)
            print('Normalized public host-payload deployment permissions')
        else:
            verify_archive(args.verify_archive)
            print('Host-payload ownership and deployment permissions verified')
    except (ValueError, OSError, tarfile.TarError) as error:
        parser.exit(1, f'INVALID: {error}\n')


if __name__ == '__main__':
    main()
