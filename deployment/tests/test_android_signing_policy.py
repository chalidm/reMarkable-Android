# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
import hashlib
import importlib.util
import json
import os
import pathlib
import subprocess
import tempfile
import unittest
import zipfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
POLICY = ROOT / "scripts" / "android-signing-policy.py"
VERIFY_RUNTIME_PATH = ROOT / "scripts" / "verify-signed-android-runtime.py"
VERIFY_RUNTIME_SPEC = importlib.util.spec_from_file_location(
    "verify_signed_android_runtime", VERIFY_RUNTIME_PATH
)
VERIFY_RUNTIME = importlib.util.module_from_spec(VERIFY_RUNTIME_SPEC)
VERIFY_RUNTIME_SPEC.loader.exec_module(VERIFY_RUNTIME)


def run(*arguments, expect=0):
    result = subprocess.run(
        [str(POLICY), *map(str, arguments)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if result.returncode != expect:
        raise AssertionError(
            f"status {result.returncode}, expected {expect}\n"
            f"stdout={result.stdout.decode(errors='replace')}\n"
            f"stderr={result.stderr.decode(errors='replace')}"
        )
    return result


def make_apk_key(base):
    base.parent.mkdir(parents=True, exist_ok=True)
    pem = base.with_suffix(".temporary.pem")
    subprocess.run(
        ["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072",
         "-out", pem], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    subprocess.run(
        ["openssl", "req", "-new", "-x509", "-sha256", "-days", "3650",
         "-key", pem, "-out", str(base) + ".x509.pem", "-subj", "/CN=public-test-key"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "pkcs8", "-topk8", "-inform", "PEM", "-outform", "DER",
         "-in", pem, "-out", str(base) + ".pk8", "-nocrypt"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    pem.unlink()
    pathlib.Path(str(base) + ".x509.pem").chmod(0o600)
    pathlib.Path(str(base) + ".pk8").chmod(0o600)


def cert_fingerprint(path):
    der = subprocess.check_output(
        ["openssl", "x509", "-in", path, "-outform", "DER"]
    )
    return hashlib.sha256(der).hexdigest()


def cert_public_fingerprint(path):
    public = subprocess.check_output(
        ["openssl", "x509", "-in", path, "-pubkey", "-noout"]
    )
    der = subprocess.check_output(
        ["openssl", "pkey", "-pubin", "-outform", "DER"], input=public
    )
    return hashlib.sha256(der).hexdigest()


class AndroidSigningPolicyTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="rm-android-signing-")
        self.root = pathlib.Path(self.temporary.name)
        self.aosp = self.root / "aosp"
        source_key = self.aosp / "build/make/target/product/security/testkey"
        source_key.parent.mkdir(parents=True)
        make_apk_key(source_key)
        self.target_files = self.root / "unsigned-target-files.zip"
        with zipfile.ZipFile(self.target_files, "w") as archive:
            archive.writestr(
                "META/apkcerts.txt",
                'name="FrameworkRes.apk" certificate="build/make/target/product/security/testkey.x509.pem" '
                'private_key="build/make/target/product/security/testkey.pk8" partition="system"\n'
                'name="Publisher.apk" certificate="PRESIGNED" private_key="" partition="system"\n',
            )
            archive.writestr(
                "META/apexkeys.txt",
                'name="com.android.example.apex" public_key="packages/example/com.android.example.avbpubkey" '
                'private_key="packages/example/com.android.example.pem" '
                'container_certificate="build/make/target/product/security/testkey.x509.pem" '
                'container_private_key="build/make/target/product/security/testkey.pk8" partition="system"\n'
                'name="com.android.shim.apex" public_key="PRESIGNED" private_key="PRESIGNED" '
                'container_certificate="PRESIGNED" container_private_key="PRESIGNED" partition="system"\n',
            )
            archive.writestr(
                "META/otakeys.txt",
                "build/make/target/product/security/testkey.x509.pem\n",
            )
            archive.writestr("META/misc_info.txt", "avb_enable=false\n")

    def tearDown(self):
        self.temporary.cleanup()

    def test_external_keyset_validates_and_emits_safe_arguments(self):
        key_root = self.root / "private-keys"
        generated = run(
            "generate", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--output", key_root,
        )
        config = pathlib.Path(generated.stdout.decode().strip())
        result = run(
            "validate", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--config", config,
        )
        validation = json.loads(result.stdout)
        self.assertEqual(validation["apk_key_count"], 1)
        self.assertEqual(validation["apex_key_count"], 1)
        self.assertEqual(
            validation["presigned_packages"],
            [
                "APEX-CONTAINER:com.android.shim.apex",
                "APEX-PAYLOAD:com.android.shim.apex",
                "APK:Publisher.apk",
            ],
        )
        arguments = run(
            "arguments", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--config", config,
        ).stdout.split(b"\0")
        self.assertIn(b"-o", arguments)
        self.assertTrue(any(item.startswith(b"build/make/target/product/security/testkey=")
                            for item in arguments))
        self.assertFalse(any(item.endswith(b"target/product/security/testkey")
                             for item in arguments))
        public = json.loads(run(
            "public-manifest", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--config", config,
        ).stdout)
        self.assertEqual(public["schema"], 2)
        self.assertEqual(
            set(public["apk_certificate_sha256"]),
            set(public["apk_public_key_sha256"]),
        )
        self.assertNotIn(str(key_root), json.dumps(public, sort_keys=True))

    def test_aosp_default_key_is_rejected_even_when_sidecar_pins_it(self):
        key_root = self.root / "private-keys"
        config_path = pathlib.Path(run(
            "generate", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--output", key_root,
        ).stdout.decode().strip())
        config = json.loads(config_path.read_text())
        entry = config["apk_certificates"]["build/make/target/product/security/testkey"]
        destination = key_root / entry["key_base"]
        source = self.aosp / "build/make/target/product/security/testkey"
        pathlib.Path(str(destination) + ".x509.pem").write_bytes(
            pathlib.Path(str(source) + ".x509.pem").read_bytes()
        )
        pathlib.Path(str(destination) + ".pk8").write_bytes(
            pathlib.Path(str(source) + ".pk8").read_bytes()
        )
        entry["certificate_sha256"] = cert_fingerprint(
            pathlib.Path(str(destination) + ".x509.pem")
        )
        config_path.write_text(json.dumps(config) + "\n")
        config_path.chmod(0o600)
        result = subprocess.run(
            [str(POLICY), "validate", "--target-files", str(self.target_files),
             "--workspace-root", str(ROOT), "--aosp-root", str(self.aosp),
             "--config", str(config_path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"AOSP/default signing key", result.stderr)

    def test_different_aosp_default_identity_is_also_rejected(self):
        platform_key = self.aosp / "build/make/target/product/security/platform"
        make_apk_key(platform_key)
        key_root = self.root / "private-keys"
        config_path = pathlib.Path(run(
            "generate", "--target-files", self.target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--output", key_root,
        ).stdout.decode().strip())
        config = json.loads(config_path.read_text())
        entry = config["apk_certificates"]["build/make/target/product/security/testkey"]
        destination = key_root / entry["key_base"]
        pathlib.Path(str(destination) + ".x509.pem").write_bytes(
            pathlib.Path(str(platform_key) + ".x509.pem").read_bytes()
        )
        pathlib.Path(str(destination) + ".pk8").write_bytes(
            pathlib.Path(str(platform_key) + ".pk8").read_bytes()
        )
        entry["certificate_sha256"] = cert_fingerprint(
            pathlib.Path(str(destination) + ".x509.pem")
        )
        config_path.write_text(json.dumps(config) + "\n")
        config_path.chmod(0o600)
        result = subprocess.run(
            [str(POLICY), "validate", "--target-files", str(self.target_files),
             "--workspace-root", str(ROOT), "--aosp-root", str(self.aosp),
             "--config", str(config_path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"AOSP/default signing key", result.stderr)

    def test_payload_provenance_rejects_a_reissued_aosp_public_key(self):
        source_certificate = (
            self.aosp / "build/make/target/product/security/testkey.x509.pem"
        )
        provenance = self.root / "forged-public-provenance.json"
        provenance.write_text(json.dumps({
            "schema": 2,
            "target_files_sha256": "0" * 64,
            "requirements_sha256": "1" * 64,
            # A different certificate digest alone must not hide reuse of the
            # publicly known AOSP test private/public key.
            "apk_certificate_sha256": {"testkey": "2" * 64},
            "apk_public_key_sha256": {
                "testkey": cert_public_fingerprint(source_certificate),
            },
            "apex_public_key_sha256": {"example": "3" * 64},
            "avb_public_key_sha256": {},
            "presigned_packages": [],
        }) + "\n")
        with self.assertRaisesRegex(SystemExit, "AOSP development public key"):
            VERIFY_RUNTIME.validate_signing_provenance(provenance, self.aosp)

    def test_distinct_identities_cannot_reuse_copied_private_material(self):
        second_key = self.aosp / "vendor/example/security/second"
        make_apk_key(second_key)
        target_files = self.root / "two-identities-target-files.zip"
        with zipfile.ZipFile(target_files, "w") as archive:
            archive.writestr(
                "META/apkcerts.txt",
                'name="First.apk" certificate="build/make/target/product/security/testkey.x509.pem" '
                'private_key="build/make/target/product/security/testkey.pk8" partition="system"\n'
                'name="Second.apk" certificate="vendor/example/security/second.x509.pem" '
                'private_key="vendor/example/security/second.pk8" partition="system"\n',
            )
            archive.writestr("META/apexkeys.txt", "")
            archive.writestr("META/misc_info.txt", "avb_enable=false\n")
        key_root = self.root / "two-private-keys"
        config_path = pathlib.Path(run(
            "generate", "--target-files", target_files,
            "--workspace-root", ROOT, "--aosp-root", self.aosp,
            "--output", key_root,
        ).stdout.decode().strip())
        config = json.loads(config_path.read_text())
        entries = list(config["apk_certificates"].values())
        first = key_root / entries[0]["key_base"]
        second = key_root / entries[1]["key_base"]
        pathlib.Path(str(second) + ".x509.pem").write_bytes(
            pathlib.Path(str(first) + ".x509.pem").read_bytes()
        )
        pathlib.Path(str(second) + ".pk8").write_bytes(
            pathlib.Path(str(first) + ".pk8").read_bytes()
        )
        entries[1]["certificate_sha256"] = cert_fingerprint(
            pathlib.Path(str(second) + ".x509.pem")
        )
        config_path.write_text(json.dumps(config) + "\n")
        config_path.chmod(0o600)
        result = subprocess.run(
            [str(POLICY), "validate", "--target-files", str(target_files),
             "--workspace-root", str(ROOT), "--aosp-root", str(self.aosp),
             "--config", str(config_path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"reuses another release key", result.stderr)

    def test_checked_in_placeholder_can_never_be_used(self):
        result = subprocess.run(
            [str(POLICY), "validate", "--target-files", str(self.target_files),
             "--workspace-root", str(ROOT), "--aosp-root", str(self.aosp),
             "--config", str(ROOT / "config/android-signing.example.json")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"outside the published source tree", result.stderr)

    def test_external_signing_markers_fail_closed(self):
        target_files = self.root / "external-target-files.zip"
        with zipfile.ZipFile(target_files, "w") as archive:
            archive.writestr(
                "META/apkcerts.txt",
                'name="External.apk" certificate="EXTERNAL" private_key="EXTERNAL" partition="system"\n',
            )
            archive.writestr("META/apexkeys.txt", "")
            archive.writestr("META/misc_info.txt", "avb_enable=false\n")
        result = subprocess.run(
            [str(POLICY), "generate", "--target-files", str(target_files),
             "--workspace-root", str(ROOT), "--aosp-root", str(self.aosp),
             "--output", str(self.root / "external-keys")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"unsupported external", result.stderr)

    def test_large_image_cannot_hide_a_signing_store_path(self):
        signed = self.root / "signed-target-files.zip"
        marker = b"rm-android-signing-view"
        prefix = b"x" * (1024 * 1024 - 5)
        image = prefix + marker + b"x" * (17 * 1024 * 1024 - len(prefix) - len(marker))
        with zipfile.ZipFile(signed, "w") as archive:
            archive.writestr("IMAGES/system.img", image)
            archive.writestr(
                "META/apkcerts.txt",
                'name="FrameworkRes.apk" certificate="EXTERNAL_RELEASE_CERT_NOT_INCLUDED" '
                'private_key="EXTERNAL_RELEASE_KEY_NOT_INCLUDED" partition="system"\n',
            )
            archive.writestr(
                "META/apexkeys.txt",
                'name="example.apex" public_key="EXTERNAL_RELEASE_PUBLIC_KEY_NOT_INCLUDED" '
                'private_key="EXTERNAL_RELEASE_KEY_NOT_INCLUDED" '
                'container_certificate="EXTERNAL_RELEASE_CERT_NOT_INCLUDED" '
                'container_private_key="EXTERNAL_RELEASE_KEY_NOT_INCLUDED" partition="system"\n',
            )
            archive.writestr("META/misc_info.txt", "avb_enable=true\n")
            archive.writestr("META/otakeys.txt", "")
        with self.assertRaisesRegex(SystemExit, "signing-store path"):
            VERIFY_RUNTIME.verify_target_files_archive(signed)

    def test_filesystem_metadata_cannot_include_the_build_checkout(self):
        signed = self.root / "checkout-leak.zip"
        with zipfile.ZipFile(signed, "w") as archive:
            for name in ("apkcerts", "apexkeys", "misc_info", "otakeys"):
                archive.writestr(f"META/{name}.txt", "")
            archive.writestr("META/boot_filesystem_config.txt",
                             ".repo/local_manifests 0 0 755 capabilities=0x0\n")
        with self.assertRaisesRegex(SystemExit, "source checkout paths"):
            VERIFY_RUNTIME.verify_target_files_archive(signed)


if __name__ == "__main__":
    unittest.main()
