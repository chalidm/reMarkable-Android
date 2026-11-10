#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
from __future__ import annotations

import dataclasses
import contextlib
import io
import json
import os
import pathlib
import stat
import subprocess
import tempfile
import time
import unittest
from unittest import mock

import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import rmdeploy


def valid_inventory(**changes) -> rmdeploy.Inventory:
    values = dict(
        host="root@10.11.99.1", captured_at=int(time.time()), model="reMarkable Ferrari,",
        compatible="fsl,imx8mm,", os_version=rmdeploy.SUPPORTED_OS_VERSION,
        kernel_release=rmdeploy.SUPPORTED_STOCK_KERNEL,
        quill_library_sha256=rmdeploy.SUPPORTED_QUILL_SHA256,
        root_source="/dev/mmcblk0p3", root_read_only=True, mmc_device="/dev/mmcblk0",
        mmc_cid_sha256="1" * 64,
        root_state_path="/sys/devices/platform/lpgpr/root_part", running_slot="b",
        secure_boot="unlocked", root_a_errors=0, root_b_errors=0,
        root_a_bytes=4_294_967_296, root_b_bytes=4_294_967_296,
        root_a_mounted=False, root_b_mounted=True, android_host=False,
        home_free_bytes=20_000_000_000, battery_capacity=80, battery_status="Discharging",
        selected_slot="b", swu_status=0, swu_applied=0, auto_update_enabled=False,
        xovi_autostart_present=True, xovi_kill_switch=True, boot_flow="regular")
    values["runtime_commands"] = ("ip", "modprobe", "mount", "sysctl", "wpa_cli",
                                  "systemctl", "dd", "sha256sum", "readlink", "stat",
                                  "sync")
    values.update(changes)
    return rmdeploy.Inventory(**values)


def write_hashed(path: pathlib.Path, contents: bytes) -> pathlib.Path:
    path.write_bytes(contents)
    path.with_name(path.name + ".sha256").write_text(
        f"{rmdeploy.sha256_file(path)}  {path.name}\n")
    return path


def boot_prerequisites(directory: pathlib.Path):
    inventory = valid_inventory(root_a_bytes=4, root_b_bytes=4)
    backup = directory / "backup"
    backup.mkdir()
    (backup / "inventory.json").write_text(json.dumps(dataclasses.asdict(inventory)))
    write_hashed(backup / "root_a.img", b"aaaa")
    write_hashed(backup / "root_b.img", b"bbbb")
    image = write_hashed(directory / "android.img", b"port")
    slotctl = write_hashed(directory / "slotctl", b"tool")
    return inventory, backup, image, slotctl


