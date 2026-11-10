# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the real capsule helper against sparse, disposable block-image fixtures."""
import pathlib
import struct
import subprocess
import tempfile
import unittest
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
OFFSET, PAGE, SIZE = 1 << 30, 4096, 4 << 20
TOKEN = "13579bdf02468ace13579bdf02468ace"


def crc32c(data):
    c = 0xFFFFFFFF
    for byte in data:
        c ^= byte
        for _ in range(8):
            c = (c >> 1) ^ (0x82F63B78 if c & 1 else 0)
    return c


def seal(page):
    struct.pack_into("<I", page, PAGE - 4, zlib.crc32(page[:-4]))
    return page


class CapsuleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix="rm-capsule-helper-")
        cls.helper = pathlib.Path(cls.build.name) / "helper"
        cls.format_test = pathlib.Path(cls.build.name) / "format-test"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-DRMK_HOST_TEST",
                        str(ROOT / "kernel/support/capsulectl.c"), "-o", str(cls.helper)], check=True)
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(ROOT / "kernel/support/format_test.c"), "-o", str(cls.format_test)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="rm-capsule-fixture-")
        self.path = pathlib.Path(self.temp.name) / "root.img"
        sb = bytearray(1024)
        struct.pack_into("<I", sb, 4, 146990)
        struct.pack_into("<I", sb, 0x18, 2)
        struct.pack_into("<H", sb, 0x38, 0xEF53)
        struct.pack_into("<I", sb, 0x60, 0x80)
        struct.pack_into("<I", sb, 0x64, 0x400)
        sb[0x175] = 1
        sb[0x68:0x78] = bytes(range(16))
        struct.pack_into("<I", sb, 0x3FC, crc32c(sb[:0x3FC]))
        with self.path.open("wb") as f:
            f.truncate(4 << 30)
            f.seek(1024)
            f.write(sb)

    def tearDown(self):
        self.temp.cleanup()

    def run_helper(self, mode, *args, ok=True):
        result = subprocess.run([str(self.helper), mode, str(self.path), *args], capture_output=True)
        self.assertEqual(result.returncode == 0, ok, result.stderr.decode())
        return result.stdout

    def arm(self, token=TOKEN, test=False):
        args = ["unused-host-fixture-root", token]
        if test:
            args.append("test-before-init")
        return self.run_helper("arm", *args)

    def test_shared_format_and_root_parser(self):
        subprocess.run([str(self.format_test)], check=True, capture_output=True)

    def read_bytes(self, offset, size=PAGE):
        with self.path.open("rb") as f:
            f.seek(offset)
            return f.read(size)

    def write_bytes(self, offset, data):
        with self.path.open("r+b") as f:
            f.seek(offset)
            f.write(data)

    def frame(self, seq, payload=b"", flags=0, token=TOKEN):
        page = bytearray(PAGE)
        page[:8] = b"RMKRLOG1"
        struct.pack_into("<IIQ", page, 8, seq, flags, seq * 100)
        page[24:40] = bytes.fromhex(token)
        struct.pack_into("<I", page, 40, len(payload))
        page[64:64 + len(payload)] = payload
        return seal(page)

    def test_arming_is_bounded_and_single_use(self):
        before = self.read_bytes(0)
        self.assertIn(b"capsule=empty", self.run_helper("inspect"))
        self.arm(test=True)
        self.assertEqual(self.read_bytes(0), before)
        self.assertEqual(struct.unpack_from("<I", self.read_bytes(OFFSET), 12)[0], 1)
        self.assertIn(b"armed_no_capture", self.run_helper("inspect"))
        owned = self.read_bytes(OFFSET)
        self.run_helper("arm", "root", TOKEN, ok=False)
        self.assertEqual(self.read_bytes(OFFSET), owned)

    def test_foreign_bytes_anywhere_in_region_prevent_arming(self):
        self.write_bytes(OFFSET + SIZE - 1, b"X")
        self.run_helper("inspect", ok=False)
        self.run_helper("arm", "root", TOKEN, ok=False)
        self.assertEqual(self.read_bytes(OFFSET), bytes(PAGE))

    def test_valid_prefix_survives_torn_write(self):
        self.arm()
        self.write_bytes(OFFSET + PAGE, self.frame(1, flags=1))
        self.write_bytes(OFFSET + 2 * PAGE, self.frame(2, b"<6>[ 0.1] Linux version test\n"))
        torn = self.frame(3, b"never accept this damaged record\n")
        torn[100] ^= 1
        self.write_bytes(OFFSET + 3 * PAGE, torn)
        result = self.run_helper("inspect")
        self.assertIn(b"capsule=partial", result)
        self.assertIn(b"frames=2", result)
        self.assertIn(b"trailing_invalid=1", result)
        self.assertEqual(self.run_helper("read"), b"<6>[ 0.1] Linux version test\n")

    def test_another_attempt_cannot_be_merged(self):
        self.arm()
        self.write_bytes(OFFSET + PAGE, self.frame(1, flags=1, token="ab" * 16))
        self.assertIn(b"torn_claim", self.run_helper("inspect"))
        self.assertEqual(self.run_helper("read"), b"")

    def test_raw_pipe_export_is_bounded_and_token_bound(self):
        self.arm()
        self.run_helper("dump", "ab" * 16, ok=False)
        dumped = self.run_helper("dump", TOKEN)
        self.assertEqual(len(dumped), SIZE)
        self.assertEqual(dumped, self.read_bytes(OFFSET, SIZE))

    def test_token_required_to_delete(self):
        self.arm()
        self.write_bytes(OFFSET + PAGE, self.frame(1, flags=1))
        original = self.read_bytes(OFFSET, PAGE * 2)
        self.run_helper("disarm", "root", "ab" * 16, ok=False)
        self.assertEqual(self.read_bytes(OFFSET, PAGE * 2), original)
        self.run_helper("disarm", "root", TOKEN)
        self.assertIn(b"capsule=empty", self.run_helper("inspect"))

    def test_fs_resize_or_invalid_checksum_prevent_all_mutations(self):
        self.arm()
        before = self.read_bytes(OFFSET)
        sb = bytearray(self.read_bytes(1024, 1024))
        struct.pack_into("<I", sb, 4, OFFSET // 4096)
        struct.pack_into("<I", sb, 0x3FC, crc32c(sb[:0x3FC]))
        self.write_bytes(1024, sb)
        self.run_helper("disarm", "root", TOKEN, ok=False)
        self.run_helper("inspect", ok=False)
        self.assertEqual(self.read_bytes(OFFSET), before)

    def test_completed_capture_and_invalid_flags(self):
        self.arm()
        self.write_bytes(OFFSET + PAGE, self.frame(1, flags=1))
        self.write_bytes(OFFSET + PAGE * 2, self.frame(2, b"checkpoint\n", flags=2))
        self.assertIn(b"capsule=complete", self.run_helper("inspect"))
        self.assertEqual(self.run_helper("read"), b"checkpoint\n")
        self.write_bytes(OFFSET + PAGE * 2, self.frame(2, b"invalid\n", flags=8))
        self.assertIn(b"capsule=partial", self.run_helper("inspect"))

    def test_bad_header_and_symlink_fail_closed(self):
        self.arm()
        header = bytearray(self.read_bytes(OFFSET))
        header[80] = 1
        self.write_bytes(OFFSET, seal(header))
        self.run_helper("read", ok=False)
        self.run_helper("disarm", "root", TOKEN, ok=False)
        link = self.path.with_name("link")
        link.symlink_to(self.path)
        self.path = link
        self.run_helper("inspect", ok=False)


if __name__ == "__main__":
    unittest.main()
