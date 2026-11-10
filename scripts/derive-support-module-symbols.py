#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Derive approved symbols from the existing matching-ABI module build.

Only public ELF symbols are emitted. No device data, source fetch or module
rebuild. A hash inventory binds this additional allowlist to its local inputs.
"""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

# The caller selects the tablet and stock base through config/target.env and
# passes that build's module tree, output directory and Android kernel release.
module_root, out, kernel_release = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
assert re.fullmatch(r"[A-Za-z0-9._+-]+", kernel_release)
vermagic = b"vermagic=" + kernel_release.encode() + b" "
init, stack, hashes = set(), set(), {}
for path in sorted(module_root.rglob("*.ko")):
    assert path.is_file() and not path.is_symlink()
    body = path.read_bytes()
    assert body.startswith(b"\x7fELF") and vermagic in body
    hashes[str(path.relative_to(module_root))] = hashlib.sha256(body).hexdigest()
    entries = [s.split() for s in subprocess.check_output(["readelf", "-Ws", path], text=True).splitlines()]
    entries = [s for s in entries if len(s) == 8 and s[0].endswith(":") and s[3] == "FUNC"
               and re.fullmatch(r"[A-Za-z_][A-Za-z_0-9.]{0,127}", s[7]) and s[6].isdigit()]
    stack.update(s[7] for s in entries)
    entry = next((s for s in entries if s[7] == "init_module"), None)
    if entry:
        # Same section AND address: .text and .init.text both start at zero.
        # Keep named init aliases, not the ambiguous generic init_module alias.
        init.update(s[7] for s in entries if (s[1], s[6]) == (entry[1], entry[6]) and s[7] != "init_module")
assert len(init) >= 50 and len(stack) >= 1000
(out / "module-initcall-symbols.txt").write_text("\n".join(sorted(init)) + "\n")
(out / "module-stack-symbols.txt").write_text("\n".join(sorted(stack)) + "\n")
(out / "module-symbol-provenance.json").write_text(json.dumps(hashes, indent=2) + "\n")
