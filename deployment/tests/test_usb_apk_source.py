# SPDX-License-Identifier: GPL-3.0-or-later
"""Build integration checks; Android OpenHelperTest covers intent behavior."""
import ast
from pathlib import Path
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCH_NAME = "download-provider-usb-apk-source.patch"


class UsbApkSourceTest(unittest.TestCase):
    def test_release_audit_registers_only_the_new_tracked_patch_files(self):
        verifier = (ROOT / "scripts/verify-build.sh").read_text()
        for project, expected in (
            ("packages/providers/DownloadProvider",
             [" M src/com/android/providers/downloads/OpenHelper.java"]),
            ("system/core",
             [" M init/property_service.cpp", " M libcutils/ashmem-dev.cpp",
              " M libcutils/ashmem_test.cpp", " M rootdir/init.rc"]),
        ):
            with self.subTest(project=project):
                branch = verifier.split(f'    elif path == "{project}":\n', 1)[1]
                branch = branch.split("\n    elif ", 1)[0]
                statements = ast.parse(textwrap.dedent(branch)).body
                self.assertEqual(len(statements), 1)
                self.assertIsInstance(statements[0], ast.Assign)
                self.assertEqual(ast.literal_eval(statements[0].value), expected)
        self.assertIn("if dirty != allowed:", verifier)
        self.assertIn('scripts/apply-local-android-patches.sh" --check', verifier)

    def test_regression_notes_are_registered_for_publication(self):
        verifier = (ROOT / "scripts/verify-public-source.sh").read_text()
        for name in ("FILES_APK_INSTALL", "WEBVIEW"):
            self.assertIn(f"docs/{name}.md\n", verifier)

    def test_patch_registered_for_both_products(self):
        script = (ROOT / "scripts/apply-local-android-patches.sh").read_text()
        self.assertIn(
            "packages/providers/DownloadProvider|" + PATCH_NAME
            + "|src/com/android/providers/downloads/OpenHelper.java "
            "ui/tests/Android.bp ui/tests/AndroidManifest.xml "
            "ui/tests/src/com/android/providers/downloads/OpenHelperTest.java", script)

    def test_only_own_uid_is_excluded(self):
        patch = (ROOT / "android/patches/android-13.0.0_r82" / PATCH_NAME).read_text()
        implementation = patch.split("diff --git a/ui/tests/")[0]
        self.assertIn("+                    if (ownerUid > 0 && ownerUid != Process.myUid()) {",
                      implementation)
        self.assertNotIn("EXTRA_NOT_UNKNOWN_SOURCE", implementation)
        self.assertNotIn("checkPermission(", implementation)
        self.assertNotIn("getPackageName(", implementation)

    def test_native_android_regressions_cover_source_and_intent_contract(self):
        patch = (ROOT / "android/patches/android-13.0.0_r82" / PATCH_NAME).read_text()
        for name in (
            "testUsbImportDoesNotAttributeInstallToSharedMediaUid",
            "testOtherOwnerUidIsPreservedForInstallerPermissionChecks",
            "testUnownedImportRemainsUnknown", "testRemovedOwnerRemainsUnknown",
            "testRootOwnedImportRemainsUnknown", "testNonApkDoesNotCarryInstallMetadata",
        ):
            self.assertIn("public void " + name + "(", patch)
        self.assertIn("assertFalse(intent.hasExtra(Intent.EXTRA_NOT_UNKNOWN_SOURCE))", patch)
        self.assertIn("assertEquals(ORIGIN, intent.getParcelableExtra", patch)
        self.assertIn("assertEquals(REFERRER, intent.getParcelableExtra", patch)

    def test_downloads_ui_is_exported_and_overlaid(self):
        export = (ROOT / "scripts/export-android-artifacts.sh").read_text()
        overlay = (ROOT / "scripts/build-android-overlay.sh").read_text()
        relative = "system/priv-app/DownloadProviderUi/DownloadProviderUi.apk"
        self.assertIn(f"copy_required {relative}", export)
        self.assertIn(f'copy_required "$android_output/{relative}"', overlay)
        self.assertIn(f"{relative} 0644", overlay)


if __name__ == "__main__":
    unittest.main()
