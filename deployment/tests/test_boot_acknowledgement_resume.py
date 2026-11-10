# SPDX-License-Identifier: GPL-3.0-or-later
"""A resume from hibernation must not count as a failed Android boot.

Vendor U-Boot increments the selected root's failure counter on every power-on,
a resume from hibernation included, and falls back to the other root once the
counter reaches three. Stock clears it again in a sleep hook that the Android
slot masks with the other stock boot writers, so the port restores the
acknowledgement itself, but only for a boot ack-android-boot acknowledged.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
PACKAGING = ROOT / "packaging/rootfs"
HELPER = PACKAGING / "usr/lib/remarkable-android/restore-boot-acknowledgement"
ACK = PACKAGING / "usr/lib/remarkable-android/ack-android-boot"
SLEEP_HOOK = PACKAGING / "usr/lib/systemd/system-sleep/remarkable-android"
BOOT_ID = "0d6c1a8e-5b8f-4b44-9a5e-3f0f2f1d7c11"


class RestoreAfterResume(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="rm-boot-ack-")
        self.addCleanup(self.directory.cleanup)
        root = Path(self.directory.name)
        lpgpr = root / "lpgpr"
        lpgpr.mkdir()
        self.root_part = lpgpr / "root_part"
        self.counters = {slot: lpgpr / f"root{slot}_errcnt" for slot in "ab"}
        self.boot_id = root / "boot_id"
        self.boot_id.write_text(BOOT_ID + "\n")
        self.marker = root / "acknowledged-boot"
        self.config = root / "device.env"
        self.config.write_text(textwrap.dedent(f"""\
            RM_MMC_DEVICE='/dev/mmcblk0'
            RM_ROOT_STATE_SYSFS='{self.root_part}'
            RM_STOCK_SLOT='a'
            RM_ANDROID_SLOT='b'
            """))
        self.selector = root / "selected"
        self.slotctl = root / "rm-slotctl"
        self.slotctl.write_text(textwrap.dedent(f"""\
            #!/bin/sh
            [ "$1" = status ] || exit 64
            [ -r '{self.selector}' ] || exit 1
            printf 'device=/dev/mmcblk0\\nselected_slot=%s\\n' "$(cat '{self.selector}')"
            """))
        self.slotctl.chmod(0o755)
        # One hibernation since this boot was acknowledged: U-Boot made it 1.
        self.set_state(running="b", selected="b", counts={"a": 0, "b": 1})
        self.acknowledge(f"slot=b boot_id={BOOT_ID}")

    def set_state(self, running, selected, counts):
        self.root_part.write_text(running + "\n")
        if selected is None:
            self.selector.unlink(missing_ok=True)
        else:
            self.selector.write_text(selected)
        for slot, count in counts.items():
            self.counters[slot].write_text(f"{count}\n")

    def acknowledge(self, record):
        if record is None:
            self.marker.unlink(missing_ok=True)
        else:
            self.marker.write_text(record + "\n")

    def run_helper(self):
        environment = dict(os.environ,
                           RM_ANDROID_DEVICE_ENV=str(self.config),
                           RM_ANDROID_BOOT_ACK_MARKER=str(self.marker),
                           RM_ANDROID_BOOT_ID_FILE=str(self.boot_id),
                           RM_ANDROID_SLOTCTL=str(self.slotctl))
        done = subprocess.run(["bash", str(HELPER)], env=environment,
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done

    def count(self, slot):
        return self.counters[slot].read_text().strip()

    def test_resume_of_an_acknowledged_boot_clears_the_count_it_caused(self):
        done = self.run_helper()
        self.assertEqual(self.count("b"), "0")
        self.assertEqual(self.count("a"), "0")
        self.assertIn("1 -> 0", done.stdout)

    def test_counter_at_the_fallback_threshold_is_restored_too(self):
        # Three resumes from builds without this hook: the next one would fall back.
        self.set_state(running="b", selected="b", counts={"a": 0, "b": 3})
        self.run_helper()
        self.assertEqual(self.count("b"), "0")

    def test_unacknowledged_boot_keeps_failing_closed(self):
        self.acknowledge(None)
        done = self.run_helper()
        self.assertEqual(self.count("b"), "1")
        self.assertIn("never acknowledged", done.stdout)

    def test_acknowledgement_of_an_earlier_boot_does_not_count(self):
        self.acknowledge("slot=b boot_id=11111111-2222-3333-4444-555555555555")
        self.run_helper()
        self.assertEqual(self.count("b"), "1")

    def test_acknowledgement_of_the_other_slot_does_not_count(self):
        self.acknowledge(f"slot=a boot_id={BOOT_ID}")
        self.run_helper()
        self.assertEqual(self.count("b"), "1")

    def test_a_fallback_u_boot_already_chose_is_never_undone(self):
        # U-Boot found three attempts, selected stock and resumed the old image there.
        self.set_state(running="a", selected="a", counts={"a": 1, "b": 3})
        self.run_helper()
        self.assertEqual((self.count("a"), self.count("b")), ("1", "3"))

    def test_a_resume_into_another_root_is_left_alone(self):
        self.set_state(running="a", selected="b", counts={"a": 1, "b": 1})
        self.run_helper()
        self.assertEqual((self.count("a"), self.count("b")), ("1", "1"))

    def test_android_must_still_be_the_selected_boot_target(self):
        self.set_state(running="b", selected="a", counts={"a": 0, "b": 1})
        self.run_helper()
        self.assertEqual(self.count("b"), "1")

    def test_an_unreadable_selector_leaves_the_counter(self):
        self.set_state(running="b", selected=None, counts={"a": 0, "b": 1})
        self.run_helper()
        self.assertEqual(self.count("b"), "1")

    def test_a_clear_counter_is_not_rewritten(self):
        self.set_state(running="b", selected="b", counts={"a": 0, "b": 0})
        os.utime(self.counters["b"], (1_000_000_000, 1_000_000_000))
        self.run_helper()
        self.assertEqual(self.counters["b"].stat().st_mtime, 1_000_000_000)

    def test_missing_device_configuration_is_not_an_error(self):
        self.config.unlink()
        self.run_helper()
        self.assertEqual(self.count("b"), "1")


class AcknowledgementRecord(unittest.TestCase):
    def setUp(self):
        self.ack = ACK.read_text()
        self.helper = HELPER.read_text()
        self.hook = SLEEP_HOOK.read_text()

    def test_ack_records_its_boot_only_after_clearing_the_counter(self):
        read_back = self.ack.index("Android failure-counter read-back failed")
        record = self.ack.index("record_boot_acknowledgement() {")
        self.assertLess(read_back, record)
        self.assertIn("printf 'slot=%s boot_id=%s\\n' \"$RM_ANDROID_SLOT\"", self.ack)
        self.assertIn("/proc/sys/kernel/random/boot_id", self.ack)

    def test_a_failed_record_never_fails_the_acknowledgement(self):
        # ack-android-boot carries FailureAction=reboot; the record is best effort.
        self.assertRegex(self.ack, r"\nrecord_boot_acknowledgement \|\|\n")

    def test_ack_and_helper_agree_on_the_record_location_and_format(self):
        directory = re.search(r"local directory=(\S+)", self.ack).group(1)
        self.assertIn(f'"$directory/acknowledged-boot"', self.ack)
        self.assertIn(f"{directory}/acknowledged-boot", self.helper)
        self.assertIn('"slot=$RM_ANDROID_SLOT boot_id=$boot_id"', self.helper)

    def test_resume_hook_restores_before_any_session_specific_exit(self):
        post = self.hook[self.hook.index("    post)"):]
        restore = post.index("/usr/lib/remarkable-android/restore-boot-acknowledgement || true")
        self.assertLess(restore, post.index('[ "$session_state" = android ] || exit 0'))

    def test_helper_writes_nothing_but_the_android_counter(self):
        for forbidden in ("--execute", "boot_flow", "swu_status", " select "):
            self.assertNotIn(forbidden, self.helper)
        # Redirections to a file: only the Android counter (and /dev/null).
        targets = set(re.findall(r'(?<![<>-])>\s*("[^"]*"|/\S+)', self.helper))
        self.assertEqual(targets - {"/dev/null"}, {'"$error_path"'})

    def test_helper_is_executable(self):
        self.assertTrue(os.access(HELPER, os.X_OK))


if __name__ == "__main__":
    unittest.main()
