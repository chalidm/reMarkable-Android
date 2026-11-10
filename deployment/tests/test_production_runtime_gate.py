# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Both products must reject unsigned runtime images before publication."""
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
GATE = "verify-production-android-runtime.sh"


class ProductionRuntimeGateTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="rm-production-gate-")
        self.addCleanup(self.temporary.cleanup)
        self.root = pathlib.Path(self.temporary.name)
        for directory in ("scripts", "config", "runtime", "bin", "aosp", "signed"):
            (self.root / directory).mkdir()
        for script in (GATE, "verify-signed-android-runtime.py"):
            shutil.copy2(ROOT / "scripts" / script, self.root / "scripts" / script)
        (self.root / "config/target.env").write_text(
            'RM_DEVICE_FAMILY="$RM_TARGET"\n'
            'RM_ANDROID_VARIANT=user\nRM_ANDROID_WORKTREE=aosp\n'
            'RM_ANDROID_ARTIFACT_DIR=artifacts\nRM_ANDROID_RUNTIME_DIR=runtime\n'
        )
        (self.root / "runtime/remarkable-android-overlay.squashfs").touch()
        # Isolate marker parsing; the provenance validator remains real.
        tool = self.root / "bin/unsquashfs"
        tool.write_text('#!/bin/sh\nprintf "%s\\n" "${RM_TEST_MARKER:-}"\n')
        tool.chmod(0o755)

    def run_gate(self, family, *, marker="", development="0"):
        environment = dict(os.environ)
        environment.update(
            RM_TARGET=family, RM_TEST_MARKER=marker,
            RM_ALLOW_UNSIGNED_ANDROID_DEV=development,
            RM_ANDROID_SIGNED_ROOT=str(self.root / "signed"),
            PATH=str(self.root / "bin") + os.pathsep + os.environ["PATH"],
        )
        return subprocess.run(
            ["bash", str(self.root / "scripts" / GATE)], env=environment,
            capture_output=True, text=True, check=False,
        )

    def test_both_targets_reject_unsigned_and_malformed_markers(self):
        for family in ("ferrari", "chiappa"):
            for marker in ("", "test-keys", "production-signed-full-rootfs-extra"):
                with self.subTest(family=family, marker=marker):
                    result = self.run_gate(family, marker=marker)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("not the externally signed production image", result.stderr)

    def test_marker_alone_cannot_replace_signing_proof(self):
        for family in ("ferrari", "chiappa"):
            with self.subTest(family=family):
                result = self.run_gate(family, marker="production-signed-full-rootfs")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("cannot read checksum sidecar", result.stderr)

    def test_development_requires_explicit_opt_in_on_both_targets(self):
        for family in ("ferrari", "chiappa"):
            with self.subTest(family=family):
                result = self.run_gate(family, development="1")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("not publishable", result.stderr)

    def test_both_verifiers_invoke_the_shared_production_gate(self):
        invocation = 'bash "$workspace_root/scripts/' + GATE + '"'
        for script in ("verify-build.sh", "verify-chiappa-build.sh"):
            with self.subTest(script=script):
                self.assertIn(invocation, (ROOT / "scripts" / script).read_text())

    def test_signature_checker_accepts_redacted_metadata_without_private_paths(self):
        gate = (ROOT / "scripts" / GATE).read_text()
        suffixes = dict(re.findall(r"--(public|private)_key_suffix=(\S+)", gate))
        self.assertEqual(set(suffixes), {"public", "private"})
        certificate = "EXTERNAL_RELEASE_CERT_NOT_INCLUDED"
        private_key = "EXTERNAL_RELEASE_KEY_NOT_INCLUDED"
        self.assertTrue(certificate.endswith(suffixes["public"]))
        self.assertTrue(private_key.endswith(suffixes["private"]))
        # AOSP ReadApkCerts requires both names to have the same key stem.
        self.assertEqual(certificate[:-len(suffixes["public"])],
                         private_key[:-len(suffixes["private"])])
        self.assertIn('"$signed_android_root/signed-target-files.zip"', gate)

    def test_checked_app_versions_match_the_source_manifests(self):
        import xml.etree.ElementTree as ET
        verifier = (ROOT / "scripts/verify-build.sh").read_text()
        for app in ("provision", "marginnotes", "einkmetrics"):
            manifest = ET.parse(ROOT / "android/vendor/remarkable/ferrari" /
                                app / "AndroidManifest.xml").getroot()
            package = manifest.attrib["package"]
            version = manifest.attrib["{http://schemas.android.com/apk/res/android}versionCode"]
            self.assertIn(f"package: name='{package}' versionCode='{version}'", verifier)

    def test_home_shortcut_check_initializes_its_launcher_path(self):
        verifier = (ROOT / "scripts/verify-build.sh").read_text()
        self.assertLess(verifier.index('ink_launcher_activity="'),
                        verifier.index('"$ink_launcher_activity"'))

    def test_device_smoke_versions_match_the_shipped_apps(self):
        import xml.etree.ElementTree as ET
        smoke = (ROOT / "packaging/rootfs/usr/lib/remarkable-android/device-smoke-test").read_text()
        for app, variable in (("einkcenter", "eink_center_package"),
                              ("marginnotes", "margin_notes_package")):
            manifest = ET.parse(ROOT / "android/vendor/remarkable/ferrari" /
                                app / "AndroidManifest.xml").getroot()
            version = manifest.attrib["{http://schemas.android.com/apk/res/android}versionCode"]
            self.assertIn(f'"${variable}" \'versionCode={version}\'', smoke)

    def test_missing_ramdisk_cannot_scan_the_working_directory(self):
        patch = (ROOT / "android/patches/android-13.0.0_r82/"
                 "build-make-target-files-container-ramdisk.patch").read_text()
        command = next(line[1:] for line in patch.splitlines()
                       if line.startswith('+test -d "$(1)"'))
        tool = self.root / "bin/fs_config"
        tool.write_text('#!/bin/sh\ncat\n')
        tool.chmod(0o755)
        command = command.replace("$$", "$").replace("$(2)", "")
        command = command.replace("$(HOST_OUT_EXECUTABLES)", str(self.root / "bin"))
        command = command.replace("$(TARGET_OUT)", "unused").replace("$(SELINUX_FC)", "unused")
        sentinel = self.root / "source-checkout-must-not-be-listed"
        sentinel.touch()
        missing = subprocess.run(
            ["bash", "-c", command.replace("$(1)", str(self.root / "missing"))],
            cwd=self.root, capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(missing.returncode, 0)
        self.assertEqual(missing.stdout, "")
        staged = self.root / "ramdisk"
        staged.mkdir()
        (staged / "init").touch()
        present = subprocess.run(
            ["bash", "-c", command.replace("$(1)", str(staged))],
            cwd=self.root, capture_output=True, text=True, check=False,
        )
        self.assertEqual(present.returncode, 0, present.stderr)
        self.assertIn("init", present.stdout)
        self.assertNotIn(sentinel.name, present.stdout)


if __name__ == "__main__":
    unittest.main()
