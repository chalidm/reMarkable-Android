#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Source and optional compiled-APK guard for the two on-demand installers."""
import argparse
from pathlib import Path
import re
import subprocess
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'android/vendor/remarkable/ferrari/appstarter'
A = '{http://schemas.android.com/apk/res/android}'
PERMISSIONS = {'android.permission.INTERNET', 'android.permission.REQUEST_INSTALL_PACKAGES'}
ALIASES = {'.InstallFdroid', '.InstallEinkBro'}
MARKERS = (
    'https://f-droid.org/F-Droid.apk',
    'https://github.com/plateaukao/einkbro/releases/latest/download/app-arm64-v8a-release.apk',
    'org.fdroid.fdroid', 'info.plateaukao.einkbro',
    '43238d512c1e5eb2d6569f4a3afbf5523418b82e0a3ed1552770abb9a9c9ccab',
    '85ca929ba5b709f910b7513fd5be1045f0cebf1ad091ab7123ede3380905ba65',
)

def verify(apk=None, aapt=None):
    manifest = ET.parse(APP / 'AndroidManifest.xml').getroot()
    assert manifest.get('package') == 'com.remarkable.appstarter'
    assert manifest.get(A + 'sharedUserId') is None
    assert {n.get(A + 'name') for n in manifest.findall('uses-permission')} == PERMISSIONS
    application = manifest.find('application')
    assert application.get(A + 'usesCleartextTraffic') == 'false'
    assert application.get(A + 'allowBackup') == 'false'
    assert not application.findall('service') and not application.findall('receiver')
    assert {n.get(A + 'name') for n in application.findall('activity-alias')} == ALIASES
    assert len(application.findall('activity')) == 1
    assert application.find('activity').get(A + 'exported') == 'false'
    for alias in application.findall('activity-alias'):
        assert alias.get(A + 'exported') == 'true'
        assert alias.get(A + 'targetActivity') == '.InstallActivity'
        assert alias.find('intent-filter/action').get(A + 'name') == 'android.intent.action.MAIN'
        assert alias.find('intent-filter/category').get(A + 'name') == 'android.intent.category.LAUNCHER'
    provider = application.find('provider')
    assert provider.get(A + 'exported') == 'false'
    assert provider.get(A + 'grantUriPermissions') == 'true'
    assert (APP / 'res/raw/gpl3.txt').read_bytes() == (ROOT / 'LICENSE').read_bytes()
    bp = (APP / 'Android.bp').read_text()
    assert 'privileged: true' not in bp and 'certificate: "platform"' not in bp
    spec = (APP / 'src/com/remarkable/appstarter/AppSpec.java').read_text()
    assert all(marker in spec for marker in MARKERS)
    if apk:
        apk = Path(apk)
        assert 0 < apk.stat().st_size < 512 * 1024, 'Starter APK exceeded its 512 KB budget'
        badging = subprocess.check_output([str(aapt), 'dump', 'badging', str(apk)], text=True)
        version = manifest.get(A + 'versionCode')
        assert f"package: name='com.remarkable.appstarter' versionCode='{version}'" in badging
        assert set(re.findall(r"uses-permission: name='([^']+)'", badging)) == PERMISSIONS
        with zipfile.ZipFile(apk) as archive:
            dex = b''.join(archive.read(n) for n in archive.namelist() if n.endswith('.dex'))
            assert all(marker.encode() in dex for marker in MARKERS), 'Stale app identity/download policy'
            assert archive.read('res/raw/gpl3.txt') == (ROOT / 'LICENSE').read_bytes()
            assert not any(n.endswith('.apk') or n.startswith('lib/') for n in archive.namelist())
    print('OK       AppStarters: two consent-only aliases, official signer pins, no bundled APKs or background services')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--apk', type=Path)
    parser.add_argument('--aapt', type=Path)
    args = parser.parse_args()
    if bool(args.apk) != bool(args.aapt):
        parser.error('--apk and --aapt are required together')
    verify(args.apk, args.aapt)
