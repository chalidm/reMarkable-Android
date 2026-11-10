#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

image="${1:-}"
[[ -n "$image" && -f "$image" && ! -L "$image" ]] || {
    echo 'Usage: verify-pristine-data-image.sh ANDROID_DATA_IMAGE' >&2
    exit 2
}
for command in debugfs e2fsck python3; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing pristine-data verification dependency: $command" >&2
        exit 1
    }
done

# A public payload must never inherit packages.xml, app data, accounts, or the
# old shared-UID assignments from a development image.  The freshly formatted
# filesystem contains only ext4's empty lost+found directory.
e2fsck -fn "$image" >/dev/null
python3 - "$image" <<'PY'
import re
import subprocess
import sys

image = sys.argv[1]

def names(path):
    output = subprocess.run(
        ["debugfs", "-R", f"ls -p {path}", image],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=True,
    ).stdout
    found = []
    for line in output.splitlines():
        match = re.match(r"^/\d+/[0-7]+/\d+/\d+/([^/]*)/", line)
        if match and match.group(1) not in {"", ".", ".."}:
            found.append(match.group(1))
    return found

root = names("/")
if root != ["lost+found"] or names("/lost+found"):
    raise SystemExit(
        "Android data image is not pristine; release packaging refuses inherited user state"
    )
PY

echo "Verified pristine Android data image: $image"
