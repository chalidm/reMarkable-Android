#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Exercise the external module's real flags without building a kernel."""

from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class KernelBuildPrivacyTests(unittest.TestCase):
    def test_external_module_maps_macro_and_debug_source_paths(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "rm_sync_fence.c"
            source.write_text('const char *source_filename = __FILE__;\n')
            flags = subprocess.check_output(
                ["make", "--no-print-directory", "-f",
                 str(ROOT / "kernel/modules/rm_sync_fence/Makefile"),
                 "-f", "-", f"src={directory}"],
                input="$(info $(ccflags-y))\nall: ; @:\n", text=True,
            )
            output = Path(directory) / "fixture.o"
            subprocess.run(
                ["cc", "-g", *shlex.split(flags), "-c", str(source),
                 "-o", str(output)], check=True, capture_output=True,
            )
            compiled = output.read_bytes()
            self.assertNotIn(directory.encode(), compiled)
            self.assertIn(
                b"/usr/src/remarkable-android/kernel/modules/rm_sync_fence/rm_sync_fence.c",
                compiled,
            )


if __name__ == "__main__":
    unittest.main()
