# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the build script's actual archive resolver without building AOSP."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
PRODUCT = "redroid_arm64_only"


class AndroidTargetFilesPathTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.out = self.root / "real-aosp/out/ferrari"
        self.product = self.out / "target/product" / PRODUCT
        self.properties = {
            "SYSTEM/build.prop": f"ro.build.type=user\nro.product.name={PRODUCT}\nro.build.date.utc=123\n".encode(),
            "VENDOR/build.prop": b"ro.vendor.build.date.utc=123\n",
        }
        for name, data in self.properties.items():
            path = self.product / name.replace("SYSTEM/", "system/").replace("VENDOR/", "vendor/")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        for name in ("system.img", "vendor.img"):
            (self.product / name).write_bytes(bytes(512))
        self.archives = self.product / "obj/PACKAGING/target_files_intermediates"
        self.archives.mkdir(parents=True)

    def archive(self, name="current.zip", replacements=None):
        entries = {**self.properties, "IMAGES/system.img": bytes(512), "IMAGES/vendor.img": bytes(512)}
        entries.update(replacements or {})
        path = self.archives / name
        with zipfile.ZipFile(path, "w") as archive:
            for member, data in entries.items():
                archive.writestr(member, data)
        return path

    def resolve(self, out=None, cwd=None):
        source = (ROOT / "scripts/build-android.sh").read_text()
        # Run the production assignment, resolver and path guard verbatim.
        start = source.index("\noutput=", source.index("target-files-package otatools-package"))
        end = source.index("\nframe_client_library=", start)
        script = 'set -euo pipefail\n' + source[start:end] + '\nprintf "%s\\n" "$unsigned_target_files"\n'
        return subprocess.run(
            ["bash", "-c", script], capture_output=True, text=True, cwd=cwd,
            env={**os.environ, "OUT_DIR": str(out or self.out), "product": PRODUCT, "variant": "user"},
        )

    def test_accepts_current_archive(self):
        expected = self.archive()
        result = self.resolve()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), str(expected.resolve()))

    def test_accepts_verified_cache_through_symlink(self):
        expected = self.archive()
        link = self.root / "public-aosp"
        link.symlink_to(self.root / "real-aosp", target_is_directory=True)
        result = self.resolve(link / "out/ferrari")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), str(expected.resolve()))

    def test_accepts_relative_output_from_aosp_root(self):
        expected = self.archive()
        result = self.resolve(Path("out/ferrari"), cwd=self.root / "real-aosp")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), str(expected.resolve()))

    def test_rejects_symlinked_archive(self):
        original = self.archive()
        outside = self.root / "outside.zip"
        original.rename(outside)
        original.symlink_to(outside)
        result = self.resolve()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("found 0", result.stderr)

    def test_rejects_stale_build_properties(self):
        self.archive(replacements={"VENDOR/build.prop": b"ro.vendor.build.date.utc=122\n"})
        result = self.resolve()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("found 0", result.stderr)

    def test_rejects_wrong_image_geometry(self):
        self.archive(replacements={"IMAGES/system.img": bytes(1024)})
        result = self.resolve()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("found 0", result.stderr)

    def test_rejects_ambiguous_current_archives(self):
        self.archive("first.zip")
        self.archive("second.zip")
        result = self.resolve()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("found 2", result.stderr)


if __name__ == "__main__":
    unittest.main()
