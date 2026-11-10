#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Pin signed AOSP tag objects to their exact peeled commits.

repo's shallow checkout path cannot initialize some projects whose manifest
revision is an annotated tag object. The commit named by the signed tag is the
same source revision, but is directly checkoutable. This helper only operates
on objects already fetched into .repo; it never contacts the network.
"""

from __future__ import annotations

import pathlib
import subprocess
import sys


def git(git_dir: pathlib.Path, *arguments: str) -> str | None:
    result = subprocess.run(
        ["git", f"--git-dir={git_dir}", *arguments],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return result.stdout.strip() if result.returncode == 0 else None


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[1]
    target = {}
    for line in (root / "config" / "target.env").read_text().splitlines():
        if line and not line.startswith("#"):
            key, value = line.split("=", 1)
            target[key] = value
    aosp_tag = target["RM_ANDROID_AOSP_TAG"]
    aosp = root / target["RM_ANDROID_WORKTREE"]
    destination = root / target["RM_ANDROID_LLVM_PIN_MANIFEST"]
    projects_root = aosp / ".repo" / "projects"
    if not projects_root.is_dir():
        raise SystemExit("AOSP repo metadata is missing")
    tag = f"refs/tags/{aosp_tag}"
    pins: list[tuple[str, str]] = []
    for git_dir in sorted(projects_root.rglob("*.git")):
        if not git_dir.is_dir() or git(git_dir, "cat-file", "-t", tag) != "tag":
            continue
        remotes = git(git_dir, "config", "--get-regexp", r"^remote\..*\.projectname$")
        if not remotes:
            continue
        names = {line.split(maxsplit=1)[1] for line in remotes.splitlines() if " " in line}
        if len(names) != 1:
            raise SystemExit(f"cannot identify manifest project for {git_dir}")
        name = names.pop()
        commit = git(git_dir, "rev-parse", f"{tag}^{{commit}}")
        if commit is None or len(commit) != 40:
            raise SystemExit(f"cannot peel fetched AOSP tag in {name}")
        pins.append((name, commit))

    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        "<manifest>",
        f"  <!-- Generated from already-fetched signed {aosp_tag} tag objects.",
        "       Each revision is the exact commit named by that project's tag. -->",
    ]
    for name, commit in pins:
        lines.append(f'  <extend-project name="{name}" revision="{commit}" />')
    lines.append("</manifest>")
    destination.write_text("\n".join(lines) + "\n")
    print(f"Pinned {len(pins)} annotated AOSP tags in {destination}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
