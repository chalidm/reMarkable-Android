# SPDX-License-Identifier: GPL-3.0-or-later
"""App manifests, compiled roles, live identity audit, and real host policy."""

import base64
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "host_app_auth_gate", ROOT / "scripts/verify-host-app-auth.py")
GATE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GATE)
VENDOR = GATE.VENDOR
ANDROID = GATE.ANDROID
AUDIT = ROOT / "packaging/rootfs/usr/lib/remarkable-android/check-host-app-auth"


class HostAuthContractTests(unittest.TestCase):
    def test_all_published_clients_match_source_contract(self):
        GATE.verify()
        self.assertEqual(len(GATE.contracts()), 5)

    def test_compiled_gate_rejects_missing_excess_stale_and_shared_identity(self):
        package = "com.remarkable.eink.center"
        roles = GATE.contracts()[package][1]
        badging = "package: name='%s' versionCode='109'\n" % package
        badging += "\n".join("uses-permission: name='%s'" % role for role in roles)
        tree = ('android:sharedUserId(0x0101000b)="android.uid.system"\n'
                'android:sharedUserMaxSdkVersion(0x0101064f)=32\n')
        GATE.validate_badging(package, "109", roles, badging, tree)
        GATE.validate_badging(package, "109", roles, badging, "")
        invalid = [
            (badging.replace("HOST_INK_CONTROL", "HOST_POWER_CONTROL"), tree),
            (badging + "\nuses-permission: name='com.remarkable.permission.HOST_POWER_CONTROL'", tree),
            (badging.replace("versionCode='109'", "versionCode='108'"), tree),
            (badging, tree.splitlines()[0]),
            (badging, tree.replace("=32", "=33")),
        ]
        for manifest, identity in invalid:
            with self.subTest(manifest=manifest, identity=identity):
                with self.assertRaises(ValueError):
                    GATE.validate_badging(package, "109", roles, manifest, identity)

    def test_source_gate_rejects_wrong_gid_or_nonsignature_permission(self):
        for kind in ("group", "permission"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as directory:
                vendor = Path(directory)
                sources = list(VENDOR.rglob("AndroidManifest.xml"))
                sources.append(VENDOR / "permissions/remarkable-host-control.xml")
                for source in sources:
                    target = vendor / source.relative_to(VENDOR)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(source, target)
                if kind == "group":
                    target = vendor / "permissions/remarkable-host-control.xml"
                    target.write_text(target.read_text().replace("oem_2905", "oem_2902"))
                else:
                    target = vendor / "provision/AndroidManifest.xml"
                    target.write_text(target.read_text().replace(
                        'android:protectionLevel="signature"',
                        'android:protectionLevel="normal"'))
                with patch.object(GATE, "VENDOR", vendor), self.assertRaises(ValueError):
                    GATE.verify()

    def test_unknown_empty_duplicate_roles_fail_contract(self):
        with tempfile.TemporaryDirectory() as directory:
            contract = Path(directory) / "contract.tsv"
            for roles in ("CONTROL,HAL", "CONTROL,CONTROL", "CONTROL,", ""):
                contract.write_text("InkPad\tcom.remarkable.inkpad\t" + roles + "\n")
                with self.subTest(roles=roles), patch.object(GATE, "CONTRACT", contract):
                    with self.assertRaises(ValueError):
                        GATE.contracts()

    def test_compiled_gate_rejects_permission_owner_or_client_signer_mismatch(self):
        manifests = GATE.source_manifests()
        artifacts = {artifact + ".apk": (package, roles)
                     for package, (artifact, roles) in GATE.contracts().items()}

        def dump(args, **kwargs):
            if Path(args[3]).name == "EinkProvision.apk":
                if args[2] == "xmltree":
                    return ('  E: queries (line=1)\n'
                            '    E: package (line=2)\n'
                            '      A: android:name(0x1)="com.android.nfc"\n'
                            '    E: package (line=3)\n'
                            '      A: android:name(0x1)="com.android.printspooler"\n')
                version = ET.parse(VENDOR / "provision/AndroidManifest.xml").getroot().get(
                    ANDROID + "versionCode")
                return f"package: name='com.remarkable.eink.provision' versionCode='{version}'"
            if args[2] == "xmltree":
                return ""  # A private UID needs no shared-user attribute.
            package, roles = artifacts[Path(args[3]).name]
            version = manifests[package][1].get(ANDROID + "versionCode")
            return f"package: name='{package}' versionCode='{version}'\n" + "\n".join(
                f"uses-permission: name='{role}'" for role in roles)

        for mismatched in ("EinkProvision.apk", "EinkCenter.apk"):
            with self.subTest(mismatched=mismatched):
                def signer(tool, apk):
                    return {"other" if apk.name == mismatched else "platform"}
                with patch.object(GATE, "signer_digests", side_effect=signer), \
                        patch.object(GATE.subprocess, "check_output", side_effect=dump), \
                        self.assertRaisesRegex(ValueError, "signer"):
                    GATE.verify(Path("/test/aapt2"), Path("/test/output"))

    def test_compiled_provisioner_requires_current_version_and_both_queries(self):
        manifest = ET.parse(VENDOR / "provision/AndroidManifest.xml").getroot()
        version = manifest.get(ANDROID + "versionCode")
        badging = f"package: name='com.remarkable.eink.provision' versionCode='{version}'"
        tree = ('  E: queries (line=1)\n'
                '    E: package (line=2)\n'
                '      A: android:name(0x1)="com.android.nfc"\n'
                '    E: package (line=3)\n'
                '      A: android:name(0x1)="com.android.printspooler"\n')
        GATE.validate_provisioner(badging, tree, manifest)
        for invalid in ("", tree.replace("com.android.printspooler", "com.android.other")):
            with self.assertRaises(ValueError):
                GATE.validate_provisioner(badging, invalid, manifest)
        with self.assertRaises(ValueError):
            GATE.validate_provisioner(badging.replace(version, "0"), tree, manifest)

    def test_build_and_device_entrypoints_enforce_the_contract(self):
        for name in ("verify-build.sh", "verify-chiappa-build.sh", "verify-public-source.sh"):
            self.assertIn("verify-host-app-auth.py", (ROOT / "scripts" / name).read_text())
        self.assertIn("check-host-app-auth", (ROOT / "scripts/deploy-overlay.sh").read_text())
        self.assertIn("check-host-app-auth", (AUDIT.parent / "device-smoke-test").read_text())

    def test_margin_editor_is_private_and_owns_its_files(self):
        manifest = ET.parse(VENDOR / "marginnotes/AndroidManifest.xml").getroot()
        editor = manifest.find("application/activity[@" + ANDROID + "name='.NoteEditorActivity']")
        self.assertEqual(editor.get(ANDROID + "exported"), "false")
        source = VENDOR / "marginnotes/src/com/remarkable/marginnotes"
        self.assertIn("new Intent(this, NoteEditorActivity.class)",
                      (source / "MarginNotesActivity.java").read_text())
        self.assertIn("NoteStorage.forPackage(this, target)",
                      (source / "NoteEditorActivity.java").read_text())
        activity = (VENDOR / "inkpad/src/com/remarkable/inkpad/DrawActivity.java").read_text()
        self.assertNotIn("createPackageContext", activity)
        self.assertNotIn("CONTEXT_IGNORE_SECURITY", activity)
        self.assertIn("if (bookDirectory == null)", activity)
        self.assertIn("if (pad == null) return", activity)
        self.assertIn("if (sketchbook != null && bookDirectory != null)", activity)
        for app in ("inkpad", "marginnotes"):
            self.assertIn('"RemarkableInkEditor"', (VENDOR / app / "Android.bp").read_text())

    def test_embedded_editor_format_strings_cannot_be_overridden_by_notes(self):
        def strings(app):
            return {item.get("name") for path in (VENDOR / app / "res").glob("values*/strings.xml")
                    for item in ET.parse(path).getroot().findall("string")}
        # The host app intentionally supplies its own application label.
        # Other same-name strings override the library during AAPT linking;
        # page_label formerly changed a two-integer format into a three-field
        # one and crashed the private editor at its first updatePageLabel().
        self.assertEqual(strings("inkpad") & strings("marginnotes"), {"app_label"})
        activity = (VENDOR / "inkpad/src/com/remarkable/inkpad/DrawActivity.java").read_text()
        self.assertIn("R.string.inkpad_page_label", activity)

    def test_retired_companion_code_cannot_request_extra_roles(self):
        blueprint = (VENDOR / "companion/Android.bp").read_text()
        self.assertNotIn("**/*.java", blueprint)
        self.assertNotIn("MainActivity.java", blueprint)
        self.assertNotIn("InkCanvas.java", blueprint)
        manifest = ET.parse(VENDOR / "companion/AndroidManifest.xml").getroot()
        permissions = {item.get(ANDROID + "name") for item in manifest.findall("uses-permission")}
        self.assertEqual(permissions, GATE.contracts()["com.remarkable.android"][1])


class HostAuthPolicyTests(unittest.TestCase):
    def test_actual_host_policy_accepts_every_active_rpc_client(self):
        compiler = shutil.which("c++")
        self.assertIsNotNone(compiler)
        # Derive requests from the active source files, not a second manually
        # maintained list that could omit a newly added UI operation.
        clients = {
            "com.remarkable.eink.center": [VENDOR / "einkcenter/src/com/remarkable/eink/center/HostControl.java"],
            "com.remarkable.eink.metrics": [VENDOR / "einkmetrics/src/com/remarkable/eink/metrics/HostControl.java"],
            "com.remarkable.android": [VENDOR / "companion/src/com/remarkable/android" / name
                                       for name in ("SwitchToStockActivity.java", "PowerMenuActivity.java")],
        }
        cases = []
        contracts = GATE.contracts()
        for package, sources in clients.items():
            gids = sorted(int(GATE.ROLE_GIDS[role.removeprefix(GATE.PREFIX)].split("_")[1])
                          for role in contracts[package][1])
            methods = set()
            for source in sources:
                methods.update(re.findall(
                    r'"((?:eink|display|standby|sleep|wifi|touch|brightness|power|battery|system|session)\.[a-zA-Z]+)"',
                    source.read_text()))
            self.assertTrue(methods, package)
            for method in sorted(methods):
                cases.extend([(10080, 0, method, gids, True),
                              (1000, 0, method, gids, False),
                              (0, 0, method, gids, False),
                              (10080, 0, method, [], False)])
        cases.extend([
            (10080, 0, "power.off", [2900, 2901], False),
            (10080, 0, "standby.setImage", [2900, 2902], False),
            (10080, 0, "display.setTuning", [2900, 2903], False),
            (1000, 0, "power.setMode", [2900, 2904], True),
            (1000, 0, "brightness.set", [2900, 2904], True),
            (1000, 0, "power.off", [2900, 2904], False),
            (0, 1, "power.off", [], True),
            (10080, 0, "unknown.method", [2900, 2901, 2902, 2903, 2904], False),
        ])
        probe = r'''#include "rm_android/control_auth.hpp"
#include <iostream>
#include <string>
int main() {
    unsigned uid, host, count, gid;
    std::string method;
    while (std::cin >> uid >> host >> method >> count) {
        rm::android::LocalPeerIdentity identity;
        identity.uid = uid;
        identity.primary_gid = uid;
        identity.same_pid_namespace = host;
        while (count--) { std::cin >> gid; identity.supplementary_groups.push_back(gid); }
        std::cout << rm::android::authorize_host_control_method(identity, method) << '\n';
    }
}
'''
        with tempfile.TemporaryDirectory(prefix="rm-host-auth-") as directory:
            work = Path(directory)
            (work / "probe.cpp").write_text(probe)
            subprocess.run([compiler, "-std=c++20", "-I", str(ROOT / "host/include"),
                            str(work / "probe.cpp"), str(ROOT / "host/src/control_auth.cpp"),
                            "-o", str(work / "probe")], check=True, capture_output=True)
            stdin = "".join(f"{uid} {host} {method} {len(gids)} "
                            + " ".join(map(str, gids)) + "\n"
                            for uid, host, method, gids, allowed in cases)
            results = subprocess.run([str(work / "probe")], input=stdin, text=True,
                                     check=True, capture_output=True).stdout.splitlines()
            self.assertEqual(len(results), len(cases))
            for case, actual in zip(cases, results):
                with self.subTest(case=case):
                    self.assertEqual(actual, str(int(case[-1])))


class RuntimeAuthAuditTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="rm-runtime-auth-")
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)
        self.package = "com.remarkable.inkpad"
        self.contract = f"InkPad\t{self.package}\tCONTROL,INK_CONTROL\n"
        self.state = {"uid": 10080, "roles": ["CONTROL", "INK_CONTROL"],
                      "groups": [2900, 2905], "running": True, "other_owner": False}
        fake = self.work / "runc"
        fake.write_text('''#!/usr/bin/env python3
import base64, json, os, sys
state = json.loads(os.environ["RM_AUTH_TEST_STATE"])
command = sys.argv[3:]
if state.get("drain_stdin") and command[0] != "/system/bin/toybox":
    sys.stdin.read()
if command == ["/system/bin/toybox", "base64", "-d"]:
    sys.stdout.write(base64.b64decode(sys.stdin.read(), validate=True).decode())
elif command[:4] == ["/system/bin/pm", "list", "packages", "-U"]:
    print("package:com.remarkable.inkpad uid:" + str(state["uid"]))
    if state["other_owner"]: print("package:com.example.other uid:" + str(state["uid"]))
elif command[:2] == ["/system/bin/dumpsys", "package"]:
    for role in state["roles"]: print("  com.remarkable.permission.HOST_" + role + ": granted=true")
elif command[:2] == ["/system/bin/sh", "-c"] and command[3] == "check-app-data":
    assert command[4] == "com.remarkable.inkpad"
    assert command[5] == str(state["uid"])
    sys.exit(1 if state.get("bad_storage") else 0)
elif command[0] == "/system/bin/pidof":
    if state["running"]: print(2345)
    else: sys.exit(1)
elif command[:2] == ["/system/bin/cat", "/proc/2345/status"]:
    print("Uid:\\t" + "\\t".join([str(state.get("process_uid", state["uid"]))] * 4))
    print("Gid:\\t" + "\\t".join([str(state["uid"])] * 4))
    print("Groups:\\t" + " ".join(map(str, state["groups"])))
else:
    raise SystemExit("Unexpected or mutating runtime command: " + repr(command))
''')
        fake.chmod(0o755)
        self.audit = self.work / "audit"
        self.audit.write_text(AUDIT.read_text().replace("runtime=/usr/bin/runc", f"runtime={fake}"))

    def run_audit(self, path=None, streamed=False):
        env = dict(os.environ, RM_AUTH_TEST_STATE=json.dumps(self.state))
        if path is not None:
            env["PATH"] = str(path)
        encoded = base64.b64encode(self.contract.encode()).decode()
        args = [shutil.which("bash")]
        args += ["-s", "--"] if streamed else [str(self.audit)]
        return subprocess.run([*args, "--contract-base64", encoded],
                              input=self.audit.read_text() if streamed else None,
                              env=env, text=True, capture_output=True)

    def test_streamed_audit_cannot_be_swallowed_by_runc_stdin(self):
        self.state["drain_stdin"] = True
        result = self.run_audit(streamed=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("PASS", result.stdout)

    def test_stock_without_base64_uses_readonly_guest_decoder(self):
        binaries = self.work / "stock-path"
        binaries.mkdir()
        for tool in ("python3", "awk", "sort", "sed", "tr"):
            (binaries / tool).symlink_to(shutil.which(tool))
        result = self.run_audit(binaries)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("PASS", result.stdout)

    def test_private_identity_works_running_or_inactive_without_starting_app(self):
        for running in (True, False):
            self.state["running"] = running
            result = self.run_audit()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_legacy_and_shared_application_uids_fail_closed(self):
        for uid, shared in ((1000, False), (0, False), (20000, False), (10080, True)):
            self.state.update(uid=uid, other_owner=shared)
            result = self.run_audit()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("FAIL", result.stderr)

    def test_missing_excess_roles_and_stale_process_groups_fail(self):
        for change in ({"roles": ["CONTROL"]},
                       {"roles": ["CONTROL", "INK_CONTROL", "POWER_CONTROL"]},
                       {"groups": [2900]}, {"groups": [2900, 2905, 2904]},
                       {"process_uid": 1000}):
            with self.subTest(change=change):
                saved = self.state.copy()
                self.state.update(change)
                result = self.run_audit()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("FAIL", result.stderr)
                self.state = saved

    def test_matching_permissions_do_not_hide_bad_data_ownership(self):
        self.state["bad_storage"] = True
        result = self.run_audit()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("data/cache/profile ownership", result.stderr)

    def test_empty_malformed_duplicate_and_unknown_contracts_fail(self):
        valid = self.contract
        for value in ("", "# no clients\n", valid + valid,
                      valid.replace("INK_CONTROL", "HAL_CONTROL"),
                      valid.replace("INK_CONTROL", "INK_CONTROL,")):
            self.contract = value
            self.assertNotEqual(self.run_audit().returncode, 0, value)


class AppStorageAuditTests(unittest.TestCase):
    """Exercise the real guest-side shell checks against disposable data."""

    def test_missing_linked_or_wrong_cache_and_profile_directories_fail(self):
        match = re.search(r"/system/bin/sh -c '(.*?)' check-app-data", AUDIT.read_text(), re.S)
        self.assertIsNotNone(match)
        with tempfile.TemporaryDirectory(prefix="rm-app-data-audit-") as directory:
            data = Path(directory) / "data"
            package = "com.remarkable.inkpad"
            uid = os.getuid()
            # The shell checker is independent of package UID allocation;
            # use the test runner's actual UID for non-privileged fixtures.
            script = match.group(1).replace("/data/", str(data) + "/")
            ce = data / "user/0" / package
            de = data / "user_de/0" / package
            ce.mkdir(parents=True)
            de.mkdir(parents=True)
            (ce / "saved-note").write_text("unchanged")

            def run():
                return subprocess.run(["/bin/sh", "-c", script, "check-app-data", package, str(uid)],
                                      text=True, capture_output=True)

            self.assertEqual(run().returncode, 0)
            de.rmdir()
            self.assertNotEqual(run().returncode, 0)
            de.symlink_to(ce)
            self.assertNotEqual(run().returncode, 0)
            de.unlink()
            de.mkdir()
            cache = ce / "cache"
            cache.mkdir()  # app GID, not Android's dedicated cache GID
            self.assertNotEqual(run().returncode, 0)
            cache.rmdir()
            profile = data / "misc/profiles/ref" / package
            profile.mkdir(parents=True)  # not system:shared-app ownership
            self.assertNotEqual(run().returncode, 0)
            self.assertEqual((ce / "saved-note").read_text(), "unchanged")


if __name__ == "__main__":
    unittest.main()
