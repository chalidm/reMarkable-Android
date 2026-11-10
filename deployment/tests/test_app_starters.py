# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Security/integration regressions plus executable Android-independent policy checks."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / 'android/vendor/remarkable/ferrari/appstarter'


class AppStartersTest(unittest.TestCase):
    def test_source_permission_and_catalogue_boundary(self):
        spec = importlib.util.spec_from_file_location('starters', ROOT / 'scripts/verify-app-starters.py')
        verifier = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(verifier)
        verifier.verify()

    def test_executable_url_alias_and_storage_policy(self):
        javac = shutil.which('javac')
        java = shutil.which('java')
        self.assertIsNotNone(javac, 'Install a JDK to run starter policy tests')
        with tempfile.TemporaryDirectory(prefix='rm-starter-policy-') as directory:
            subprocess.run([javac, '--release', '11', '-d', directory,
                            str(APP / 'src/com/remarkable/appstarter/AppSpec.java'),
                            str(APP / 'tests/AppSpecTest.java')], check=True, capture_output=True)
            result = subprocess.run([java, '-cp', directory, 'com.remarkable.appstarter.AppSpecTest'],
                                    check=True, capture_output=True, text=True)
            self.assertIn('41 official-source', result.stdout)

    def test_consent_cannot_be_skipped_by_an_intent(self):
        activity = (APP / 'src/com/remarkable/appstarter/InstallActivity.java').read_text()
        self.assertIn('!agreement.isChecked()', activity)
        self.assertIn('AppSpec.forAlias(entry.getClassName())', activity)
        self.assertNotIn('getStringExtra(', activity)
        self.assertIn('canRequestPackageInstalls()', activity)
        self.assertIn('Intent.ACTION_INSTALL_PACKAGE', activity)
        self.assertIn('Intent.EXTRA_RETURN_RESULT, true', activity)
        self.assertNotIn('EXTRA_NOT_UNKNOWN_SOURCE', activity)
        self.assertIn('result == RESULT_OK', activity)
        self.assertIn('DownloadJob.matches(info, app)', activity)

    def test_opt_out_survives_launcher_and_helper_data_changes(self):
        removal = (APP / 'src/com/remarkable/appstarter/RemovalJob.java').read_text()
        self.assertIn('PackageManager.COMPONENT_ENABLED_STATE_DISABLED', removal)
        self.assertIn('getComponentEnabledSetting(component)', removal)
        self.assertIn('PackageManager.SYNCHRONOUS', removal)
        self.assertIn('new Thread(', removal)
        self.assertNotIn('COMPONENT_ENABLED_STATE_ENABLED', removal)
        self.assertNotIn('getSharedPreferences', removal)

    def test_cancel_and_error_paths_discard_private_downloads(self):
        job = (APP / 'src/com/remarkable/appstarter/DownloadJob.java').read_text()
        for marker in ('setInstanceFollowRedirects(false)', 'redirects > 5', 'app.permits(address)',
                       'setConnectTimeout(15000)', 'setReadTimeout(20000)', 'received > app.maxBytes',
                       'received != total', 'getUsableSpace() < requiredBytes',
                       'message != R.string.confirm_install', 'ACTIVE.set(false)', 'pending.delete()'):
            self.assertIn(marker, job)
        self.assertNotIn('setHostnameVerifier', job)
        self.assertNotIn('setSSLSocketFactory', job)

    def test_provider_is_read_only_and_constrains_file_names(self):
        provider = (APP / 'src/com/remarkable/appstarter/ApkProvider.java').read_text()
        for marker in ('if (!"r".equals(mode))', 'MODE_READ_ONLY', 'getCanonicalFile()',
                       'path.size() != 2', 'uri.getQuery() != null', 'throw new UnsupportedOperationException'):
            self.assertIn(marker, provider)

    def test_product_overlay_and_shared_release_gate_include_helper(self):
        self.assertIn('PRODUCT_PACKAGES += AppStarters', (ROOT / 'android/vendor/remarkable/ferrari/ferrari.mk').read_text())
        for name in ('build-android-modules.sh', 'build-android-overlay.sh'):
            self.assertIn('system/product/app/AppStarters/AppStarters.apk', (ROOT / 'scripts' / name).read_text())
        self.assertIn('verify-app-starters.py', (ROOT / 'scripts/verify-production-android-runtime.sh').read_text())

    def test_responsive_dialog_and_visible_starter_names(self):
        layout = (APP / 'res/layout/dialog_install.xml').read_text()
        self.assertIn('<ScrollView', layout)
        self.assertIn('android:layout_weight="1"', layout)
        self.assertIn('android:minHeight="48dp"', layout)
        self.assertTrue((APP / 'res/values-night/styles.xml').is_file())
        adapter = (APP.parent / 'launcher/src/com/remarkable/inklauncher/AppGridAdapter.java').read_text()
        self.assertIn('holder.label.setMaxLines(starter ? 2 : 1)', adapter)
