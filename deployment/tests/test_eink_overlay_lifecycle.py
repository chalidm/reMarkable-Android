# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Keep both products' system picker independent of a shared system UID."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "android/vendor/remarkable/ferrari/einkcenter"
JAVA = APP / "src/com/remarkable/eink/center"
ANDROID = "{http://schemas.android.com/apk/res/android}"


class EinkOverlayLifecycleTest(unittest.TestCase):
    def setUp(self):
        self.manifest = ET.parse(APP / "AndroidManifest.xml").getroot()
        self.application = self.manifest.find("application")

    def test_overlay_permission_is_explicit_without_system_uid_rollback(self):
        permissions = {item.get(ANDROID + "name")
                       for item in self.manifest.findall("uses-permission")}
        self.assertIn("android.permission.SYSTEM_APPLICATION_OVERLAY", permissions)
        self.assertNotIn("android.permission.INTERNAL_SYSTEM_WINDOW", permissions)
        self.assertEqual(self.manifest.get(ANDROID + "sharedUserMaxSdkVersion"), "32")

    def test_persistent_process_restarts_the_service_without_wake_locks(self):
        self.assertEqual(self.application.get(ANDROID + "persistent"), "true")
        self.assertEqual(self.application.get(ANDROID + "name"), ".EinkCenterApplication")
        application = (JAVA / "EinkCenterApplication.java").read_text()
        self.assertIn("DisplayModeService.ensureStarted(this)", application)
        self.assertNotIn("newWakeLock", application)
        self.assertNotIn("AlarmManager", application)

    def test_recovery_entry_remains_signature_protected(self):
        receiver = self.application.find("receiver[@" + ANDROID + "name='.NavButtonReceiver']")
        self.assertEqual(receiver.get(ANDROID + "permission"), "android.permission.STATUS_BAR")
        service = self.application.find("service[@" + ANDROID + "name='.DisplayModeService']")
        self.assertEqual(service.get(ANDROID + "exported"), "false")
        receiver = (JAVA / "NavButtonReceiver.java").read_text()
        self.assertIn("requestQuickMode(context, false,", receiver)
        self.assertIn("requestQuickMode(context, true,", receiver)

    def test_boot_and_package_replacement_recover_without_duplicate_polling(self):
        receiver = self.application.find("receiver[@" + ANDROID + "name='.StartupReceiver']")
        actions = {action.get(ANDROID + "name") for action in receiver.findall("intent-filter/action")}
        self.assertIn("android.intent.action.BOOT_COMPLETED", actions)
        self.assertIn("android.intent.action.MY_PACKAGE_REPLACED", actions)
        service = (JAVA / "DisplayModeService.java").read_text()
        start = service[service.index("@Override public int onStartCommand"):]
        self.assertIn("if (!watcherStarted)", start)
        self.assertIn("return START_STICKY", start)
        self.assertLess(start.index("pollForeground();"), start.index("QuickModeOverlay.show("))
        self.assertIn("if (screenOff) return;", start)

    def test_denied_or_sleeping_overlay_cannot_request_a_clean(self):
        overlay = (JAVA / "QuickModeOverlay.java").read_text()
        show = overlay[overlay.index("private static void showOnMain"):]
        clean = show.index('requestEndpointClean("open"')
        self.assertLess(show.index("SYSTEM_APPLICATION_OVERLAY"), clean)
        self.assertLess(show.index("!power.isInteractive()"), clean)
        self.assertIn("params.setSystemApplicationOverlay(true)", show)

    def test_both_product_verifiers_check_the_compiled_apk(self):
        for name in ("verify-build.sh", "verify-chiappa-build.sh"):
            with self.subTest(script=name):
                self.assertIn('bash "$workspace_root/scripts/verify-eink-center-apk.sh"',
                              (ROOT / "scripts" / name).read_text())

    def test_apk_gate_rejects_missing_permission_or_lifecycle_attributes(self):
        version = self.manifest.get(ANDROID + "versionCode")
        badging = (f"package: name='com.remarkable.eink.center' versionCode='{version}'\n"
                   "uses-permission: name='android.permission.SYSTEM_APPLICATION_OVERLAY'\n")
        tree = ('A: http://schemas.android.com/apk/res/android:persistent(0x0101000d)=true\n'
                'A: http://schemas.android.com/apk/res/android:name(0x01010003)='
                '".EinkCenterApplication" (Raw: ".EinkCenterApplication")\n')
        with tempfile.TemporaryDirectory(prefix="rm-eink-apk-gate-") as directory:
            apk = Path(directory) / "fixture.apk"
            strings = ET.parse(APP / "res/values/refresh_help.xml").getroot()
            with zipfile.ZipFile(apk, "w") as archive:
                for layout in ("dialog_refresh_help", "item_refresh_help"):
                    archive.writestr(f"res/layout/{layout}.xml", b"fixture")
                archive.writestr("resources.arsc", "\0".join(
                    "".join(entry.itertext()).replace("\\'", "'")
                    for entry in strings).encode())
                archive.writestr("classes.dex",
                    b"E-Ink refresh help\0refresh help open\0refresh help close")
            aapt = Path(directory) / "aapt2"
            aapt.write_text('#!/bin/sh\nif [ "$2" = badging ]; then\n'
                            'printf "%s" "$RM_TEST_BADGING"\nelse\n'
                            'printf "%s" "$RM_TEST_TREE"\nfi\n')
            aapt.chmod(0o700)
            cases = (
                (badging, tree, True),
                (badging.replace(f"versionCode='{version}'", "versionCode='1'"), tree, False),
                (badging.splitlines()[0], tree, False),
                (badging, tree.replace("=true", "=false"), False),
                (badging, tree.replace("EinkCenterApplication", "OtherApplication"), False),
            )
            for dumped_badging, dumped_tree, accepted in cases:
                with self.subTest(badging=dumped_badging, tree=dumped_tree):
                    environment = dict(os.environ, RM_TEST_BADGING=dumped_badging,
                                       RM_TEST_TREE=dumped_tree)
                    result = subprocess.run(
                        ["bash", str(ROOT / "scripts/verify-eink-center-apk.sh"),
                         str(aapt), str(apk)], env=environment,
                        capture_output=True, text=True, check=False)
                    self.assertEqual(result.returncode == 0, accepted, result.stderr)
