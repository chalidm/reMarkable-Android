#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Keep Android release diagnostics independent of the builder's paths."""

import os
from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]
ENVIRONMENT = ROOT / "scripts/android-build-environment.sh"


class AndroidBuildEnvironmentTests(unittest.TestCase):
    def configure(self, output, **overrides):
        environment = {key: value for key, value in os.environ.items()
                       if key not in ("BUILD_USERNAME", "BUILD_HOSTNAME", "OUT_DIR")}
        environment.update(RM_ANDROID_OUT_DIR=output, **overrides)
        return subprocess.run(
            ["bash", "-eu", "-c", 'source "$1"; printf "%s\\n" "$OUT_DIR" "$BUILD_USERNAME" "$BUILD_HOSTNAME"',
             "test", str(ENVIRONMENT)], env=environment, text=True, capture_output=True,
        )

    def test_outputs_remain_relative_and_default_identity_is_generic(self):
        for output in ("out/ferrari", "out/chiappa"):
            with self.subTest(output=output):
                result = self.configure(output)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.splitlines(),
                                 [output, "remarkable-android", "public-build"])

    def test_unsafe_output_paths_fail_closed(self):
        for output in ("", "/tmp/build", "../out", "out/../escape", "out/./target",
                       "out//target", "out/target/", "out with spaces", "out\ntarget"):
            with self.subTest(output=output):
                result = self.configure(output)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("safe, non-traversing relative path", result.stderr)

    def test_explicit_release_identity_is_preserved(self):
        result = self.configure("out/ferrari", BUILD_USERNAME="release-team",
                                BUILD_HOSTNAME="release-builder")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(),
                         ["out/ferrari", "release-team", "release-builder"])

    def test_both_android_entry_points_use_the_same_environment(self):
        for name in ("build-android.sh", "build-android-modules.sh"):
            source = (ROOT / "scripts" / name).read_text()
            self.assertIn('source "$workspace_root/scripts/android-build-environment.sh"', source)
            self.assertNotIn('export OUT_DIR="$aosp_root/', source)


if __name__ == "__main__":
    unittest.main()
