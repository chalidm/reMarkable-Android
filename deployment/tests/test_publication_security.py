#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Publication and developer-tool security checks; never contacts a tablet."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shlex
import stat
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("public_secrets", ROOT / "scripts/verify-public-secrets.py")
scanner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(scanner)


class PublicationScannerTests(unittest.TestCase):
    def test_ci_fetches_full_history_without_persisting_credentials(self):
        workflow = (ROOT / ".github/workflows/source.yml").read_text()
        checkout = workflow.split("- uses: actions/checkout@", 1)[1].split("- name:", 1)[0]
        self.assertRegex(checkout, r"(?m)^\s+fetch-depth: 0(?:\s|$)")
        self.assertRegex(checkout, r"(?m)^\s+persist-credentials: false\s*$")

    def test_history_scan_refuses_shallow_clone_then_detects_deleted_secret(self):
        with tempfile.TemporaryDirectory() as directory:
            origin = Path(directory) / "origin"
            clone = Path(directory) / "shallow"
            origin.mkdir()
            def git(root, *args):
                return subprocess.run(
                    ["git", "-C", str(root), "-c", "user.name=Test",
                     "-c", "user.email=test@example.invalid", *args],
                    check=True, capture_output=True)
            git(origin, "init", "-b", "main")
            secret = "ghp_" + "Y" * 36
            (origin / "notes.txt").write_text(secret)
            git(origin, "add", "notes.txt")
            git(origin, "commit", "-m", "historical fixture")
            (origin / "notes.txt").write_text("clean tip")
            git(origin, "add", "notes.txt")
            git(origin, "commit", "-m", "clean fixture")
            git(origin, "clone", "--depth", "1", origin.as_uri(), str(clone))
            report = io.StringIO()
            with contextlib.redirect_stdout(report):
                self.assertEqual(scanner.verify(clone), 0)
                self.assertEqual(scanner.verify(clone, history=True), 1)
            self.assertIn("history scan requires a full clone", report.getvalue())
            self.assertNotIn(secret, report.getvalue())
            git(clone, "fetch", "--unshallow")
            report = io.StringIO()
            with contextlib.redirect_stdout(report):
                self.assertEqual(scanner.verify(clone, history=True), 1)
            self.assertIn("provider access token", report.getvalue())
            self.assertNotIn(secret, report.getvalue())

    def test_production_buffer_property_excludes_lab_app(self):
        for relative in ("android/vendor/remarkable/ferrari/ferrari.mk",
                         "scripts/build-android-overlay.sh", "scripts/verify-build.sh"):
            source = (ROOT / relative).read_text()
            properties = [line for line in source.splitlines()
                          if "ro.remarkable.hwui_double_buffer_apps=" in line]
            self.assertTrue(properties, relative)
            self.assertTrue(all("com.remarkable.launchlab" not in line for line in properties), relative)

    def test_community_reports_keep_private_security_route(self):
        config = (ROOT / ".github/ISSUE_TEMPLATE/config.yml").read_text()
        self.assertIn("blank_issues_enabled: true", config)
        self.assertIn("/security/advisories/new", config)
        for name in ("bug_report.md", "feedback.md"):
            template = (ROOT / ".github/ISSUE_TEMPLATE" / name).read_text()
            self.assertTrue(template.startswith("---\nname: "))
            self.assertIn("\nabout: ", template)
            self.assertIn("SECURITY.md", template)
            self.assertIn("passwords", template)
            self.assertIn("recovery backups", template)

    def test_image_privacy_metadata_is_blocked(self):
        for marker in (b"Exif\0\0", b"http://ns.adobe.com/xap/1.0/\0"):
            self.assertIn("JPEG contains EXIF/XMP tracking metadata",
                          scanner.findings("art.jpg", b"\xff\xd8" + marker))

    def test_key_bodies_are_blocked_but_marker_checks_and_public_certificates_are_allowed(self):
        for kind in ("", "OPENSSH ", "RSA ", "EC ", "ENCRYPTED "):
            header = "-----BEGIN " + kind + "PRIVATE KEY-----"
            self.assertFalse(scanner.findings("source.py", header.encode()))
            self.assertIn("private key material", scanner.findings(
                "innocent.txt", (header + "\n" + "A" * 64 + "\n").encode()))
        self.assertFalse(scanner.findings(
            "public.crt", ("-----BEGIN CERTIFICATE-----\n" + "A" * 64).encode()))

    def test_private_paths_and_embedded_credentials_are_blocked(self):
        for name in (".env", "nested/.env.local", ".ssh/config", "id_ed25519", "local.key"):
            self.assertIn("private configuration/key path", scanner.findings(name, b"content"))
        self.assertFalse(scanner.findings(".env.example", b"KEY=REPLACE_WITH_VALUE"))
        self.assertTrue(scanner.findings("file.txt", ("ghp_" + "Z" * 36).encode()))
        self.assertTrue(scanner.findings("file.txt", ("https://" + "user:canary@host.test").encode()))
        self.assertTrue(scanner.findings("file.txt", ("DeveloperPassword=" + "canaryValue12").encode()))

    def test_production_signing_sidecar_is_blocked_under_an_arbitrary_name(self):
        data = json.dumps({name: {} for name in scanner.SIGNING_FIELDS}).encode()
        self.assertIn("production Android signing configuration", scanner.findings("notes.json", data))
        example = (ROOT / "config/android-signing.example.json").read_bytes()
        self.assertFalse(scanner.findings("config/android-signing.example.json", example))

    def test_staged_and_deleted_historical_secrets_are_detected_without_echoing_values(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            def git(*args):
                return subprocess.run(["git", "-C", str(root), "-c", "user.name=Test",
                                       "-c", "user.email=test@example.invalid", *args],
                                      check=True, capture_output=True)
            git("init", "-b", "main")
            secret = "ghp_" + "Z" * 36
            path = root / "notes.txt"
            path.write_text(secret)
            git("add", "notes.txt")
            path.write_text("clean working tree contents")
            report = io.StringIO()
            with contextlib.redirect_stdout(report):
                self.assertEqual(scanner.verify(root), 1)
            self.assertNotIn(secret, report.getvalue())
            git("commit", "-m", "fixture")
            git("add", "notes.txt")
            git("commit", "-m", "replace fixture")
            report = io.StringIO()
            with contextlib.redirect_stdout(report):
                self.assertEqual(scanner.verify(root), 0)
                self.assertEqual(scanner.verify(root, history=True), 1)
            self.assertNotIn(secret, report.getvalue())


SNAPSHOT = """wall_seconds=1700000100
suspend_success=2
suspend_fail=0
psi_cpu_full_total=1
psi_io_full_total=1
psi_memory_full_total=1
"""
FAKE_SSH = '''#!/usr/bin/env python3
import json, os, sys
with open(os.environ["SSH_RECORD"], "a") as record:
    record.write(json.dumps(sys.argv[1:]) + "\\n")
args = sys.argv[1:]
if args[-2:] == ["date", "+%s"]:
    print("1700000100")
elif "say wall_seconds" in args[-1]:
    print(os.environ["SSH_SNAPSHOT"], end="")
'''


class DeveloperToolSecurityTests(unittest.TestCase):
    def test_color_rpc_uses_the_tested_wide_integer_clamp(self):
        source = (ROOT / "host/src/androidd.cpp").read_text()
        handler = source.split('request.method == "eink.setColorAdjustment"', 1)[1]
        handler = handler.split('request.method == "eink.getTuning"', 1)[0]
        self.assertIn("apply_color_adjustment_json", handler)
        self.assertNotIn("static_cast<std::int32_t>", handler)

    def test_display_smoke_identity_override_cannot_enter_the_installed_daemon(self):
        cmake = (ROOT / "host/CMakeLists.txt").read_text()
        self.assertIn("target_compile_definitions(rm-displayd-test PRIVATE RM_DISPLAYD_HOST_TEST=1)", cmake)
        install = cmake.split("install(TARGETS ", 1)[1].split(")", 1)[0]
        self.assertNotIn("rm-displayd-test", install)
        self.assertIn("rm-android-displayd", install)
        source = (ROOT / "host/src/displayd.cpp").read_text()
        policy = source.split("#ifdef RM_DISPLAYD_HOST_TEST", 1)[1].split("#endif", 1)[0]
        self.assertIn("#else\n    server.set_expected_peer_uid(1000);", policy)
        self.assertIn("-DRM_ANDROID_BUILD_TESTS=OFF", (ROOT / "scripts/build-target.sh").read_text())

    def test_denied_host_rpc_does_not_log_peer_controlled_method_text(self):
        source = (ROOT / "host/src/androidd.cpp").read_text()
        denial = source.split('"androidd: denied control method', 1)[1].split(';', 1)[0]
        self.assertNotIn("request->method", denial)

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        commands = self.root / "commands"
        commands.mkdir()
        for name, source in (("ssh", FAKE_SSH), ("sleep", "#!/bin/sh\nexit 0\n")):
            path = commands / name
            path.write_text(source)
            path.chmod(0o755)
        self.record = self.root / "ssh.jsonl"
        self.environment = {name: value for name, value in os.environ.items()
                            if not name.startswith(("RM_ANDROID_SSH_", "RMDEPLOY_SSH_"))}
        self.environment.update(PATH=str(commands) + os.pathsep + os.environ["PATH"],
                                SSH_RECORD=str(self.record), SSH_SNAPSHOT=SNAPSHOT,
                                RM_ANDROID_HOST="root@tablet.test", LAB_DEVICE="root@tablet.test")

    def run_tool(self, name, *arguments):
        return subprocess.run(["bash", str(ROOT / name), *map(str, arguments)],
                              cwd=self.root, env=self.environment, text=True,
                              capture_output=True, timeout=10, umask=0)

    def ssh_calls(self):
        return [json.loads(line) for line in self.record.read_text().splitlines()]

    def test_standby_capture_is_private_and_uses_verified_ssh(self):
        output = self.root / "snapshot"
        result = self.run_tool("scripts/standby-report.sh", "--snapshot", output)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(stat.S_IMODE(output.stat().st_mode), 0o600)
        self.assertIn("StrictHostKeyChecking=yes", self.ssh_calls()[0])
        for destination in (output, self.root / "symlink", self.root / "fifo"):
            if destination.name == "symlink":
                destination.symlink_to(output)
            elif destination.name == "fifo":
                os.mkfifo(destination)
            result = self.run_tool("scripts/standby-report.sh", "--snapshot", destination)
            self.assertNotEqual(result.returncode, 0)
        self.assertEqual(output.read_text(), SNAPSHOT)

    def test_standby_rejects_arithmetic_injection(self):
        marker = self.root / "must-not-exist"
        previous = self.root / "snapshot"
        previous.write_text(SNAPSHOT.replace("1700000100", f"a[$(touch {marker})]"))
        result = self.run_tool("scripts/standby-report.sh", "--since", previous)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(marker.exists())
        self.assertIn("Invalid or missing numeric", result.stderr)

    def test_standby_valid_delta_and_host_option_rejection(self):
        previous = self.root / "snapshot"
        previous.write_text(SNAPSHOT.replace("1700000100", "1700000000"))
        result = self.run_tool("scripts/standby-report.sh", "--since", previous)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("over 100s", result.stdout)
        result = self.run_tool("scripts/standby-report.sh", "--host", "-malicious-option")
        self.assertNotEqual(result.returncode, 0)

    def test_launchlab_quotes_arguments_and_keeps_captures_private(self):
        argument = "name; $(touch must-not-exist) ' quoted"
        result = self.run_tool("diag/launchlab-run.sh", "capture", "--wait", "1",
                               "--es", "scenario", argument)
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.ssh_calls()
        for call in calls:
            self.assertIn("StrictHostKeyChecking=yes", call)
        start = next(call[-1] for call in calls if "am start -n" in call[-1])
        self.assertEqual(shlex.split(start)[-3:], ["--es", "scenario", argument])
        self.assertFalse((self.root / "must-not-exist").exists())
        self.assertFalse(any("logcat -c" in call[-1] for call in calls))
        capture = next((self.root / "build/launchlab").iterdir())
        self.assertEqual(stat.S_IMODE(capture.stat().st_mode), 0o700)
        for path in capture.iterdir():
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)

    def test_launchlab_rejects_path_traversal_and_invalid_wait(self):
        for arguments in (("../escape",), ("capture", "--wait", "-1"),
                          ("capture", "--wait", "1000")):
            result = self.run_tool("diag/launchlab-run.sh", *arguments)
            self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.record.exists())


if __name__ == "__main__":
    unittest.main()
