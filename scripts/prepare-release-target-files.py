#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Apply the established runtime layout BEFORE AOSP release signing.

The development runtime is a pruned reDroid base plus an integration overlay.
A complete source build includes the replacements, but does not install all
of them under the active filenames. Shape the unsigned target-files tree with
the same reviewed subtraction and configuration, then let releasetools rebuild
and sign both images. Never modify an already signed image or an APK/APEX.
"""

from __future__ import annotations

import argparse
import copy
import pathlib
import shutil
import stat
import subprocess
import zipfile


VENDOR_SOURCE = "android/vendor/remarkable/ferrari/"
SOURCE_FILES = {
    "VENDOR/etc/init/android.hardware.wifi@1.0-service.rc": "wifi/android.hardware.wifi@1.0-service.disabled.rc",
    "VENDOR/etc/vintf/manifest/android.hardware.wifi@1.0-service.xml": "wifi/android.hardware.wifi@1.0-service.empty.xml",
    "VENDOR/etc/wifi/wpa_supplicant.conf": "wifi/wpa_supplicant.conf",
    "VENDOR/etc/init/init.ferrari.wifi.rc": "wifi/init.ferrari.wifi.rc",
    "VENDOR/etc/init/android.hardware.bluetooth@1.1-service.sim.rc": "bluetooth/android.hardware.bluetooth@1.1-service.sim.disabled.rc",
    "VENDOR/etc/audio_policy_configuration.xml": "audio/audio_policy_configuration.xml",
    "VENDOR/etc/init/init.ferrari.boot.rc": "bootanimation/init.ferrari.boot.rc",
    "SYSTEM/bin/extra_free_kbytes.sh": "init/extra_free_kbytes.sh",
    "SYSTEM/product/overlay/config/config.xml": "overlay/product-config/config.xml",
}
MESA_FILES = {
    "VENDOR/lib64/egl/libEGL_mesa.so.1.0.0": "VENDOR/lib64/egl/libEGL_mesa_rm_preserved.so",
    "VENDOR/lib64/dri/libgallium_dri.so": "VENDOR/lib64/dri/libgallium_dri_rm_preserved.so",
    "VENDOR/lib64/libglapi.so.0": "VENDOR/lib64/libglapi_rm_preserved.so",
    "VENDOR/lib64/egl/libGLESv1_CM_mesa.so": "VENDOR/lib64/egl/libGLESv1_CM_mesa_rm_preserved.so",
    "VENDOR/lib64/egl/libGLESv2_mesa.so": "VENDOR/lib64/egl/libGLESv2_mesa_rm_preserved.so",
}
MESA_LINKS = {
    "VENDOR/lib64/egl/libEGL_mesa.so": "libEGL_mesa.so.1.0.0",
    "VENDOR/lib64/egl/libEGL_mesa.so.1": "libEGL_mesa.so.1.0.0",
}
# These entries in the base-prune manifest are supplied by the overlay in a
# development build. In a full build they already ARE the rebuilt versions.
KEEP_REBUILT = (
    "system/system_ext/priv-app/SystemUI/",
    "system/system_ext/priv-app/Launcher3QuickStep/",
    "vendor/lib64/libhwc2on1adapter.so",
)
PROPERTIES = {
    "ro.bt.bdaddr_path": "/dev/remarkable/bt-bdaddr",
    "bluetooth.profile.hid.host.enabled": "true",
    "bluetooth.profile.gatt.enabled": "true",
    "dalvik.vm.dex2oat64.enabled": "true",
    "ro.lmk.kill_heaviest_task": "true",
    "ro.lmk.use_psi": "true",
    "ro.lmk.cgroup_memsw_kill_percentage": "90",
    "ro.lmk.cgroup_memsw_recovery_percentage": "85",
    "ro.lmk.cgroup_memsw_kill_interval_ms": "1000",
    "ro.lmk.cgroup_memsw_kill_backoff_max_ms": "8000",
    "ro.lmk.cgroup_memsw_sample_interval_ms": "100",
}
MODELS = {"ferrari": "reMarkable Android", "chiappa": "reMarkable Android"}


def runtime_path(name: str) -> str:
    partition, relative = name.split("/", 1)
    return partition.lower() + "/" + relative


def prune_paths(root: pathlib.Path) -> list[str]:
    lines = (root / "manifests/redroid-base-prune-ferrari.txt").read_text().splitlines()
    entries = [line.strip() for line in lines if line.strip() and not line.startswith("#")]
    for entry in entries:
        path = pathlib.PurePosixPath(entry)
        if path.is_absolute() or ".." in path.parts or path.parts[0] not in {"system", "vendor"}:
            raise ValueError("unsafe runtime prune entry")
    return [entry for entry in entries if entry not in KEEP_REBUILT]


def matches(path: str, entries: list[str]) -> bool:
    return any(path == entry.rstrip("/") or path.startswith(entry.rstrip("/") + "/")
               for entry in entries)


def properties(data: bytes) -> dict[str, str]:
    result = {}
    for line in data.decode("utf-8").splitlines():
        key, separator, value = line.partition("=")
        if separator and not key.startswith("#"):
            if key in result:
                raise ValueError(f"duplicate runtime property: {key}")
            result[key] = value
    return result


def target_setting(root: pathlib.Path, target: str, key: str) -> str:
    values = [line.partition("=")[2].strip().strip("'\"")
              for line in (root / f"config/targets/{target}.env").read_text().splitlines()
              if line.partition("=")[0] == key]
    if len(values) != 1 or not values[0]:
        raise ValueError(f"target configuration must define {key} once")
    return values[0]


def required_properties(root: pathlib.Path, target: str) -> dict[str, str]:
    multiplier = target_setting(root, target, "RM_ANDROID_HW_TIMEOUT_MULTIPLIER")
    if not multiplier.isdigit() or not 1 <= int(multiplier) <= 10:
        raise ValueError("unsupported hardware timeout multiplier")
    return {**PROPERTIES, "ro.product.model": MODELS[target],
            "ro.hw_timeout_multiplier": multiplier}


def source_bytes(root: pathlib.Path, target: str) -> dict[str, bytes]:
    files = {name: (root / VENDOR_SOURCE / relative).read_bytes()
             for name, relative in SOURCE_FILES.items()}
    splash = root / f"android/vendor/remarkable/{target}/bootanimation/bootanimation.zip"
    files["SYSTEM/product/media/bootanimation.zip"] = splash.read_bytes()
    return files


def prepare(root: pathlib.Path, target: str, source: pathlib.Path, output: pathlib.Path) -> None:
    if output.exists() or source.resolve() == output.resolve():
        raise ValueError("refusing to overwrite target-files")
    replacements = source_bytes(root, target)
    links = MESA_LINKS if target == "ferrari" else {}
    removed = prune_paths(root)
    with zipfile.ZipFile(source) as original:
        names = original.namelist()
        if len(names) != len(set(names)):
            raise ValueError("duplicate target-files members")
        for name in names:
            path = pathlib.PurePosixPath(name)
            if path.is_absolute() or ".." in path.parts:
                raise ValueError("unsafe target-files member")
        vendor_properties = properties(original.read("VENDOR/build.prop"))
        if vendor_properties.get("ro.hardware.hwcomposer") != target:
            raise ValueError("target-files belongs to another tablet")
        if vendor_properties.get("ro.product.vendor.model") != MODELS[target]:
            raise ValueError("target-files has the wrong product identity")
        expected = required_properties(root, target)
        # Build identity, release tags, geometry and the selected renderer stay
        # untouched. Only the previously overlay-only defaults are added.
        lines = [line for line in original.read("VENDOR/build.prop").decode().splitlines()
                 if line.partition("=")[0] not in expected]
        lines += [f"{key}={value}" for key, value in expected.items()]
        replacements["VENDOR/build.prop"] = ("\n".join(lines) + "\n").encode()
        if target == "ferrari":
            for destination, built in MESA_FILES.items():
                info = original.getinfo(built)
                if not stat.S_ISREG(info.external_attr >> 16):
                    raise ValueError(f"Mesa build input is not a regular file: {built}")
                replacements[destination] = original.read(built)
        elif any("_rm_preserved.so" in name or "gralloc.ferrari_gbm.so" in name for name in names):
            raise ValueError("GPU-only modules leaked into the Move product")

        directories = set()
        for name in (*replacements, *links):
            for parent in pathlib.PurePosixPath(name).parents:
                if str(parent) == ".":
                    break
                if str(parent) in names:
                    raise ValueError(f"replacement parent is not a directory: {parent}")
                directory = str(parent) + "/"
                if directory not in names:
                    directories.add(directory)

        # Supply numeric ownership, modes and labels for new files as well as
        # replacements. Releasetools reads these when rebuilding ext4 images.
        for partition, metadata in (("SYSTEM", "META/filesystem_config.txt"),
                                    ("VENDOR", "META/vendor_filesystem_config.txt")):
            kept = []
            original_metadata = {}
            changed = {runtime_path(name) for name in (*replacements, *links)
                       if name.startswith(partition + "/")}
            for line in original.read(metadata).decode().splitlines():
                fields = line.split()
                if fields:
                    original_metadata[fields[0]] = fields
                if fields and fields[0] not in changed and not matches(fields[0], removed):
                    kept.append(line)
            for name in sorted(changed):
                is_link = name in {runtime_path(link) for link in links}
                mode = "777" if is_link else "755" if name == "system/bin/extra_free_kbytes.sh" else "644"
                # Preserve service-specific SELinux labels, ownership and
                # capabilities; new EGL aliases use the existing active EGL
                # file's metadata, not a generic vendor-library label.
                template = name
                if name.startswith("vendor/lib64/egl/libEGL_mesa.so"):
                    template = "vendor/lib64/egl/libEGL_mesa.so"
                elif name == "vendor/etc/init/init.ferrari.boot.rc":
                    template = "vendor/etc/init/init.ferrari.wifi.rc"
                if template in original_metadata:
                    fields = list(original_metadata[template])
                    fields[0] = name
                    if is_link:
                        fields[3] = mode
                    kept.append(" ".join(fields))
                else:
                    label = "vendor_configs_file" if name.startswith("vendor/etc/") else "system_file"
                    kept.append(f"{name} 0 0 {mode} selabel=u:object_r:{label}:s0 capabilities=0x0")
            for directory in sorted(directories):
                if not directory.startswith(partition + "/") or directory == partition + "/":
                    continue
                name = runtime_path(directory).rstrip("/")
                if name in original_metadata:
                    continue
                label = "vendor_configs_file" if name.startswith("vendor/etc") else (
                    "vendor_file" if partition == "VENDOR" else "system_file")
                kept.append(f"{name} 0 0 755 selabel=u:object_r:{label}:s0 capabilities=0x0")
            replacements[metadata] = ("\n".join(kept) + "\n").encode()

        with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED, allowZip64=True) as prepared:
            for info in original.infolist():
                name = info.filename
                if name.startswith("IMAGES/") or name in replacements or name in links:
                    continue
                if name.startswith(("SYSTEM/", "VENDOR/")) and matches(runtime_path(name), removed):
                    continue
                with original.open(info) as src, prepared.open(copy.copy(info), "w", force_zip64=True) as dst:
                    shutil.copyfileobj(src, dst, 1024 * 1024)
            for directory in sorted(directories):
                info = zipfile.ZipInfo(directory, (2009, 1, 1, 0, 0, 0))
                info.create_system = 3
                info.external_attr = (stat.S_IFDIR | 0o755) << 16
                prepared.writestr(info, b"")
            for name, data in {**replacements, **{key: value.encode() for key, value in links.items()}}.items():
                info = zipfile.ZipInfo(name, (2009, 1, 1, 0, 0, 0))
                info.create_system = 3
                mode = (stat.S_IFLNK | 0o777) if name in links else stat.S_IFREG | (
                    0o755 if name == "SYSTEM/bin/extra_free_kbytes.sh" else 0o644)
                info.external_attr = mode << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                prepared.writestr(info, data)
    print(f"Prepared {target} runtime layout before signing: {len(replacements)} replacements")


def check_runtime(root: pathlib.Path, target: str, image: pathlib.Path) -> None:
    def read(name: str) -> bytes:
        return subprocess.run(["unsquashfs", "-cat", str(image), runtime_path(name)],
                              check=True, capture_output=True).stdout
    for name, expected in source_bytes(root, target).items():
        if read(name) != expected:
            raise ValueError(f"signed runtime has stale integration file: {runtime_path(name)}")
    current = properties(read("VENDOR/build.prop"))
    if any(current.get(key) != value for key, value in required_properties(root, target).items()):
        raise ValueError("signed runtime omits established runtime properties")
    if target == "ferrari":
        for destination, built in MESA_FILES.items():
            if read(destination) != read(built):
                raise ValueError(f"signed runtime uses the wrong Mesa module: {runtime_path(destination)}")
    listing = subprocess.run(["unsquashfs", "-ll", str(image)], check=True,
                             capture_output=True, text=True).stdout
    paths = [line.split("squashfs-root/", 1)[1].split(" -> ", 1)[0].strip()
             for line in listing.splitlines() if "squashfs-root/" in line]
    restored = {runtime_path(name) for name in source_bytes(root, target)}
    for path in paths:
        if path not in restored and matches(path, prune_paths(root)):
            raise ValueError(f"signed runtime retained a retired base component: {path}")
    print(f"Verified established runtime layout in signed {target} image")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace-root", required=True, type=pathlib.Path)
    parser.add_argument("--target", required=True, choices=tuple(MODELS))
    parser.add_argument("--input", type=pathlib.Path)
    parser.add_argument("--output", type=pathlib.Path)
    parser.add_argument("--check-runtime", type=pathlib.Path)
    args = parser.parse_args()
    if args.check_runtime and not args.input and not args.output:
        check_runtime(args.workspace_root, args.target, args.check_runtime)
    elif args.input and args.output and not args.check_runtime:
        prepare(args.workspace_root, args.target, args.input, args.output)
    else:
        parser.error("choose --input/--output or --check-runtime")


if __name__ == "__main__":
    main()
