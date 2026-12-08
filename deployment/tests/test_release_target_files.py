# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
import importlib.util
import pathlib
import stat
import tempfile
import unittest
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "release_target_files", ROOT / "scripts/prepare-release-target-files.py")
LAYOUT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(LAYOUT)


class ReleaseTargetFilesTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = pathlib.Path(self.temp.name)
        for relative in LAYOUT.SOURCE_FILES.values():
            path = self.root / LAYOUT.VENDOR_SOURCE / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("authored " + relative)
        for target in LAYOUT.MODELS:
            path = self.root / f"android/vendor/remarkable/{target}/bootanimation/bootanimation.zip"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(target.encode())
        (self.root / "manifests").mkdir()
        self.prune = self.root / "manifests/redroid-base-prune-ferrari.txt"
        self.prune.write_text(
            "vendor/etc/init/power-default.rc\n"
            "system/app/Unused/\n"
            "system/bin/extra_free_kbytes.sh\n"
            "system/system_ext/priv-app/SystemUI/\n"
        )
        self.multipliers = {"ferrari": "2", "chiappa": "3"}
        for target, multiplier in self.multipliers.items():
            path = self.root / f"config/targets/{target}.env"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"RM_TARGET={target}\nRM_ANDROID_HW_TIMEOUT_MULTIPLIER={multiplier}\n")

    def make_input(self, target="ferrari", *, gpu=None):
        path = self.root / "input.zip"
        contents = {
            "VENDOR/build.prop": (f"ro.hardware.hwcomposer={target}\n"
                                  "ro.product.vendor.model=reMarkable Android\n"
                                  "ro.build.fingerprint=unique-test-build\n").encode(),
            "SYSTEM/system_ext/priv-app/SystemUI/SystemUI.apk": b"original rebuilt APK",
            "SYSTEM/app/Unused/Unused.apk": b"retired APK",
            "META/apkcerts.txt": b"original signing metadata",
            "IMAGES/system.img": b"must be rebuilt",
            "VENDOR/etc/init/power-default.rc": b"duplicate power HAL",
            "SYSTEM/bin/extra_free_kbytes.sh": b"unsafe original watermark writer",
            "META/filesystem_config.txt": (
                "system/bin/extra_free_kbytes.sh 0 2000 755 selabel=u:object_r:extra_free_kbytes_exec:s0 capabilities=0x0\n"
                "system/app/Unused/Unused.apk 0 0 644\n").encode(),
            "META/vendor_filesystem_config.txt": (
                "vendor/lib64/egl/libEGL_mesa.so 0 0 644 selabel=u:object_r:same_process_hal_file:s0 capabilities=0x0\n"
                "vendor/etc/init/init.ferrari.wifi.rc 0 0 644 selabel=u:object_r:vendor_configs_file:s0 capabilities=0x0\n"
                "vendor/etc/init/power-default.rc 0 0 644\n").encode(),
        }
        if (gpu if gpu is not None else target == "ferrari"):
            contents.update({name: name.encode() for name in LAYOUT.MESA_FILES.values()})
        with zipfile.ZipFile(path, "w") as archive:
            for name, data in contents.items():
                info = zipfile.ZipInfo(name)
                info.external_attr = (stat.S_IFREG | 0o644) << 16
                archive.writestr(info, data)
        return path

    def test_complete_layout_before_signing_preserves_rebuilt_apps_and_labels(self):
        source = self.make_input()
        before = source.read_bytes()
        output = self.root / "prepared.zip"
        LAYOUT.prepare(self.root, "ferrari", source, output)
        self.assertEqual(source.read_bytes(), before)
        with zipfile.ZipFile(output) as archive:
            self.assertNotIn("IMAGES/system.img", archive.namelist())
            self.assertNotIn("VENDOR/etc/init/power-default.rc", archive.namelist())
            self.assertNotIn("SYSTEM/app/Unused/Unused.apk", archive.namelist())
            self.assertEqual(archive.read("SYSTEM/system_ext/priv-app/SystemUI/SystemUI.apk"), b"original rebuilt APK")
            self.assertEqual(archive.read("META/apkcerts.txt"), b"original signing metadata")
            for destination, source in LAYOUT.MESA_FILES.items():
                self.assertEqual(archive.read(destination), archive.read(source))
            self.assertTrue(stat.S_ISLNK(archive.getinfo("VENDOR/lib64/egl/libEGL_mesa.so").external_attr >> 16))
            self.assertIn(b"extra_free_kbytes_exec:s0", archive.read("META/filesystem_config.txt"))
            self.assertIn(b"libEGL_mesa.so.1.0.0 0 0 644 selabel=u:object_r:same_process_hal_file:s0", archive.read("META/vendor_filesystem_config.txt"))
            self.assertTrue(stat.S_ISDIR(archive.getinfo("VENDOR/etc/wifi/").external_attr >> 16))
            self.assertIn(b"vendor/etc/wifi 0 0 755", archive.read("META/vendor_filesystem_config.txt"))
            self.assertIn(b"ro.build.fingerprint=unique-test-build", archive.read("VENDOR/build.prop"))
            self.assertEqual(LAYOUT.properties(archive.read("VENDOR/build.prop"))["ro.lmk.cgroup_memsw_kill_percentage"], "90")
            self.assertEqual(LAYOUT.properties(archive.read("VENDOR/build.prop"))["ro.hw_timeout_multiplier"], "2")

    def test_move_does_not_gain_any_gpu_replacement(self):
        source = self.make_input("chiappa")
        output = self.root / "prepared.zip"
        LAYOUT.prepare(self.root, "chiappa", source, output)
        with zipfile.ZipFile(output) as archive:
            self.assertFalse(any("_mesa" in name for name in archive.namelist()))
            self.assertEqual(archive.read("SYSTEM/product/media/bootanimation.zip"), b"chiappa")
            self.assertEqual(LAYOUT.properties(archive.read("VENDOR/build.prop"))["ro.hw_timeout_multiplier"], "3")

    def test_wrong_target_and_move_gpu_contamination_fail_closed(self):
        source = self.make_input("chiappa", gpu=True)
        for target in ("ferrari", "chiappa"):
            with self.subTest(target=target), self.assertRaises(ValueError):
                LAYOUT.prepare(self.root, target, source, self.root / "prepared.zip")

    def test_missing_or_unsupported_timeout_multiplier_fails_closed(self):
        source = self.make_input()
        output = self.root / "prepared.zip"
        settings = self.root / "config/targets/ferrari.env"
        for text in ("RM_TARGET=ferrari\n", "RM_ANDROID_HW_TIMEOUT_MULTIPLIER=0\n",
                     "RM_ANDROID_HW_TIMEOUT_MULTIPLIER=11\n", "RM_ANDROID_HW_TIMEOUT_MULTIPLIER=fast\n",
                     "RM_ANDROID_HW_TIMEOUT_MULTIPLIER=2\nRM_ANDROID_HW_TIMEOUT_MULTIPLIER=3\n"):
            settings.write_text(text)
            with self.subTest(settings=text), self.assertRaises(ValueError):
                LAYOUT.prepare(self.root, "ferrari", source, output)
            self.assertFalse(output.exists())

    def test_both_tablets_configure_a_supported_timeout_multiplier(self):
        for target in LAYOUT.MODELS:
            with self.subTest(target=target):
                multiplier = LAYOUT.required_properties(ROOT, target)["ro.hw_timeout_multiplier"]
                self.assertTrue(1 <= int(multiplier) <= 10)

    def test_duplicate_properties_and_unsafe_prune_paths_are_rejected(self):
        with self.assertRaises(ValueError):
            LAYOUT.properties(b"ro.hardware.hwcomposer=ferrari\nro.hardware.hwcomposer=chiappa\n")
        self.prune.write_text("vendor/../../etc\n")
        with self.assertRaises(ValueError):
            LAYOUT.prune_paths(self.root)

    def test_signing_and_both_runtime_gates_use_the_layout(self):
        signer = (ROOT / "scripts/sign-android-target-files.sh").read_text()
        self.assertLess(signer.index("prepare-release-target-files.py"), signer.index('"$signer" "${signing_arguments[@]}"'))
        self.assertIn("prepare-release-target-files.py", (ROOT / "scripts/verify-production-android-runtime.sh").read_text())

    def test_production_notice_review_remains_covered_by_the_source_offer(self):
        def entries(name):
            return {line for line in (ROOT / "manifests" / name).read_text().splitlines()
                    if line and not line.startswith("#")}
        omitted = entries("redroid-production-notice-omissions.txt")
        self.assertEqual(omitted, {"GPL-CPE\tandroid_arm64_armv8-a", "GPL-CPE\tart/openjdkjvmti"})
        self.assertLessEqual(omitted, entries("redistributed-copyleft-ferrari.txt"))
        audit = (ROOT / "scripts/audit-redistributed-licences.sh").read_text()
        self.assertIn("unsquashfs -no-xattrs", audit)
        self.assertIn("ro.build.type=user", audit)
        self.assertIn("ro.build.tags=release-keys", audit)


if __name__ == "__main__":
    unittest.main()
