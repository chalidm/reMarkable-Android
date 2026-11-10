# SPDX-License-Identifier: GPL-3.0-or-later
"""The guest has no SELinux, so the compensating measures must stay in the tree."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCHES = ROOT / "android/patches/android-13.0.0_r82"
INIT_PATCH = PATCHES / "system-core-init-app-property-restrictions.patch"


def added_lines(patch):
    return [line[1:] for line in patch.splitlines()
            if line.startswith("+") and not line.startswith("+++")]


def removed_lines(patch):
    return [line[1:] for line in patch.splitlines()
            if line.startswith("-") and not line.startswith("---")]


class InitPropertyRestrictions(unittest.TestCase):
    def setUp(self):
        self.patch = INIT_PATCH.read_text()

    def test_patch_is_registered_for_every_android_build(self):
        script = (ROOT / "scripts/apply-local-android-patches.sh").read_text()
        self.assertIn(
            '"system/core|system-core-init-app-property-restrictions.patch|'
            'init/property_service.cpp rootdir/init.rc"', script)

    def test_host_wide_sysctl_triggers_are_removed(self):
        removed = "\n".join(removed_lines(self.patch))
        for trigger in ("on property:perf.drop_caches=3",
                        "on property:sys.init.perf_lsm_hooks=1",
                        "on property:security.perf_harden=0",
                        "on property:security.lower_kptr_restrict=1",
                        "write /proc/sys/kernel/kptr_restrict 0",
                        "write /proc/sys/vm/drop_caches 3"):
            self.assertIn(trigger, removed)
        added = "\n".join(added_lines(self.patch))
        self.assertNotIn("write /proc/sys", added)

    @unittest.skipUnless(shutil.which("c++"), "needs a C++ compiler")
    def test_app_uid_rule_behaves_as_documented(self):
        added = "\n".join(added_lines(self.patch))
        functions = re.search(r"static bool IsAppUid.*?\n}\n\nstatic bool AppMaySetProperty.*?\n}\n",
                              added, re.S)
        self.assertIsNotNone(functions)
        harness = textwrap.dedent("""\
            #include <cstdio>
            #include <cstring>
            #include <string>
            #include <sys/types.h>
            #define AID_USER_OFFSET 100000
            #define AID_APP_START 10000
            static bool StartsWith(const std::string& s, const char* prefix) {
                return s.rfind(prefix, 0) == 0;
            }
            %s
            struct Case { uid_t uid; const char* name; bool denied; };
            int main() {
                const Case cases[] = {
                    {0, "ctl.start", false}, {1000, "sys.powerctl", false},
                    {2000, "security.perf_harden", false}, {9999, "persist.sys.x", false},
                    {1002, "ctl.start", false},
                    {10000, "ctl.start", true}, {10123, "ctl.stop", true},
                    {10123, "sys.powerctl", true}, {10123, "persist.sys.usb.config", true},
                    {10123, "ro.boot.use_redroid_vnc", true},
                    {10123, "security.lower_kptr_restrict", true},
                    {10123, "sys.init.perf_lsm_hooks", true}, {10123, "perf.drop_caches", true},
                    {10123, "net.tcp_def_init_rwnd", true}, {10123, "sys.usb.config", true},
                    {10123, "debugfoo", true}, {10123, "xdebug.foo", true}, {10123, "", true},
                    {10123, "log.tagfoo", true},
                    {99001, "ctl.start", true}, {110123, "sys.powerctl", true},
                    {10123, "debug.hwui.renderer", false}, {10123, "log.tag.MyApp", false},
                    {99001, "debug.x", false},
                };
                int failures = 0;
                for (const Case& c : cases) {
                    const bool denied = IsAppUid(c.uid) && !AppMaySetProperty(c.name);
                    if (denied != c.denied) {
                        std::printf("MISMATCH uid=%%u name='%%s' denied=%%d\\n", c.uid, c.name, denied);
                        ++failures;
                    }
                }
                return failures == 0 ? 0 : 1;
            }
            """) % functions.group(0)
        with tempfile.TemporaryDirectory(prefix="rm-init-rule-") as directory:
            source = Path(directory) / "rule.cpp"
            binary = Path(directory) / "rule"
            source.write_text(harness)
            build = subprocess.run(["c++", "-std=c++17", "-Wall", "-Werror", str(source),
                                    "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout)

    def test_check_runs_before_the_permission_model(self):
        added = "\n".join(added_lines(self.patch))
        guard = added.index("if (IsAppUid(cr.uid) && !AppMaySetProperty(name))")
        self.assertIn("PROP_ERROR_PERMISSION_DENIED", added[guard:guard + 300])


class ShippedBaseImage(unittest.TestCase):
    def test_dormant_root_streaming_services_are_pruned(self):
        entries = [line.strip() for line in
                   (ROOT / "manifests/redroid-base-prune-ferrari.txt").read_text().splitlines()
                   if line.strip() and not line.startswith("#")]
        for path in ("vendor/bin/vncserver", "vendor/bin/uinputd",
                     "vendor/etc/init/vncserver.rc", "vendor/etc/init/uinputd.rc",
                     "vendor/lib64/libvncserver.so", "vendor/lib64/libevdev.so.2"):
            self.assertIn(path, entries)

    def test_world_writable_ipc_directory_is_not_created(self):
        removed = "\n".join(removed_lines((PATCHES / "vendor-redroid-etnaviv-auto.patch").read_text()))
        added = "\n".join(added_lines((PATCHES / "vendor-redroid-etnaviv-auto.patch").read_text()))
        self.assertIn("mkdir /ipc 0777", removed)
        self.assertNotIn("mkdir /ipc", added)


if __name__ == "__main__":
    unittest.main()
