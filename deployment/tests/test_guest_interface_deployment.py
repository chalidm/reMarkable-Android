# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression tests for the shared Paper Pro/Move interface deployment."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "packaging/rootfs/usr/lib/remarkable-android"


class InterfaceDeploymentTests(unittest.TestCase):
    def test_strict_ssh_default_and_explicit_known_host(self):
        for option, success in ((None, True), ("yes", True), ("accept-new", True),
                                ("no", False), ("off", False)):
            env = {k: v for k, v in os.environ.items() if not k.startswith("RM_ANDROID_SSH_")}
            if option is not None:
                env["RM_ANDROID_SSH_STRICT_HOST_KEY_CHECKING"] = option
            env["RM_ANDROID_SSH_KNOWN_HOSTS"] = "/a trusted/device"
            result = subprocess.run(["bash", "-ec", 'source "$1"; printf "%s\\n" "${ssh_options[@]}"',
                                     "bash", str(ROOT / "scripts/lib/android-ssh.sh")],
                                    env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode == 0, success, result.stderr)
            if success:
                self.assertIn("StrictHostKeyChecking=" + (option or "yes"), result.stdout)
                self.assertIn("UserKnownHostsFile=/a trusted/device", result.stdout)

    def test_units_stage_every_guest_provider(self):
        stage = (ROOT / "scripts/deploy-host-interfaces.sh").read_text()
        transaction = (ROOT / "scripts/guest-interface-transaction.sh").read_text()
        for name in ("rm-android-usbd", "rm-android-btd", "rm-android-usb-ffs"):
            unit = ROOT / "packaging/rootfs/usr/lib/systemd/system" / (name + ".service")
            result = subprocess.check_output(["sed", "-E",
                r"s#^ExecStart=/usr/sbin/(rm-android-(usbd|btd))([[:space:]]|$)#ExecStart=@INTERFACE_BIN@/\1\3#",
                str(unit)], text=True)
            self.assertIn("ExecStart=@INTERFACE_BIN@/rm-android-", result)
            self.assertNotIn("ExecStart=/usr/sbin", result)
            self.assertIn(name, stage)
        for name in ("check-host-app-auth", "check-guest-interfaces", "device-smoke-test",
                     "optimize-host-apps", "ack-android-ui", "host-app-auth.tsv", "remarkable-android.conf"):
            self.assertIn(name, stage)
            self.assertIn(name, transaction)
        for target, charger in (("chiappa", "max77818"), ("ferrari", "max77963")):
            self.assertIn(target, transaction)
            self.assertIn(charger, stage)
        self.assertIn('rm-android-ui-ready', stage)
        self.assertIn('rm-android-ui-ready', transaction)
        self.assertIn('"$provision_boot" == "$boot_count"', transaction)

    def test_manifest_does_not_hash_itself(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / "bundle"
            stage.mkdir()
            (stage / "one").write_text("sample")
            subprocess.run(["bash", "-ec",
                '(cd "$1"; sha256sum ./* | sed "s|  \\./|  |") > "$2/SHA256SUMS"; '
                'install -m 0644 "$2/SHA256SUMS" "$1/SHA256SUMS"; '
                'cd "$1"; sha256sum --strict -c SHA256SUMS', "bash", str(stage), tmp],
                check=True, capture_output=True)
            self.assertNotIn("SHA256SUMS", (stage / "SHA256SUMS").read_text())

    def test_rollback_guards_and_attestation(self):
        text = (ROOT / "scripts/guest-interface-transaction.sh").read_text()
        self.assertIn('$(stat -c %u:%a "$bundle") == 0:700', text)
        self.assertIn('$(readlink -f "$bundle") == "$bundle"', text)
        self.assertIn('[[ ! -e "$bundle/committed" || "$action" == restore ]]', text)
        self.assertIn('$(<"$active") == "$bundle"', text)
        self.assertIn('cmp "$bundle/$daemon" "/proc/$pid/exe"', text)
        self.assertIn('FailureAction=none', text)
        self.assertIn('--on-active=15m', text)
        self.assertIn('"$tools_target/check-guest-interfaces"', text)
        self.assertIn('"$tools_target/check-host-app-auth"', text)
        self.assertLess(text.index('verify_bundle\n'), text.index('cp -a "$tools_target"'))
        deploy = (ROOT / "scripts/deploy-overlay.sh").read_text()
        self.assertIn('source "$workspace_root/scripts/lib/android-ssh.sh"', deploy)
        self.assertLess(deploy.index('deploy-host-interfaces.sh" --stage-only'),
                        deploy.index("<<'REMOTE'"))
        self.assertIn("guest-interface-transaction.sh' commit", deploy)
        self.assertIn('optimize-host-apps', deploy)

    def test_real_uid_probes_and_owned_modes(self):
        text = (TOOLS / "check-guest-interfaces").read_text()
        for marker in ("usb-control.sock:1000", "bt-hci.sock:1002", "--user 1000:1000",
                       "--user 1002:1002", '"0:$2:660"', "device_manager", "kernel_state=$state"):
            self.assertIn(marker, text)
        self.assertNotIn("--additional-gids", text)

    def test_restore_preserves_original_and_failed_candidate_on_retry(self):
        source = (ROOT / "scripts/guest-interface-transaction.sh").read_text()
        function = re.search(r"(?ms)^restore_path\(\) \{.*?^\}", source).group(0)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "before").mkdir()
            (root / "failed").mkdir()
            (root / "before/unit").write_text("original")
            (root / "live").write_text("candidate")
            script = 'set -euo pipefail; bundle=$1\n' + function + '\nrestore_path "$bundle/live" unit\n'
            for _ in range(2):
                subprocess.run(["bash", "-ec", script, "bash", tmp], check=True)
                self.assertEqual((root / "live").read_text(), "original")
                self.assertEqual((root / "before/unit").read_text(), "original")
                self.assertEqual((root / "failed/unit").read_text(), "candidate")
            self.assertEqual(len(list((root / "failed").glob("unit.retry-*"))), 1)

    def test_restore_absent_prior_unit_does_not_leave_candidate_enabled(self):
        source = (ROOT / "scripts/guest-interface-transaction.sh").read_text()
        function = re.search(r"(?ms)^restore_path\(\) \{.*?^\}", source).group(0)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "before").mkdir()
            (root / "failed").mkdir()
            (root / "live").symlink_to("/dev/null")
            subprocess.run(["bash", "-ec", 'set -euo pipefail; bundle=$1\n' + function
                            + '\nrestore_path "$bundle/live" unit', "bash", tmp], check=True)
            self.assertFalse((root / "live").is_symlink())
            self.assertTrue((root / "failed/unit").is_symlink())

    def test_payload_freshness_reads_the_signed_inputs(self):
        source = (ROOT / "scripts/build-host-payload.sh").read_text()
        self.assertIn('"$signed_android_root/signed-target-files.zip" "$auth_root"', source)
        self.assertIn('verify-host-app-auth.py', source)
        self.assertIn('--android-output "$auth_root"', source)

    def test_optimizer_uses_guest_tools_without_granting_app_privileges(self):
        source = (TOOLS / "optimize-host-apps").read_text()
        self.assertIn('exec rm-android /system/bin/toybox timeout -k 5 180', source)
        self.assertNotIn('timeout 180 /usr/bin/runc', source)
        self.assertNotIn('pm grant', source)
        self.assertNotIn('rm -rf', source)

    def test_new_shell_scripts_parse(self):
        for path in (ROOT / "scripts/deploy-host-interfaces.sh",
                     ROOT / "scripts/guest-interface-transaction.sh",
                     TOOLS / "check-guest-interfaces", TOOLS / "optimize-host-apps"):
            subprocess.run(["bash", "-n", str(path)], check=True)


if __name__ == "__main__":
    unittest.main()
