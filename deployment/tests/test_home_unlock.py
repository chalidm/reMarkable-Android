# SPDX-License-Identifier: GPL-3.0-or-later
"""Boot ordering/security contracts shared by Ferrari and Chiappa."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
UNITS = ROOT / "packaging/rootfs/usr/lib/systemd/system"
GATE = "rm-android-home-unlock.service"
OWNERS = ("rm-android-startup-gate", "rm-android-displayd", "rm-android-sleepd",
          "rm-androidd", "rm-inkd", "rm-android-container", "rm-android-sessiond")


def values(text, key):
    return [v for line in text.splitlines() if line.startswith(key + "=")
            for v in line.split("=", 1)[1].split()]


class HomeUnlockTests(unittest.TestCase):
    def test_every_panel_input_owner_is_fail_closed(self):
        for owner in OWNERS:
            text = (UNITS / (owner + ".service")).read_text()
            self.assertIn(GATE, values(text, "Requires"), owner)
            self.assertIn(GATE, values(text, "After"), owner)

    def test_unlock_can_run_before_home_and_basic(self):
        for name in (GATE, "rm-android-unlock-ui.service"):
            text = (UNITS / name).read_text()
            self.assertEqual(values(text, "DefaultDependencies"), ["no"])
            self.assertNotIn("home.mount", values(text, "After"))
            self.assertNotIn("basic.target", values(text, "Before"))
            self.assertFalse(values(text, "RequiresMountsFor"))
            self.assertNotIn("yes", values(text, "ProtectHome"))
        gate = (UNITS / GATE).read_text()
        self.assertIn("infinity", values(gate, "TimeoutStartSec"))
        self.assertIn("yes", values(gate, "RemainAfterExit"))
        self.assertIn("home.mount", values(gate, "Wants"))
        self.assertIn("homecryptor.service", values(gate, "Wants"))

    def test_real_stock_pad_not_credential_reimplementation(self):
        ui = (UNITS / "rm-android-unlock-ui.service").read_text()
        self.assertEqual(values(ui, "ExecStart"), ["/usr/bin/xochitl", "--system"])
        self.assertEqual(values(ui, "Restart"), ["no"])
        self.assertEqual(values(ui, "StandardOutput"), ["null"])
        self.assertEqual(values(ui, "StandardError"), ["null"])
        self.assertEqual(values(ui, "PartOf"), [GATE])
        self.assertIn("LD_PRELOAD", values(ui, "UnsetEnvironment"))
        self.assertFalse(values(ui, "WantedBy"))
        source = (ROOT / "host/src/home_unlock.cpp").read_text()
        self.assertIn('"--no-ask-password"', source)
        self.assertNotIn("system(", source)
        for forbidden in ("pincode-rs", "keyctl", "dmsetup", "fw_setenv", "rm-slotctl", "xochitl.conf"):
            self.assertNotIn(forbidden, source)

    def test_waiter_does_not_conflict_with_queued_android(self):
        # A Conflicts edge would cancel queued Android start jobs, not just stop
        # a running owner. Exclusivity comes from gate ordering and stop proof.
        ui = (UNITS / "rm-android-unlock-ui.service").read_text()
        self.assertEqual(values(ui, "Conflicts"), ["shutdown.target"])
        self.assertNotIn(GATE, values(ui, "After"))

    def test_native_policy(self):
        with tempfile.TemporaryDirectory(prefix="rm-unlock-test-") as directory:
            binary = str(Path(directory) / "policy-test")
            subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "host/include"),
                            str(ROOT / "host/tests/home_unlock_tests.cpp"), "-o", binary],
                           check=True, capture_output=True)
            result = subprocess.run([binary], check=True, capture_output=True, text=True)
            self.assertIn("Passed 30 home-unlock checks", result.stdout)

    def test_packaging_and_live_overlay_cannot_omit_gate(self):
        builder = (ROOT / "scripts/build-host-payload.sh").read_text()
        self.assertIn('"$target_stage/usr/sbin/rm-android-home-unlock"', builder)
        for name in ("verify-build.sh", "verify-chiappa-build.sh"):
            verifier = (ROOT / "scripts" / name).read_text()
            for unit in ("rm-android-home-unlock", "rm-android-unlock-ui", *OWNERS):
                self.assertIn(unit, verifier)
        deploy = (ROOT / "scripts/deploy-overlay.sh").read_text()
        self.assertIn("test -x /usr/sbin/rm-android-home-unlock", deploy)
        self.assertIn("--property=LoadState --value", deploy)
        self.assertLess(deploy.index("UNLOCK_PREFLIGHT"), deploy.index('channel="'))

    def test_stock_sync_cannot_cancel_starting_android_feedback(self):
        # Conditions are evaluated after conflict jobs. rm-sync's BindsTo on
        # Xochitl must not enqueue it at boot or the display start is cancelled.
        builder = (ROOT / "scripts/build-android-host-image.sh").read_text()
        for prefix in ("etc", "usr/lib"):
            self.assertIn(f'{prefix}/systemd/system/multi-user.target.wants/rm-sync.service"', builder)
        self.assertIn("-o -name 'rm-sync.service'", builder)
        self.assertNotIn('ln -s /dev/null "$mountpoint/etc/systemd/system/rm-sync.service"', builder)
        gate = (UNITS / "rm-android-startup-gate.service").read_text()
        self.assertIn("rm-android-displayd.service", values(gate, "Before"))
        display = (UNITS / "rm-android-displayd.service").read_text()
        self.assertIn("--startup-image /usr/share/remarkable-android/android-starting.jpg", display)
        self.assertIn("--startup-gate-active /run/remarkable-android/startup-gate-active", display)

    def test_image_builder_removes_only_sync_boot_links(self):
        builder = (ROOT / "scripts/build-android-host-image.sh").read_text()
        start = builder.index('# rm-sync BindsTo=')
        end = builder.index('sudo test -f', start)
        with tempfile.TemporaryDirectory(prefix="rm-unlock-sync-") as directory:
            root = Path(directory)
            unit = root / "usr/lib/systemd/system/rm-sync.service"
            unit.parent.mkdir(parents=True)
            unit.write_text("[Unit]\nBindsTo=xochitl.service\n")
            xochitl = unit.with_name("xochitl.service")
            xochitl.write_text("[Unit]\nWants=rm-sync.service\n")
            links = []
            for prefix in ("etc", "usr/lib"):
                link = root / prefix / "systemd/system/multi-user.target.wants/rm-sync.service"
                link.parent.mkdir(parents=True, exist_ok=True)
                link.symlink_to("/usr/lib/systemd/system/rm-sync.service")
                links.append(link)
            subprocess.run(["bash", "-c", 'set -eu; sudo() { "$@"; }; mountpoint="$1";\n' +
                            builder[start:end], "sync-fixture", str(root)], check=True)
            self.assertTrue(all(not link.is_symlink() for link in links))
            self.assertEqual(unit.read_text(), "[Unit]\nBindsTo=xochitl.service\n")
            self.assertEqual(xochitl.read_text(), "[Unit]\nWants=rm-sync.service\n")

    @unittest.skipUnless(shutil.which("systemd-analyze"), "systemd-analyze not installed")
    def test_systemd_early_unlock_transaction(self):
        # Use real systemd's offline dependency checker, not a hand-written cycle
        # approximation. Only Exec paths are stubbed; no services are started.
        with tempfile.TemporaryDirectory(prefix="rm-unlock-units-") as directory:
            base = Path(directory)
            for name in (GATE, "rm-android-unlock-ui.service", *(o + ".service" for o in OWNERS)):
                text = (UNITS / name).read_text()
                text = re.sub(r"(?m)^Exec\w+=.*$", "ExecStart=/usr/bin/true", text)
                # Multiple ExecStart entries are invalid for simple services.
                seen = False
                lines = []
                for line in text.splitlines():
                    if line.startswith("ExecStart="):
                        if seen:
                            continue
                        seen = True
                    lines.append(line)
                (base / name).write_text("\n".join(lines) + "\n")
            # Default dependencies on homecryptor deliberately model stock's
            # implicit After=basic.target. The gate must not order before basic.
            (base / "homecryptor.service").write_text(
                "[Unit]\nAfter=keystore.service\nRequires=keystore.service\n"
                "[Service]\nType=oneshot\nRemainAfterExit=yes\nExecStart=/usr/bin/true\n")
            (base / "home.mount").write_text(
                "[Unit]\nDefaultDependencies=no\nWants=xochitl-home-ready.target\n"
                "Before=xochitl-home-ready.target\n[Mount]\nWhat=/dev/mapper/home-encrypted-disk\n"
                "Where=/home\nType=ext4\nOptions=rw,nofail\n")
            (base / "xochitl-home-ready.target").write_text("[Unit]\nAfter=home.mount\n")
            # Dependencies outside this feature don't need executable tablet
            # programs, but must remain real service/socket/device unit types.
            dependencies = set()
            for path in base.glob("*.service"):
                for key in ("Wants", "Requires", "After", "Before"):
                    dependencies.update(values(path.read_text(), key))
            for name in dependencies:
                if (name.endswith(".service") and not (base / name).exists()
                        and not (Path("/usr/lib/systemd/system") / name).exists()):
                    (base / name).write_text("[Service]\nExecStart=/usr/bin/true\n")
            result = subprocess.run(["systemd-analyze", "verify", "--man=no", str(base / GATE),
                                     str(base / "rm-android-container.service"),
                                     str(base / "rm-android-unlock-ui.service")],
                                    capture_output=True, text=True)
            self.assertNotIn("ordering cycle", result.stderr.lower(), result.stderr)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
