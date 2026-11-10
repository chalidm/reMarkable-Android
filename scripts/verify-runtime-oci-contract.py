#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Verify that the OCI sandbox can start the exact packaged Android image.

Android init applies each service's requested capability set before exec.  A
capability missing from the container bounding set therefore turns an ordinary
service declaration into a restart loop; for zygote/system_server it prevents
the UI from ever replacing the host boot splash.  This check reads the init RC
files from the release squashfs images themselves, after applying the device
overlay with the same last-writer-wins rule as the runtime root, and compares
their non-charger capability contract with every OCI capability set.

The Android charger class is deliberately excluded.  Charging and power-off
handling belong to the reMarkable host; the Android container is never booted
in charger mode and does not receive CAP_SYS_BOOT.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import tempfile


INIT_PATHS = (
    "system/etc/init",
    "vendor/etc/init",
    "product/etc/init",
    "system_ext/etc/init",
)
CAPABILITY_SCOPES = (
    "bounding",
    "effective",
    "inheritable",
    "permitted",
    "ambient",
)


class ContractError(RuntimeError):
    pass


def extract_init(image: pathlib.Path, destination: pathlib.Path) -> None:
    result = subprocess.run(
        [
            "unsquashfs",
            "-no-progress",
            "-no-xattrs",
            "-d",
            str(destination),
            str(image),
            *INIT_PATHS,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        raise ContractError(
            f"could not extract packaged Android init policy from {image}:\n"
            f"{result.stdout.rstrip()}"
        )


def service_capabilities(root: pathlib.Path) -> tuple[set[str], dict[str, set[str]]]:
    required: set[str] = set()
    origins: dict[str, set[str]] = {}

    service_name: str | None = None
    service_class = ""
    service_caps: set[str] = set()
    service_source = ""

    def finish_service() -> None:
        nonlocal service_name, service_class, service_caps, service_source
        if service_name is not None and service_class != "charger":
            for capability in service_caps:
                required.add(capability)
                origins.setdefault(capability, set()).add(
                    f"{service_name} ({service_source})"
                )
        service_name = None
        service_class = ""
        service_caps = set()
        service_source = ""

    for rc in sorted(root.rglob("*.rc")):
        relative = rc.relative_to(root).as_posix()
        for line in rc.read_text(encoding="utf-8", errors="strict").splitlines():
            match = re.match(r"^service\s+(\S+)", line)
            if match:
                finish_service()
                service_name = match.group(1)
                service_source = relative
                continue
            if re.match(r"^(?:on|import)\s", line):
                finish_service()
                continue
            if service_name is None or not line[:1].isspace():
                continue
            fields = line.strip().split()
            if not fields:
                continue
            if fields[0] == "class" and "charger" in fields[1:]:
                service_class = "charger"
            elif fields[0] == "capabilities":
                service_caps.update(f"CAP_{name}" for name in fields[1:])
        finish_service()

    return required, origins


def denied_syscalls(config: dict) -> set[str]:
    return {
        name
        for entry in config.get("linux", {}).get("seccomp", {}).get("syscalls", [])
        if entry.get("action") != "SCMP_ACT_ALLOW"
        for name in entry.get("names", [])
    }


def verify(rootfs: pathlib.Path, overlay: pathlib.Path, config_path: pathlib.Path) -> None:
    for path in (rootfs, overlay, config_path):
        if not path.is_file():
            raise ContractError(f"required contract input is missing: {path}")

    with tempfile.TemporaryDirectory(prefix="rm-android-oci-contract-") as temporary:
        temporary_root = pathlib.Path(temporary)
        base = temporary_root / "base"
        device = temporary_root / "overlay"
        merged = temporary_root / "merged"
        extract_init(rootfs, base)
        extract_init(overlay, device)
        shutil.copytree(base, merged, symlinks=True)
        shutil.copytree(device, merged, symlinks=True, dirs_exist_ok=True)
        required, origins = service_capabilities(merged)

    config = json.loads(config_path.read_text(encoding="utf-8"))
    configured = config.get("process", {}).get("capabilities", {})
    failures: list[str] = []
    for scope in CAPABILITY_SCOPES:
        available = set(configured.get(scope, []))
        missing = sorted(required - available)
        if missing:
            details = "; ".join(
                f"{cap}: {', '.join(sorted(origins[cap]))}" for cap in missing
            )
            failures.append(f"{scope} misses {', '.join(missing)} ({details})")

    # logd calls klogctl() during every normal start; bionic implements that as
    # the syslog syscall.  Denying it while granting CAP_SYSLOG leaves logd in
    # an init restart loop before Android can report boot completion.
    if "CAP_SYSLOG" in required and "syslog" in denied_syscalls(config):
        failures.append("seccomp denies syslog, which packaged logd calls via klogctl")

    if failures:
        raise ContractError("OCI/Android startup contract failed:\n- " + "\n- ".join(failures))

    print(
        "OK       packaged Android init/OCI startup contract "
        f"({len(required)} capabilities across {len(CAPABILITY_SCOPES)} scopes)"
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--rootfs", required=True, type=pathlib.Path)
    parser.add_argument("--overlay", required=True, type=pathlib.Path)
    parser.add_argument("--config", required=True, type=pathlib.Path)
    arguments = parser.parse_args()
    try:
        verify(arguments.rootfs, arguments.overlay, arguments.config)
    except (ContractError, json.JSONDecodeError, OSError) as error:
        print(f"INVALID  {error}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