class SafetyTests(unittest.TestCase):
    def test_ssh_checks_host_keys_even_without_an_explicit_known_hosts_file(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertIn("StrictHostKeyChecking=yes", rmdeploy.ssh_base("tablet.test"))
            self.assertIn("StrictHostKeyChecking=yes", rmdeploy.scp_base("tablet.test"))
        with self.assertRaises(rmdeploy.DeploymentError):
            rmdeploy.validate_host("-option")

    def test_inventory_is_private_from_creation_and_does_not_follow_links(self):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "inventory.json"
            original_fdopen = os.fdopen
            def private_open(descriptor, *args, **kwargs):
                self.assertEqual(stat.S_IMODE(os.fstat(descriptor).st_mode), 0o600)
                return original_fdopen(descriptor, *args, **kwargs)
            previous_umask = os.umask(0)
            try:
                with mock.patch.object(rmdeploy.os, "fdopen", side_effect=private_open):
                    rmdeploy.write_inventory(valid_inventory(), path)
            finally:
                os.umask(previous_umask)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            original = path.read_bytes()
            symlink = path.parent / "symlink"
            symlink.symlink_to(path)
            with self.assertRaises(rmdeploy.DeploymentError):
                rmdeploy.write_inventory(valid_inventory(), symlink)
            self.assertEqual(path.read_bytes(), original)
            hardlink = path.parent / "hardlink"
            os.link(path, hardlink)
            rmdeploy.write_inventory(valid_inventory(mmc_cid_sha256="2" * 64), hardlink)
            self.assertEqual(path.read_bytes(), original)
            self.assertNotEqual(path.stat().st_ino, hardlink.stat().st_ino)

    def test_backup_is_private_before_the_remote_reader_starts(self):
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "root_a.img"
            def spawn(*_args, stdout, **_kwargs):
                self.assertEqual(stat.S_IMODE(os.fstat(stdout.fileno()).st_mode), 0o600)
                return mock.Mock(wait=mock.Mock(return_value=0))
            previous_umask = os.umask(0)
            try:
                with mock.patch.object(rmdeploy.subprocess, "Popen", side_effect=spawn):
                    rmdeploy.stream_remote_to_file("tablet.test", "/dev/mmcblk0p2", output, 0)
            finally:
                os.umask(previous_umask)
            self.assertEqual(stat.S_IMODE(output.stat().st_mode), 0o600)

    def test_preflight_does_not_print_device_bound_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory = valid_inventory()
            report = io.StringIO()
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
                    contextlib.redirect_stdout(report):
                self.assertEqual(rmdeploy.main([
                    "preflight", "--host", inventory.host,
                    "--output", str(pathlib.Path(directory) / "inventory.json")]), 0)
            self.assertNotIn(inventory.mmc_cid_sha256, report.getvalue())
            self.assertNotIn(inventory.host, report.getvalue())

    def test_remote_inventory_errors_do_not_echo_untrusted_output(self):
        for response in (
                subprocess.CompletedProcess([], 1, stdout="", stderr="private-canary"),
                subprocess.CompletedProcess([], 0, stdout="private-canary", stderr=""),
                subprocess.CompletedProcess([], 0, stdout="field=one\nfield=private-canary", stderr="")):
            with mock.patch.object(rmdeploy.subprocess, "run", return_value=response):
                with self.assertRaises(rmdeploy.DeploymentError) as raised:
                    rmdeploy.collect_inventory("tablet.test")
            self.assertNotIn("private-canary", str(raised.exception))

    def test_every_configured_stock_base_is_a_reviewed_tuple(self):
        bases, selected = rmdeploy.stock_bases()
        self.assertEqual(rmdeploy.SUPPORTED_OS_VERSION, selected)
        self.assertEqual(
            rmdeploy.REVIEWED_STOCK_BASELINES[rmdeploy.SUPPORTED_OS_VERSION],
            (rmdeploy.SUPPORTED_STOCK_KERNEL, rmdeploy.SUPPORTED_QUILL_SHA256),
        )
        # Adding a stock base must not drop or alter one that already worked.
        self.assertEqual(
            rmdeploy.REVIEWED_STOCK_BASELINES["3.28.0.172"],
            ("6.12.49+git-imx8mm-ferrari-g2418a6dae57b",
             "3f76b7db328f7e16cde2d360ebe4a1db043a113cd2386d4c995cc4d25a0eeaec"),
        )
        self.assertEqual(
            rmdeploy.REVIEWED_STOCK_BASELINES["3.29.1.0"],
            ("6.12.49+git-imx8mm-ferrari-geadc2c7b4701",
             "07aa9327f725288a5df5aebc33ea4b151c27d97d3b850279947ddddf3dd8ddec"),
        )
        for base in bases:
            self.assertEqual(rmdeploy.target_setting("RM_STOCK_BASE_OS", base), base)
            kernel, quill = rmdeploy.REVIEWED_STOCK_BASELINES[base]
            self.assertRegex(kernel, r"^6\.12\.49\+git-imx8mm-ferrari-g[0-9a-f]{12}$")
            self.assertRegex(quill, r"^[0-9a-f]{64}$")

    def test_ssh_transport_accepts_only_existing_absolute_explicit_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            identity = root / "identity"
            known_hosts = root / "known_hosts"
            identity.write_text("test identity")
            known_hosts.write_text("test host key")
            with mock.patch.dict(os.environ, {
                    "RMDEPLOY_SSH_IDENTITY": str(identity),
                    "RMDEPLOY_SSH_KNOWN_HOSTS": str(known_hosts),
            }, clear=False):
                command = rmdeploy.ssh_base("root@10.11.99.1")
                copy_command = rmdeploy.scp_base("root@10.11.99.1")
            self.assertIn(str(identity), command)
            self.assertIn(f"UserKnownHostsFile={known_hosts}", command)
            self.assertEqual(command[-2:], ["--", "root@10.11.99.1"])
            self.assertIn(str(identity), copy_command)
            self.assertIn(f"UserKnownHostsFile={known_hosts}", copy_command)
            self.assertEqual(copy_command[:3], ["scp", "-q", "-O"])
            self.assertNotIn("-T", copy_command)

        for name in ("RMDEPLOY_SSH_IDENTITY", "RMDEPLOY_SSH_KNOWN_HOSTS"):
            with self.subTest(name=name), mock.patch.dict(
                    os.environ, {name: "relative-or-missing"}, clear=False):
                with self.assertRaisesRegex(rmdeploy.DeploymentError, name):
                    rmdeploy.ssh_base("root@10.11.99.1")
                with self.assertRaisesRegex(rmdeploy.DeploymentError, name):
                    rmdeploy.scp_base("root@10.11.99.1")

    def test_asset_cli_defaults_to_the_target_runtime_channel(self):
        arguments = rmdeploy.parser().parse_args([
            "install-assets", "--inventory", "inventory.json",
            "--rootfs", "rootfs.squashfs", "--overlay", "overlay.squashfs",
            "--data", "data.ext4",
        ])
        self.assertEqual(arguments.channel, rmdeploy.DEFAULT_RUNTIME_CHANNEL)
        self.assertEqual(arguments.channel, "android13")
        self.assertEqual(rmdeploy.ANDROID_DATA_BYTES, 8_589_934_592)

    def test_boot_ack_uses_commands_present_in_stock_root(self):
        script_path = (pathlib.Path(__file__).resolve().parents[2] / "packaging" / "rootfs" /
                       "usr" / "lib" / "remarkable-android" / "ack-android-boot")
        script = script_path.read_text()
        self.assertNotRegex(script, r"(?m)^\s*install\s")
        self.assertIn('mkdir -p "$boot_success_dir"', script)
        self.assertIn(': > "$boot_success_dir/boot-success"', script)
        syntax = subprocess.run(["bash", "-n"], input=script, text=True,
                                capture_output=True, check=False)
        self.assertEqual(syntax.returncode, 0, syntax.stderr)

    def test_device_smoke_test_does_not_depend_on_findmnt(self):
        script_path = (pathlib.Path(__file__).resolve().parents[2] / "packaging" / "rootfs" /
                       "usr" / "lib" / "remarkable-android" / "device-smoke-test")
        script = script_path.read_text()
        self.assertIn("/proc/self/mountinfo", script)
        self.assertIn("/sys/class/block/$block_name/dev", script)
        self.assertNotIn("findmnt", script)
        syntax = subprocess.run(["bash", "-n"], input=script, text=True,
                                capture_output=True, check=False)
        self.assertEqual(syntax.returncode, 0, syntax.stderr)

    def test_valid_stock_inventory(self):
        inventory = valid_inventory()
        inventory.validate_stock_preflight()
        self.assertEqual(inventory.stock_slot, "b")
        self.assertEqual(inventory.android_slot, "a")
        self.assertEqual(inventory.root_device("a"), "/dev/mmcblk0p2")

    def test_inventory_probe_uses_kernel_mountinfo_without_findmnt(self):
        self.assertIn("/proc/self/mountinfo", rmdeploy.INVENTORY_SCRIPT)
        self.assertNotIn("findmnt", rmdeploy.INVENTORY_SCRIPT)
        self.assertNotIn("blockdev", rmdeploy.INVENTORY_SCRIPT)
        self.assertIn("df -Pk /home", rmdeploy.INVENTORY_SCRIPT)
        syntax = subprocess.run(["sh", "-n"], input=rmdeploy.INVENTORY_SCRIPT,
                                text=True, capture_output=True, check=False)
        self.assertEqual(syntax.returncode, 0, syntax.stderr)

    def test_inventory_and_prepare_probe_preboot_hazards(self):
        for expected in ("boot_part", "boot_flow", "swu_status", "swu_applied", "AutoUpdate",
                         "xovi-boot.service", ".xovi-boot/disable"):
            self.assertIn(expected, rmdeploy.INVENTORY_SCRIPT)
        for expected in ("ResetStatus", "AutoUpdate=false", ".xovi-boot/disable",
                         "rm-apply-ota.service", "mask --runtime", "swu_status\"\n",
                         "printf '0\\n' > \"$lpgpr_dir/swu_status\"",
                         "restart update-engine.service"):
            self.assertIn(expected, rmdeploy.PREPARE_STOCK_SCRIPT)
        syntax = subprocess.run(["sh", "-n"], input=rmdeploy.PREPARE_STOCK_SCRIPT,
                                text=True, capture_output=True, check=False)
        self.assertEqual(syntax.returncode, 0, syntax.stderr)

    def test_inventory_parser_names_an_empty_integer(self):
        values = {key: str(value) for key, value in dataclasses.asdict(valid_inventory()).items()
                  if key not in ("host", "captured_at", "runtime_commands")}
        values.update(root_read_only="yes", root_a_mounted="no", root_b_mounted="yes",
                      android_host="no", root_a_bytes="")
        for command in valid_inventory().runtime_commands:
            values[f"command_{command}"] = "yes"
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "root_a_bytes"):
            rmdeploy.Inventory.from_mapping("rm", values)

    def test_repeated_idle_preparation_keeps_the_updater_masked(self):
        start = rmdeploy.PREPARE_STOCK_SCRIPT.index("# A repeated preparation")
        end = rmdeploy.PREPARE_STOCK_SCRIPT.index("# These masks live only", start)
        transaction = rmdeploy.PREPARE_STOCK_SCRIPT[start:end]
        fixture = r'''
set -eu
initial_swu_status=0
readlink() { test "$MASKED" = yes && printf '/dev/null\n'; }
systemctl() {
    printf 'systemctl %s\n' "$*"
    case "$*" in '-q is-active update-engine.service') return 1 ;; esac
}
busctl() {
    printf 'busctl %s\n' "$*" >&2
    printf 'UPDATE_STATUS_IDLE\n'
}
'''
        for masked in ("yes", "no"):
            with self.subTest(masked=masked):
                result = subprocess.run(
                    ["sh", "-s"], input=fixture + transaction, text=True,
                    capture_output=True, env={**os.environ, "MASKED": masked},
                    check=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("restart update-engine.service" in result.stdout,
                                 masked == "no")
                self.assertEqual("ResetStatus" in result.stderr, masked == "no")
                self.assertNotIn("unmask", result.stdout)

    def test_saved_inventory_is_owner_only(self):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "inventory.json"
            rmdeploy.write_inventory(valid_inventory(), path)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)

    def test_device_identity_must_match_captured_ferrari_tree(self):
        valid_inventory(model="reMarkable Ferrari,").validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "Paper Pro/ferrari"):
            valid_inventory(model="reMarkable Paper Pro").validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "Paper Pro/ferrari"):
            valid_inventory(model="reMarkable Ferrari", compatible="fsl,imx8mq,").validate_stock_preflight()

    def test_stock_abi_must_match_captured_baseline(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "stock OS differs"):
            valid_inventory(os_version="3.28.0.0").validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "stock kernel differs"):
            valid_inventory(kernel_release="6.13.0").validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "Quill library differs"):
            valid_inventory(quill_library_sha256="0" * 64).validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "eMMC identity hash"):
            valid_inventory(mmc_cid_sha256="unknown").validate_stock_preflight()

    def test_every_reviewed_stock_baseline_is_accepted(self):
        # After an OTA the slot that stays stock can be an older release than the
        # base template the Android image was built from, so each reviewed
        # baseline must pass preflight on its own kernel and Quill library.
        for os_version, (kernel, quill) in rmdeploy.REVIEWED_STOCK_BASELINES.items():
            valid_inventory(os_version=os_version, kernel_release=kernel,
                            quill_library_sha256=quill).validate_stock_preflight()

    def test_reviewed_baselines_are_not_interchangeable(self):
        # A baseline's OS paired with another baseline's kernel is a mismatched
        # root, not a reviewed one.
        versions = sorted(rmdeploy.REVIEWED_STOCK_BASELINES)
        self.assertGreater(len(versions), 1)
        other_kernel = rmdeploy.REVIEWED_STOCK_BASELINES[versions[1]][0]
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "stock kernel differs"):
            valid_inventory(os_version=versions[0],
                            quill_library_sha256=rmdeploy.REVIEWED_STOCK_BASELINES[versions[0]][1],
                            kernel_release=other_kernel).validate_stock_preflight()

    def test_locked_device_is_rejected(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "developer-unlocked"):
            valid_inventory(secure_boot="locked").validate_stock_preflight()

    def test_mounted_inactive_slot_is_rejected(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "inactive root slot is mounted"):
            valid_inventory(root_a_mounted=True).validate_stock_preflight()

    def test_writable_stock_root_is_rejected(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "mounted read-only"):
            valid_inventory(root_read_only=False).validate_stock_preflight()

    def test_android_host_is_not_a_deployment_source(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "untouched stock"):
            valid_inventory(android_host=True).validate_stock_preflight()

    def test_low_power_is_rejected_unless_charging(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "below 50%"):
            valid_inventory(battery_capacity=30).validate_stock_preflight()
        valid_inventory(battery_capacity=30, battery_status="Charging").validate_stock_preflight()

    def test_exact_existing_android_storage_is_not_charged_twice(self):
        valid_inventory(
            home_free_bytes=5_000_000_000,
            reusable_android_data_channel="android13",
            reusable_android_data_bytes=rmdeploy.ANDROID_DATA_BYTES,
        ).validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "enough free space"):
            valid_inventory(
                home_free_bytes=5_000_000_000,
                reusable_android_data_channel="android13",
                reusable_android_data_bytes=1,
            ).validate_stock_preflight()

    def test_unacknowledged_stock_or_missing_runtime_tool_is_rejected(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "clean boot"):
            valid_inventory(root_b_errors=1).validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "wpa_cli"):
            valid_inventory(runtime_commands=("ip", "iptables", "modprobe", "mount", "sysctl",
                                              "systemctl", "dd", "sha256sum", "readlink",
                                              "stat")).validate_stock_preflight()

    def test_selector_and_update_state_must_be_well_formed(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "selector differs"):
            valid_inventory(selected_slot="a").validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "software-update boot state"):
            valid_inventory(swu_status=8).validate_stock_preflight()
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "boot flow"):
            valid_inventory(boot_flow="unknown").validate_stock_preflight()

    def test_boot_refuses_pending_ota_auto_update_or_xovi(self):
        with tempfile.TemporaryDirectory() as directory:
            _inventory, backup, image, slotctl = boot_prerequisites(
                pathlib.Path(directory))
            hazards = (
                (dict(swu_status=1), "pending stock OTA"),
                (dict(swu_applied=1), "pending stock OTA"),
                (dict(auto_update_enabled=True), "automatic stock updates"),
                (dict(xovi_kill_switch=False), "Xovi autostart"),
            )
            for changes, message in hazards:
                with self.subTest(changes=changes), self.assertRaisesRegex(
                        rmdeploy.DeploymentError, message):
                    rmdeploy.plan_boot(valid_inventory(root_a_bytes=4, root_b_bytes=4,
                                                       **changes),
                                       slotctl, image, backup, False, "")

    def test_boot_rechecks_preboot_hazards_immediately_before_selector_write(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, image, slotctl = boot_prerequisites(
                pathlib.Path(directory))
            slotctl_digest = rmdeploy.sha256_file(slotctl)
            image_digest = rmdeploy.sha256_file(image)
            confirmation = (f"boot-android:ferrari:b->a:{image_digest[:10]}:"
                            f"{slotctl_digest[:10]}")
            changed = dataclasses.replace(inventory, swu_status=1)
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=changed), \
                 mock.patch.object(rmdeploy.subprocess, "run") as run:
                with self.assertRaisesRegex(rmdeploy.DeploymentError, "pending stock OTA"):
                    rmdeploy.plan_boot(inventory, slotctl, image, backup,
                                       execute=True, confirmation=confirmation)
            run.assert_not_called()

    def test_prepare_stock_dry_run_never_calls_device(self):
        inventory = valid_inventory(swu_status=1, auto_update_enabled=True,
                                    xovi_kill_switch=False)
        with mock.patch.object(rmdeploy.subprocess, "run") as run:
            rmdeploy.prepare_stock(inventory, execute=False, confirmation="")
        run.assert_not_called()

    def test_prepare_stock_rejects_unknown_ota_states(self):
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "only handles"):
            rmdeploy.prepare_stock(valid_inventory(swu_status=2), False, "")
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "only handles"):
            rmdeploy.prepare_stock(valid_inventory(swu_applied=1), False, "")

    def test_prepare_stock_reports_the_actual_selected_slot(self):
        inventory = valid_inventory(
            root_source="/dev/mmcblk0p2", running_slot="a", selected_slot="a",
            root_a_mounted=True, root_b_mounted=False, xovi_autostart_present=False)
        prepared = subprocess.CompletedProcess(
            [], 0, stdout="RMPREPARE_STOCK_READY\n", stderr="")
        output = io.StringIO()
        with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
             mock.patch.object(rmdeploy.subprocess, "run", return_value=prepared), \
             contextlib.redirect_stdout(output):
            rmdeploy.prepare_stock(
                inventory, execute=True,
                confirmation="prepare-stock:ferrari:a:swu0->0:auto-update-off:xovi-off")
        self.assertIn("slot a still selected", output.getvalue())
        self.assertNotIn("B still selected", output.getvalue())

    def test_enter_fastboot_dry_run_never_calls_device(self):
        inventory = valid_inventory(root_a_errors=3)
        with mock.patch.object(rmdeploy.subprocess, "run") as run:
            rmdeploy.enter_fastboot(inventory, execute=False, confirmation="")
        run.assert_not_called()

    def test_enter_fastboot_rechecks_state_and_never_changes_slot(self):
        inventory = valid_inventory(root_a_errors=3)
        queued = subprocess.CompletedProcess(
            [], 0, stdout="RMDEPLOY_FASTBOOT_QUEUED\n", stderr="")
        confirmation = "enter-fastboot:ferrari:b:selector-unchanged"
        output = io.StringIO()
        with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
             mock.patch.object(rmdeploy.subprocess, "run", return_value=queued) as run, \
             contextlib.redirect_stdout(output):
            rmdeploy.enter_fastboot(inventory, execute=True, confirmation=confirmation)
        self.assertIn("Stock slot b remains selected", output.getvalue())
        remote_command = run.call_args.args[0][-1]
        self.assertIn("command -v reboot", remote_command)
        self.assertIn('"$reboot_bin" bootloader', remote_command)
        self.assertNotIn("systemctl --no-block reboot bootloader", remote_command)
        self.assertIn("RMDEPLOY_FASTBOOT_QUEUED", remote_command)
        self.assertIn("boot_part", remote_command)
        self.assertNotIn("rm-slotctl", remote_command)
        self.assertNotIn("printf '0\\n'", remote_command)
        self.assertNotIn("set_active", remote_command)

    def test_enter_fastboot_rejects_preboot_hazards(self):
        for changes, message in (
                (dict(swu_status=1), "pending stock OTA"),
                (dict(auto_update_enabled=True), "automatic stock updates"),
                (dict(xovi_kill_switch=False), "Xovi autostart")):
            with self.subTest(changes=changes), self.assertRaisesRegex(
                    rmdeploy.DeploymentError, message):
                rmdeploy.enter_fastboot(valid_inventory(**changes), False, "")

    def test_enter_fastboot_remote_script_is_posix_shell(self):
        syntax = subprocess.run(["sh", "-n"], input=rmdeploy.FASTBOOT_REBOOT_SCRIPT,
                                text=True, capture_output=True, check=False)
        self.assertEqual(syntax.returncode, 0, syntax.stderr)

    def test_running_root_can_never_be_write_target(self):
        inventory = valid_inventory()
        with tempfile.TemporaryDirectory() as directory:
            image = pathlib.Path(directory) / "root.img"
            image.touch()
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "mounted stock root"):
                rmdeploy.write_remote_partition(inventory, image, inventory.root_source)

    def test_dry_run_never_calls_device(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, image, slotctl = boot_prerequisites(
                pathlib.Path(directory))
            with mock.patch.object(rmdeploy.subprocess, "run") as run:
                rmdeploy.plan_boot(inventory, slotctl, image, backup,
                                   execute=False, confirmation="")
            run.assert_not_called()

    def test_hotpatched_root_identity_is_explicit_and_exact(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, image, slotctl = boot_prerequisites(pathlib.Path(directory))
            installed_hash = "a" * 64
            with mock.patch.object(rmdeploy.subprocess, "run") as run, \
                 mock.patch("builtins.print") as output:
                rmdeploy.plan_boot(inventory, slotctl, image, backup, False, "",
                                   installed_hash)
            run.assert_not_called()
            rendered = "\n".join(str(call.args[0]) for call in output.call_args_list)
            self.assertIn(installed_hash[:10], rendered)
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "64 lowercase hex"):
                rmdeploy.plan_boot(inventory, slotctl, image, backup, False, "", "ABC")

    def test_boot_command_restores_running_stock_if_reboot_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, image, slotctl = boot_prerequisites(
                pathlib.Path(directory))
            slotctl_digest = rmdeploy.sha256_file(slotctl)
            image_digest = rmdeploy.sha256_file(image)
            confirmation = (f"boot-android:ferrari:b->a:{image_digest[:10]}:"
                            f"{slotctl_digest[:10]}")
            hashed = subprocess.CompletedProcess([], 0, stdout=f"{image_digest}  root_a\n")
            completed = subprocess.CompletedProcess([], 0, stdout="", stderr="")
            queued = subprocess.CompletedProcess(
                [], 0, stdout="RMDEPLOY_REBOOT_QUEUED\n", stderr="")
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
                 mock.patch.object(rmdeploy.subprocess, "run",
                                   side_effect=[hashed, completed, queued]) as run:
                rmdeploy.plan_boot(inventory, slotctl, image, backup,
                                   execute=True, confirmation=confirmation)
            remote_command = run.call_args_list[-1].args[0][-1]
            self.assertIn("trap rollback EXIT HUP INT TERM", remote_command)
            self.assertIn("systemctl --no-block reboot", remote_command)
            self.assertIn("rm-slotctl restore-running", remote_command)
            self.assertIn("ferrari:restore-running:a->b", remote_command)
            self.assertIn("RMDEPLOY_REBOOT_QUEUED", remote_command)
            self.assertIn("sleep 45", remote_command)
            self.assertIn("boot_flow_path", remote_command)
            self.assertIn("regular", remote_command)
            self.assertIn("systemctl stop xochitl.service", remote_command)
            self.assertIn("systemctl mask --runtime", remote_command)
            self.assertIn("systemctl unmask --runtime", remote_command)
            self.assertIn("2\\n", remote_command)
            self.assertIn("counter_armed=1", remote_command)
            self.assertIn("original_error_count", remote_command)

    def test_boot_transaction_trap_restores_selector_when_reboot_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            tool = root / "rm-slotctl"
            log = root / "slotctl.log"
            tool.write_text("#!/bin/sh\nprintf '%s\\n' \"$1\" >> \"$RM_SLOTCTL_TEST_LOG\"\n")
            tool.chmod(0o700)
            systemctl = root / "systemctl"
            systemctl.write_text(
                "#!/bin/sh\n"
                "case \"$1:$2\" in\n"
                "  mask:--runtime|unmask:--runtime|stop:xochitl.service|"
                "start:xochitl.service) exit 0 ;;\n"
                "  -q:is-active|--no-block:reboot) exit 1 ;;\n"
                "  *) exit 0 ;;\n"
                "esac\n")
            systemctl.chmod(0o700)
            root_state = root / "root_part"
            root_state.write_text("b\n")
            error_count = root / "roota_errcnt"
            error_count.write_text("1\n")
            boot_flow = root / "boot_flow"
            boot_flow.write_text("falcon\n")
            staged_tool = pathlib.Path("/tmp/rm-slotctl")
            previous = staged_tool.read_bytes() if staged_tool.exists() else None
            previous_mode = stat.S_IMODE(staged_tool.stat().st_mode) if staged_tool.exists() else None
            try:
                staged_tool.write_bytes(tool.read_bytes())
                staged_tool.chmod(0o700)
                environment = dict(os.environ)
                environment["PATH"] = f"{root}:/usr/bin:/bin"
                environment["RM_SLOTCTL_TEST_LOG"] = str(log)
                result = subprocess.run([
                    "sh", "-c", rmdeploy.BOOT_TRANSACTION_SCRIPT, "rmdeploy",
                    "/dev/mmcblk0", str(root_state), "b", "a", "select", str(error_count),
                    rmdeploy.sha256_file(staged_tool), "restore", str(boot_flow),
                ], env=environment, capture_output=True, text=True, check=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(log.read_text().splitlines(), ["select", "restore-running"])
                self.assertEqual(error_count.read_text(), "1\n")
                self.assertEqual(boot_flow.read_text(), "regular\n")
            finally:
                if previous is None:
                    staged_tool.unlink(missing_ok=True)
                else:
                    staged_tool.write_bytes(previous)
                    staged_tool.chmod(previous_mode)

    def test_boot_disconnect_without_queued_marker_is_not_success(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, image, slotctl = boot_prerequisites(
                pathlib.Path(directory))
            slotctl_digest = rmdeploy.sha256_file(slotctl)
            image_digest = rmdeploy.sha256_file(image)
            confirmation = (f"boot-android:ferrari:b->a:{image_digest[:10]}:"
                            f"{slotctl_digest[:10]}")
            hashed = subprocess.CompletedProcess([], 0, stdout=f"{image_digest}  root_a\n")
            copied = subprocess.CompletedProcess([], 0, stdout="", stderr="")
            disconnected = subprocess.CompletedProcess([], 255, stdout="", stderr="lost")
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
                 mock.patch.object(rmdeploy.subprocess, "run",
                                   side_effect=[hashed, copied, disconnected]):
                with self.assertRaisesRegex(rmdeploy.DeploymentError, "selector state is uncertain"):
                    rmdeploy.plan_boot(inventory, slotctl, image, backup,
                                       execute=True, confirmation=confirmation)

    def test_inventory_parser_rejects_mismatch(self):
        values = {key: str(value) for key, value in dataclasses.asdict(valid_inventory()).items()
                  if key not in ("host", "captured_at")}
        values.update(root_read_only="yes", root_a_mounted="no", root_b_mounted="yes",
                      android_host="no")
        for command in valid_inventory().runtime_commands:
            values[f"command_{command}"] = "yes"
        values.pop("runtime_commands")
        inventory = rmdeploy.Inventory.from_mapping("rm", values)
        inventory.validate_stock_preflight()
        values["running_slot"] = "a"
        with self.assertRaisesRegex(rmdeploy.DeploymentError, "disagree"):
            rmdeploy.Inventory.from_mapping("rm", values).validate_stock_preflight()

    def test_restore_uses_matching_hashed_inactive_backup(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, _android, _slotctl = boot_prerequisites(
                pathlib.Path(directory))
            image = backup / "root_a.img"
            self.assertEqual(rmdeploy.verified_backup_image(inventory, backup), image)
            rmdeploy.restore_inactive(inventory, backup, execute=False, confirmation="")

    def test_backup_is_bound_to_exact_emmc_and_stock_baseline(self):
        with tempfile.TemporaryDirectory() as directory:
            inventory, backup, _android, _slotctl = boot_prerequisites(
                pathlib.Path(directory))
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "exact device/root baseline"):
                rmdeploy.verified_backup_set(
                    dataclasses.replace(inventory, mmc_cid_sha256="2" * 64), backup)
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "exact device/root baseline"):
                rmdeploy.verified_backup_set(
                    dataclasses.replace(inventory, running_slot="a", root_source="/dev/mmcblk0p2",
                                        root_a_mounted=True, root_b_mounted=False), backup)

    def test_fresh_device_identity_must_match_before_any_write(self):
        saved = valid_inventory()
        replacement = dataclasses.replace(saved, mmc_cid_sha256="2" * 64)
        with mock.patch.object(rmdeploy, "collect_inventory", return_value=replacement):
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "mmc_cid_sha256"):
                rmdeploy.refresh_bound_inventory(saved)

    def test_backup_refreshes_device_binding_before_reading_roots(self):
        inventory = valid_inventory(root_a_bytes=4, root_b_bytes=4)
        with tempfile.TemporaryDirectory() as directory:
            destination = pathlib.Path(directory) / "backup"
            confirmation = f"backup:{inventory.host}:{inventory.stock_slot}"

            def capture(_host, _device, output, _size):
                output.write_bytes(b"root")

            with mock.patch.object(rmdeploy, "collect_inventory", return_value=inventory), \
                 mock.patch.object(rmdeploy, "stream_remote_to_file", side_effect=capture) as stream:
                rmdeploy.backup_roots(inventory, destination, execute=True,
                                      confirmation=confirmation)
            self.assertEqual(stream.call_count, 2)
            captured = rmdeploy.Inventory(**json.loads((destination / "inventory.json").read_text()))
            self.assertEqual(captured.mmc_cid_sha256, inventory.mmc_cid_sha256)

    def test_partition_dd_commands_are_busybox_compatible(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            backup = root / "root_a.img"
            process = mock.Mock()
            process.wait.return_value = 0
            with mock.patch.object(rmdeploy.subprocess, "Popen", return_value=process) as popen:
                rmdeploy.stream_remote_to_file("root@10.11.99.1", "/dev/mmcblk0p2",
                                               backup, 0)
            read_command = popen.call_args.args[0]
            self.assertIn("iflag=fullblock", read_command)
            self.assertNotIn("status=none", read_command)

            image = root / "android.img"
            image.write_bytes(b"port")
            inventory = valid_inventory(root_a_bytes=4, root_b_bytes=4)
            digest = rmdeploy.sha256_file(image)
            hashed = subprocess.CompletedProcess([], 0, stdout=f"{digest}  /dev/mmcblk0p2\n")
            with mock.patch.object(rmdeploy.subprocess, "Popen", return_value=process) as popen, \
                 mock.patch.object(rmdeploy.subprocess, "run", return_value=hashed):
                rmdeploy.write_remote_partition(inventory, image, "/dev/mmcblk0p2")
            write_command = popen.call_args.args[0]
            self.assertIn("conv=fsync,notrunc", write_command)
            self.assertNotIn("status=none", write_command)

    def test_artifact_sidecar_is_required_and_exact(self):
        with tempfile.TemporaryDirectory() as directory:
            artifact = pathlib.Path(directory) / "image.bin"
            artifact.write_bytes(b"verified artifact")
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "sidecar"):
                rmdeploy.verify_sidecar(artifact)
            digest = rmdeploy.sha256_file(artifact)
            artifact.with_name("image.bin.sha256").write_text(f"{digest}  image.bin\n")
            self.assertEqual(rmdeploy.verify_sidecar(artifact), digest)
            artifact.write_bytes(b"changed")
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "checksum mismatch"):
                rmdeploy.verify_sidecar(artifact)

    def test_asset_install_never_replaces_existing_android_data(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            rootfs = write_hashed(root / "rootfs.squashfs", b"root")
            overlay = write_hashed(root / "overlay.squashfs", b"overlay")
            data = write_hashed(root / "data.ext4", b"persistent")
            hashes = [rmdeploy.sha256_file(path) for path in (rootfs, overlay, data)]
            confirmation = f"install-assets:{hashes[0][:10]}:{hashes[1][:10]}:{hashes[2][:10]}"
            completed = subprocess.CompletedProcess([], 0, stdout="", stderr="")
            missing = subprocess.CompletedProcess([], 0, stdout="MISSING\n", stderr="")
            changed = subprocess.CompletedProcess([], 0, stdout="0" * 64 + "\n", stderr="")
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=valid_inventory()), \
                 mock.patch.object(rmdeploy.subprocess, "run",
                                   side_effect=[completed, missing, missing, changed]) as run:
                with self.assertRaisesRegex(rmdeploy.DeploymentError,
                                            "refusing to overwrite.*data image"):
                    rmdeploy.install_assets(valid_inventory(), rootfs, overlay, data,
                                            execute=True, confirmation=confirmation)
            self.assertFalse(any(call.args[0][0] == "scp" for call in run.call_args_list))

    def test_asset_upgrade_validates_and_preserves_existing_android_data(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            rootfs = write_hashed(root / "rootfs.squashfs", b"root")
            overlay = write_hashed(root / "overlay.squashfs", b"overlay")
            data = write_hashed(root / "data.ext4", b"seed")
            hashes = [rmdeploy.sha256_file(path) for path in (rootfs, overlay, data)]
            confirmation = (f"install-assets:{hashes[0][:10]}:{hashes[1][:10]}:"
                            f"{hashes[2][:10]}:channel-android13:preserve-data")
            completed = subprocess.CompletedProcess([], 0, stdout="", stderr="")
            current_rootfs = subprocess.CompletedProcess(
                [], 0, stdout=hashes[0] + "\n", stderr="")
            changed = subprocess.CompletedProcess([], 0, stdout="0" * 64 + "\n", stderr="")
            results = [completed, current_rootfs, changed, changed, completed,
                       completed, completed]
            with mock.patch.object(rmdeploy, "collect_inventory", return_value=valid_inventory()), \
                 mock.patch.object(rmdeploy.subprocess, "run", side_effect=results) as run:
                rmdeploy.install_assets(
                    valid_inventory(), rootfs, overlay, data, execute=True,
                    confirmation=confirmation, preserve_existing_data=True,
                    channel="android13")
            copies = [call.args[0] for call in run.call_args_list
                      if call.args[0][0] == "scp"]
            self.assertEqual(len(copies), 1)
            self.assertEqual(copies[0][-2], str(overlay))
            validation = run.call_args_list[4].args[0][-1]
            self.assertIn("e2fsck -fn", validation)
            self.assertIn(str(rmdeploy.ANDROID_DATA_BYTES), validation)
            prepare = run.call_args_list[0].args[0][-1]
            self.assertIn("remarkable-android/android13", prepare)

    def test_asset_install_rejects_unsafe_runtime_channel(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            rootfs = write_hashed(root / "rootfs.squashfs", b"root")
            overlay = write_hashed(root / "overlay.squashfs", b"overlay")
            data = write_hashed(root / "data.ext4", b"seed")
            with self.assertRaisesRegex(rmdeploy.DeploymentError, "runtime channel"):
                rmdeploy.install_assets(valid_inventory(), rootfs, overlay, data,
                                        execute=False, confirmation="", channel="../android13")


if __name__ == "__main__":
    unittest.main()
