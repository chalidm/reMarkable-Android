# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Java policy, not a Python reimplementation of it."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "android/vendor/remarkable/ferrari/provision"
SOURCE = APP / "src/com/remarkable/eink/provision"
ANDROID = "{http://schemas.android.com/apk/res/android}"


class ResidentTrimTests(unittest.TestCase):
    def test_package_visibility_is_narrow_and_covers_the_trim(self):
        manifest = ET.parse(APP / "AndroidManifest.xml").getroot()
        self.assertEqual({item.get(ANDROID + "name") for item in manifest.findall("queries/package")},
                         {"com.android.nfc", "com.android.printspooler"})
        self.assertNotIn("android.permission.QUERY_ALL_PACKAGES",
                         {item.get(ANDROID + "name") for item in manifest.findall("uses-permission")})

    def test_observes_before_and_after_write_and_ignores_old_completed_counter(self):
        text = (SOURCE / "EinkUiDefaults.java").read_text()
        body = text[text.index("private static void applyNextResidentPackageTrim"):]
        self.assertNotIn("getInt(resolver, RESIDENT_TRIM_SETTING", body)
        self.assertGreaterEqual(body.count("readResidentStates(packages)"), 2)
        self.assertIn("previousBoot != bootCount", body)
        self.assertIn("ResidentTrimPolicy.completed(states)", body)

    def test_boot_gate_releases_only_deferred_provisioner_once(self):
        text = (ROOT / "packaging/rootfs/usr/lib/remarkable-android/ack-android-ui").read_text()
        self.assertIn('"$provision_delivery_attempted" == 0', text)
        self.assertIn('provision_delivery_attempted=1', text)
        self.assertIn('"$provision_boot" != "$boot_count"', text)
        self.assertIn('"$provision_boot" == "$boot_count"', text)
        self.assertIn('/system/bin/toybox timeout -k 2 15', text)
        self.assertIn('--user 0 -n com.remarkable.eink.provision/.BootCompletedReceiver', text)
        self.assertNotIn('device_config put', text)

    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "Java compiler required")
    def test_actual_java_policy(self):
        with tempfile.TemporaryDirectory() as tmp:
            harness = Path(tmp) / "ResidentTrimHarness.java"
            harness.write_text('''package com.remarkable.eink.provision;
import static com.remarkable.eink.provision.ResidentTrimPolicy.*;
public final class ResidentTrimHarness {
  static void check(boolean ok) { if (!ok) throw new AssertionError(); }
  public static void main(String[] args) {
    check(classify(false, 0) == State.ABSENT);
    check(classify(true, 0) == State.PENDING);
    check(classify(true, 1) == State.USER_ENABLED);
    for (int setting : new int[]{2,3,4}) check(classify(true, setting) == State.DISABLED);
    check(classify(true, -1) == State.UNKNOWN);
    State[] staleCounterTwo = {State.ABSENT, classify(true, 0)};
    check(next(staleCounterTwo) == 1 && completed(staleCounterTwo) == 1);
    check(next(new State[]{State.PENDING, State.PENDING}) == 0);
    check(completed(new State[]{State.PENDING, State.UNKNOWN}) == 0);
    State[] user = {State.ABSENT, State.USER_ENABLED};
    check(next(user) == -1 && completed(user) == 2);
    State[] fixed = {State.ABSENT, State.DISABLED};
    check(next(fixed) == -1 && completed(fixed) == 2);
  }
}''')
            subprocess.run(["javac", "-d", tmp, str(SOURCE / "ResidentTrimPolicy.java"), str(harness)],
                           check=True, capture_output=True)
            subprocess.run(["java", "-cp", tmp, "com.remarkable.eink.provision.ResidentTrimHarness"],
                           check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
