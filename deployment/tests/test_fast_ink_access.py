# SPDX-License-Identifier: GPL-3.0-or-later
"""Fast-ink capability, legacy fallback, and compact-toolbar regression checks."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]
VENDOR = ROOT / "android/vendor/remarkable/ferrari"
JAVA = VENDOR / "einkcenter/src/com/remarkable/eink/center"
INK = VENDOR / "inkpad"
ANDROID = "{http://schemas.android.com/apk/res/android}"


class FastInkAccessTests(unittest.TestCase):
    def test_actual_java_capability_matrix(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac is needed for the capability regression test")
        self.assertIsNotNone(java, "java is needed for the capability regression test")
        with tempfile.TemporaryDirectory(prefix="rm-ink-access-") as directory:
            work = Path(directory)
            stubs = {
                "android/content/Context.java": """package android.content;
public class Context {
    private final android.content.pm.PackageManager packages;
    public Context(android.content.pm.PackageManager value) { packages = value; }
    public android.content.pm.PackageManager getPackageManager() { return packages; }
}
""",
                "android/content/pm/ApplicationInfo.java": """package android.content.pm;
public class ApplicationInfo { public int uid; }
""",
                "android/content/pm/PackageManager.java": """package android.content.pm;
public class PackageManager {
    public int uid;
    public int[] groups;
    public static class NameNotFoundException extends Exception {}
    public ApplicationInfo getApplicationInfo(String name, int flags)
            throws NameNotFoundException {
        if (name == null) throw new NameNotFoundException();
        ApplicationInfo result = new ApplicationInfo(); result.uid = uid; return result;
    }
    public int[] getPackageGids(String name) { return groups; }
}
""",
                "Probe.java": """import com.remarkable.ink.HostInkAccess;
public class Probe {
    private static void expect(boolean actual, boolean wanted) {
        if (actual != wanted) throw new AssertionError("wrong ink capability");
    }
    public static void main(String[] args) {
        int[] ink = {2900, 2905};
        for (int uid : new int[] {-1, 0, 1000, 2000, 9999, 20000, 99001, 101000})
            expect(HostInkAccess.hasNativeIdentity(uid, ink), false);
        for (int uid : new int[] {10000, 10080, 19999, 110080}) {
            expect(HostInkAccess.hasNativeIdentity(uid, ink), true);
            expect(HostInkAccess.hasNativeIdentity(uid, new int[] {2905, 2900, 9997}), true);
            expect(HostInkAccess.hasNativeIdentity(uid, new int[] {2900}), false);
            expect(HostInkAccess.hasNativeIdentity(uid, new int[] {2905}), false);
            expect(HostInkAccess.hasNativeIdentity(uid, new int[] {2900, 2901}), false);
            expect(HostInkAccess.hasNativeIdentity(uid, new int[] {}), false);
            expect(HostInkAccess.hasNativeIdentity(uid, null), false);
        }
        android.content.pm.PackageManager packages = new android.content.pm.PackageManager();
        packages.uid = 10080; packages.groups = ink;
        android.content.Context context = new android.content.Context(packages);
        expect(HostInkAccess.supportsNativeInk(context, "sketch"), true);
        packages.uid = 1000;
        expect(HostInkAccess.supportsNativeInk(context, "sketch"), false);
        expect(HostInkAccess.supportsNativeInk(context, null), false);
    }
}
""",
            }
            inputs = []
            for name, content in stubs.items():
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
                inputs.append(str(path))
            inputs.append(str(VENDOR / "hostinkclient/src/com/remarkable/ink/HostInkAccess.java"))
            subprocess.run([javac, "-d", str(work), *inputs], check=True,
                           capture_output=True, text=True)
            subprocess.run([java, "-cp", str(work), "Probe"], check=True,
                           capture_output=True, text=True)

    def test_native_capability_is_shared_by_both_clients(self):
        for app in ("einkcenter", "inkpad"):
            with self.subTest(app=app):
                self.assertIn('"RemarkableHostInkAccess"',
                              (VENDOR / app / "Android.bp").read_text())
        service = (JAVA / "DisplayModeService.java").read_text()
        self.assertIn("HostInkAccess.supportsNativeInk(context, packageName)", service)
        activity = (INK / "src/com/remarkable/inkpad/DrawActivity.java").read_text()
        self.assertIn("HostInkAccess.supportsNativeInk(this, getPackageName())", activity)

    def test_navbar_resolves_foreground_before_toggling(self):
        receiver = (JAVA / "NavButtonReceiver.java").read_text()
        branch = receiver.split("if (ACTION_FAST_INK.equals(action))", 1)[1].split(
            "if (ACTION_PEN_REFRESH.equals(action))", 1)[0]
        self.assertIn("DisplayModeService.requestFastInkToggle(context)", branch)
        self.assertNotIn("targetPackage()", branch)
        service = (JAVA / "DisplayModeService.java").read_text()
        branch = service.split("if (NavButtonReceiver.ACTION_FAST_INK.equals(action))", 1)[1]
        self.assertLess(branch.index("pollForeground();"), branch.index("store.toggleFastInk"))
        self.assertLess(branch.index("screenOff"), branch.index("store.toggleFastInk"))

    def test_legacy_sketch_observes_ack_and_does_not_send_native_commits(self):
        activity = (INK / "src/com/remarkable/inkpad/DrawActivity.java").read_text()
        self.assertIn("if (!nativeInk || !fastInk || sampleTimeNs <= 0L) return", activity)
        self.assertIn("if (nativeInk && pad != null) inkCalls.execute(HostInk::disable)", activity)
        self.assertIn("registerContentObserver(", activity)
        self.assertIn("unregisterContentObserver(universalInkObserver)", activity)
        self.assertIn("com.remarkable.eink.center.NavButtonReceiver", activity)
        self.assertIn("getPackageName().equals(owner)", activity)
        manifest = ET.parse(VENDOR / "einkcenter/AndroidManifest.xml").getroot()
        receiver = manifest.find("application/receiver[@" + ANDROID + "name='.NavButtonReceiver']")
        self.assertEqual(receiver.get(ANDROID + "permission"), "android.permission.STATUS_BAR")
        self.assertIn("if (identity.uid == 1000) return false;",
                      (ROOT / "host/src/inkd.cpp").read_text())

    def test_compact_fast_button_cannot_be_scrolled_offscreen(self):
        compact = ET.parse(INK / "res/layout/activity_draw.xml").getroot()
        wide = ET.parse(INK / "res/layout-w840dp/activity_draw.xml").getroot()
        ids = lambda root: {item.get(ANDROID + "id") for item in root.iter()
                            if item.get(ANDROID + "id")}
        self.assertEqual(ids(compact), ids(wide))
        for scroller in compact.iter("HorizontalScrollView"):
            self.assertNotIn("@+id/fast_button", ids(scroller))
        self.assertEqual(len(list(wide.iter("HorizontalScrollView"))), 0)
        dims = {item.get("name"): item.text
                for item in ET.parse(INK / "res/values/dimens.xml").getroot()}
        self.assertEqual(dims["tool_button_height"], "48dp")
        self.assertEqual(dims["swatch_size"], "48dp")


if __name__ == "__main__":
    unittest.main()
