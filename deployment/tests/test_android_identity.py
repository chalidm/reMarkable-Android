# SPDX-License-Identifier: GPL-3.0-or-later
"""Binary-preserving, fail-closed legacy app identity migration tests."""
from pathlib import Path
import struct
import tempfile
import unittest

from deployment.android_identity import (
    Abx, PACKAGES, migrate_appops, migrate_list, migrate_packages, prepare)


class Writer:
    def __init__(self):
        self.data = bytearray(b"ABX\0\x10")
        self.strings = []

    def text(self, value):
        encoded = value.encode("utf-8")
        self.data += struct.pack(">H", len(encoded)) + encoded

    def intern(self, value):
        if value in self.strings:
            self.data += struct.pack(">H", self.strings.index(value))
        else:
            self.data += b"\xff\xff"
            self.text(value)
            self.strings.append(value)

    def start(self, tag, **attrs):
        self.data.append(0x32)
        self.intern(tag)
        for name, value in attrs.items():
            self.data.append(0x6f if isinstance(value, int) else 0x2f)
            self.intern(name)
            if isinstance(value, int):
                self.data += struct.pack(">i", value)
            else:
                self.text(value)

    def end(self, tag):
        self.data.append(0x33)
        self.intern(tag)

    def finish(self):
        return bytes(self.data + b"\x11")


def packages(names=PACKAGES, seed_shared=True):
    doc = Writer()
    doc.start("packages")
    doc.start("package", name="com.example.unrelated", userId=10080, version=7)
    doc.start("sigs", count=1)
    doc.start("cert", key="unmodified-certificate-bytes", index=0)
    doc.end("cert")
    doc.end("sigs")
    doc.end("package")
    if seed_shared:
        doc.start("package", name="android", sharedUserId=1000)
        doc.end("package")
    for name in names:
        doc.start("package", name=name, sharedUserId=1000, version=40)
        doc.end("package")
    doc.start("updated-package", name=PACKAGES[0], sharedUserId=1000, version=39)
    doc.end("updated-package")
    doc.end("packages")
    return doc.finish()


def appops():
    doc = Writer()
    doc.start("app-ops", version=1)
    # This is the *global* system UID's policy, which must not be copied/moved.
    doc.start("uid", n=1000)
    doc.end("uid")
    for name in (*PACKAGES, "com.example.unrelated"):
        doc.start("pkg", n=name)
        doc.start("uid", n=1000)
        doc.start("op", n=24, m=0)
        doc.end("op")
        doc.end("uid")
        doc.end("pkg")
    doc.end("app-ops")
    return doc.finish()


def package_list():
    return "".join(f"{name} 1000 0 /data/user/0/{name} platform 2900,2901,2902,2903 0 40 1 @system\n"
                   for name in PACKAGES).encode()


class AndroidIdentityTests(unittest.TestCase):
    def test_updates_current_and_hidden_records_without_other_byte_changes(self):
        before = packages()
        after, ids = migrate_packages(before, {10090})
        self.assertEqual(list(ids.values()), [10091, 10092, 10093, 10094])
        self.assertEqual(len(before), len(after))
        self.assertLessEqual(sum(a != b for a, b in zip(before, after)), 5 * 6)
        self.assertIn(b"unmodified-certificate-bytes", after)
        for node in Abx(after).elements:
            name = node.get("name", b"").decode()
            if name in ids:
                self.assertEqual(node.get("userId"), ids[name])
                self.assertIsNone(node.get("sharedUserId"))
            elif name == "android":
                self.assertEqual(node.get("sharedUserId"), 1000)
            elif name == "com.example.unrelated":
                self.assertEqual(node.get("userId"), 10080)

    def test_rerun_and_ambiguous_or_missing_identities_fail(self):
        migrated, _ = migrate_packages(packages())
        for value in (migrated, packages(PACKAGES[:-1]),
                      packages((*PACKAGES, PACKAGES[0])), packages(seed_shared=False)):
            with self.subTest(size=len(value)), self.assertRaises(ValueError):
                migrate_packages(value)

    def test_truncated_documents_and_unknown_format_fail(self):
        data = packages()
        for end in (0, 3, 4, 5, 15, len(data) - 1):
            with self.subTest(end=end), self.assertRaises(ValueError):
                Abx(data[:end])
        with self.assertRaises(ValueError):
            Abx(data.replace(b"ABX\0", b"ABX\1", 1))
        with self.assertRaises(ValueError):
            Abx(data + b"extra")

    def test_no_uid_reuse_or_overflow(self):
        with self.assertRaises(ValueError):
            migrate_packages(packages(), {19998, 19999})

    def test_appops_moves_only_target_package_records(self):
        _, ids = migrate_packages(packages())
        before = appops()
        after = migrate_appops(before, ids)
        self.assertEqual(len(before), len(after))
        for node in Abx(after).elements:
            if node.tag != b"uid":
                continue
            package = node.parent.get("n", b"").decode()
            self.assertEqual(node.get("n"), ids.get(package, 1000))

    def test_list_does_not_carry_shared_permission_union(self):
        _, ids = migrate_packages(packages())
        after = migrate_list(package_list(), ids).decode()
        for line in after.splitlines():
            fields = line.split()
            self.assertEqual(int(fields[1]), ids[fields[0]])
            self.assertEqual(fields[5], "none")
        with self.assertRaises(ValueError):
            migrate_list(package_list().splitlines(keepends=True)[0], ids)

    def test_prepare_never_changes_inputs_or_overwrites_a_transaction(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "source"
            source.mkdir()
            data = {"packages.xml": packages(), "appops.xml": appops(),
                    "packages.list": package_list(), "occupied-uids.txt": b"10090\n"}
            for name, value in data.items():
                (source / name).write_bytes(value)
            manifest = prepare(source, root / "output")
            self.assertEqual(len(manifest["assignments"]), 4)
            for name, value in data.items():
                self.assertEqual((source / name).read_bytes(), value)
            with self.assertRaises(ValueError):
                prepare(source, root / "output")


if __name__ == "__main__":
    unittest.main()
