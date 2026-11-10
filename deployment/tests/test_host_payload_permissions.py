# SPDX-License-Identifier: GPL-3.0-or-later
import importlib.util
import io
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('payload_permissions', ROOT / 'scripts/host-payload-permissions.py')
permissions = importlib.util.module_from_spec(spec)
spec.loader.exec_module(permissions)


class HostPayloadPermissions(unittest.TestCase):
    def test_private_umask_does_not_enter_deployment(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary)
            stage = parent / 'rootfs'
            (stage / 'usr/sbin').mkdir(parents=True)
            tool = stage / 'usr/sbin/tool'
            tool.write_text('#!/bin/sh\nexit 0\n')
            tool.chmod(0o700)
            for path in (stage, stage / 'usr', stage / 'usr/sbin'):
                path.chmod(0o700)
            checksum = stage / 'checksum'
            checksum.write_text('public checksum\n')
            checksum.chmod(0o444)
            secret = parent / 'build-secret'
            secret.write_text('test fixture only')
            secret.chmod(0o600)
            (stage / 'usr/sbin/link').symlink_to('tool')
            permissions.normalize_tree(stage)
            self.assertEqual(parent.stat().st_mode & 0o777, 0o700)
            self.assertEqual(secret.stat().st_mode & 0o777, 0o600)
            self.assertEqual(tool.stat().st_mode & 0o777, 0o755)
            self.assertEqual(checksum.stat().st_mode & 0o777, 0o444)
            archive = parent / 'payload.tar'
            subprocess.run(['tar', '--owner=0', '--group=0', '--numeric-owner',
                            '-cf', str(archive), '-C', str(stage), '.'], check=True)
            permissions.verify_archive(archive)
            target = parent / 'installed'
            target.mkdir()
            # The tablet extracts as root. Explicitly preserve permissions here
            # so an unprivileged test runner's umask cannot alter that behavior.
            subprocess.run(['tar', '-xpf', str(archive), '-C', str(target), '--numeric-owner'], check=True)
            for name in ('.', 'usr', 'usr/sbin'):
                self.assertEqual((target / name).stat().st_mode & 0o777, 0o755)

    def test_rejects_root_only_and_unsafe_metadata(self):
        for name, kind, mode, uid, gid in (
                ('.', tarfile.DIRTYPE, 0o700, 0, 0),
                ('./usr/sbin', tarfile.DIRTYPE, 0o700, 0, 0),
                ('./var', tarfile.DIRTYPE, 0o777, 0, 0),
                ('./usr/sbin/tool', tarfile.REGTYPE, 0o700, 0, 0),
                ('./usr/sbin/tool', tarfile.REGTYPE, 0o4755, 0, 0),
                ('./usr/lib/file', tarfile.REGTYPE, 0o600, 0, 0),
                ('.', tarfile.DIRTYPE, 0o755, 1000, 0),
                ('.', tarfile.DIRTYPE, 0o755, 0, 1000)):
            with self.subTest(name=name, mode=mode, uid=uid, gid=gid), tempfile.TemporaryDirectory() as temporary:
                archive = Path(temporary) / 'bad.tar'
                with tarfile.open(archive, 'w') as output:
                    entry = tarfile.TarInfo(name)
                    entry.type, entry.mode, entry.uid, entry.gid = kind, mode, uid, gid
                    output.addfile(entry, io.BytesIO())
                with self.assertRaises(ValueError):
                    permissions.verify_archive(archive)

    def test_does_not_chmod_symlink_targets_or_hardlinks(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            stage = root / 'stage'
            stage.mkdir()
            outside = root / 'private'
            outside.write_text('fixture')
            outside.chmod(0o600)
            (stage / 'link').symlink_to(outside)
            permissions.normalize_tree(stage)
            self.assertEqual(outside.stat().st_mode & 0o777, 0o600)
            (stage / 'hardlink').hardlink_to(outside)
            with self.assertRaises(ValueError):
                permissions.normalize_tree(stage)


if __name__ == '__main__':
    unittest.main()
