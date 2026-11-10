#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Check source-location privacy using the stock-menu compiler flags."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class StockMenuBuildPrivacyTests(unittest.TestCase):
    def test_project_and_external_sdk_locations_are_remapped(self):
        script = (ROOT / "scripts/build-stock-menu.sh").read_text()
        assignment = next(line for line in script.splitlines()
                          if line.startswith("prefix_flags="))
        with tempfile.TemporaryDirectory() as directory:
            temporary = Path(directory)
            work = temporary / "project/build/session"
            sdk = temporary / "cached-sdk/sysroot"
            work.mkdir(parents=True)
            sdk.mkdir(parents=True)
            header = sdk / "sdk.h"
            header.write_text('const char *header_filename = __FILE__;\n')
            source = work / "fixture.c"
            source.write_text(f'#include "{header}"\nconst char *source_filename = __FILE__;\n')
            environment = dict(os.environ, workspace_root=str(temporary / "project"),
                               work_root=str(work), SDKTARGETSYSROOT=str(sdk))
            flags = subprocess.check_output(
                ["bash", "-eu", "-c", assignment + '\nprintf "%s" "$prefix_flags"'],
                env=environment, text=True,
            )
            output = work / "fixture.o"
            subprocess.run(["cc", "-g", *shlex.split(flags), "-c", str(source),
                            "-o", str(output)], cwd=work, check=True, capture_output=True)
            compiled = output.read_bytes()
            self.assertNotIn(directory.encode(), compiled)
            self.assertIn(b"/usr/src/remarkable-android-sdk/sdk.h", compiled)
            self.assertIn(b"/usr/src/remarkable-android-stock-menu/fixture.c", compiled)


if __name__ == "__main__":
    unittest.main()
