# SPDX-License-Identifier: GPL-3.0-or-later
"""Keep the WebView memfd fix in both full builds and focused overlays.

Behavioral coverage is AshmemTest.MemfdSizeSeals in the carried AOSP patch;
that native test is also run against the actual tablet library before/after
hot-patching. These checks protect the build integration, not device behavior.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCH = "system-core-ashmem-size-seals.patch"


class WebViewSharedMemoryTest(unittest.TestCase):
    def test_patch_registered_in_shared_android_pipeline(self):
        script = (ROOT / "scripts/apply-local-android-patches.sh").read_text()
        self.assertIn(f"system/core|{PATCH}|libcutils/ashmem-dev.cpp libcutils/ashmem_test.cpp", script)
        build = (ROOT / "scripts/build-android.sh").read_text()
        self.assertLess(build.index('scripts/apply-local-android-patches.sh'),
                        build.index('m -j"$jobs"'))

    def test_backport_seals_size_and_fails_closed(self):
        patch = (ROOT / "android/patches/android-13.0.0_r82" / PATCH).read_text()
        implementation = patch.split("diff --git a/libcutils/ashmem_test.cpp")[0]
        self.assertIn("fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == -1", implementation)
        self.assertIn("+        return -1;", implementation)
        self.assertNotIn("F_SEAL_WRITE", implementation)
        self.assertNotIn("F_SEAL_SEAL", implementation)

    def test_native_regression_covers_both_resize_directions_and_protection(self):
        patch = (ROOT / "android/patches/android-13.0.0_r82" / PATCH).read_text()
        for assertion in ("TEST(AshmemTest, MemfdSizeSeals)",
                          "ftruncate(fd, size * 2)", "ftruncate(duplicate, size / 2)",
                          "ashmem_set_prot_region(fd, PROT_READ)",
                          "TestProtDenied(fd, size, PROT_READ | PROT_WRITE)"):
            self.assertIn(assertion, patch)

    def test_export_and_development_overlay_include_library(self):
        export = (ROOT / "scripts/export-android-artifacts.sh").read_text()
        overlay = (ROOT / "scripts/build-android-overlay.sh").read_text()
        self.assertIn("copy_required system/lib64/libcutils.so 0644", export)
        self.assertIn('copy_required "$android_output/system/lib64/libcutils.so"', overlay)
        self.assertIn("system/lib64/libcutils.so 0644", overlay)


if __name__ == "__main__":
    unittest.main()
