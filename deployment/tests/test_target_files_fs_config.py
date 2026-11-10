#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Exercise the authored target-files macro with relative output paths."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / "android/patches/android-13.0.0_r82/build-make-target-files-container-ramdisk.patch"


class TargetFilesFsConfigTests(unittest.TestCase):
    def run_macro(self, *, missing=False, tool_failure=False):
        macro = next(line[1:] for line in PATCH.read_text().splitlines()
                     if line.startswith('+test -d "$(1)"'))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tool = root / "out/host/bin/fs_config"
            tool.parent.mkdir(parents=True)
            tool.write_text('''#!/bin/sh
set -eu
test "${FS_CONFIG_FAIL:-0}" != 1 || exit 23
while test "$#" -gt 0; do
    case "$1" in
        -D) test -d "$2" || exit 31; shift 2 ;;
        -S) test -f "$2" || exit 32; shift 2 ;;
        *) shift ;;
    esac
done
cat
''')
            tool.chmod(0o755)
            (root / "out/product/system").mkdir(parents=True)
            (root / "out/product/file_contexts.bin").write_bytes(b"fixture")
            inputs = root / "out/target-files/SYSTEM"
            if not missing:
                (inputs / "etc").mkdir(parents=True)
                (inputs / "etc/fixture.conf").write_text("fixture\n")
            makefile = root / "Makefile"
            makefile.write_text(
                "SHELL := /bin/bash\nHOST_OUT_EXECUTABLES := out/host/bin\n"
                "TARGET_OUT := out/product/system\nSELINUX_FC := out/product/file_contexts.bin\n"
                "define fs_config\n" + macro + "\nendef\nall:\n"
                "\t@$(call fs_config,out/target-files/SYSTEM,system/)\n"
            )
            return subprocess.run(
                ["make", "--no-print-directory"], cwd=root, text=True, capture_output=True,
                env=dict(os.environ, FS_CONFIG_FAIL="1" if tool_failure else "0"),
            )

    def test_relative_tool_and_metadata_paths_are_resolved_from_build_root(self):
        result = self.run_macro()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(),
                         ["system/", "system/etc/", "system/etc/fixture.conf"])

    def test_missing_input_directory_fails_closed(self):
        self.assertNotEqual(self.run_macro(missing=True).returncode, 0)

    def test_fs_config_tool_failure_is_not_hidden(self):
        self.assertNotEqual(self.run_macro(tool_failure=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
