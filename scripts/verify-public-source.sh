#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
python3 "$root/scripts/verify-host-app-auth.py"
python3 "$root/scripts/verify-app-starters.py"
python3 "$root/scripts/verify-public-secrets.py" --history

for path in android host kernel packaging runtime deployment diag quill xovi \
        config manifests scripts docs LICENSE LICENSES CONTRIBUTING.md \
        THIRD_PARTY-NOTICES.md; do
    test -e "$root/$path" || { echo "MISSING  public port source: $path" >&2; exit 1; }
done

if git -C "$root" ls-files | grep -E '^installer/|^scripts/(build-installer|build-windows-installer|verify-installer|generate-installer)'; then
    echo 'INVALID  standalone installer source leaked into the port repository' >&2
    exit 1
fi
if git -C "$root" ls-files | grep -E \
        '\.(apk|odex|vdex|so|img|squashfs|tar|rcc|pfx|p12|pem|der|pk8|jks|keystore|key)$|bootanimation\.zip(\.sha256)?$'; then
    echo 'INVALID  generated deployable or private material is tracked' >&2
    exit 1
fi
if git -C "$root" ls-files | grep -E \
        '(^|/)(android-signing|release-signing)(\.[^.]+)?\.json$' | \
        grep -v '^config/android-signing\.example\.json$'; then
    echo 'INVALID  production signing configuration is tracked' >&2
    exit 1
fi
python3 - "$root" <<'PY'
import json
import pathlib
import subprocess
import sys

root = pathlib.Path(sys.argv[1])
allowed = "config/android-signing.example.json"
tracked = subprocess.run(
    ["git", "-C", str(root), "ls-files", "-z"],
    check=True,
    stdout=subprocess.PIPE,
).stdout.split(b"\0")
for encoded in tracked:
    if not encoded:
        continue
    relative = encoded.decode("utf-8", "surrogateescape")
    if relative == allowed:
        continue
    path = root / relative
    if path.is_symlink() or not path.is_file() or path.stat().st_size > 8 * 1024 * 1024:
        continue
    data = path.read_bytes()
    if not data.lstrip().startswith(b"{"):
        continue
    try:
        candidate = json.loads(data)
    except (UnicodeDecodeError, json.JSONDecodeError):
        continue
    if isinstance(candidate, dict) and {
            "key_root", "requirements_sha256", "apk_certificates",
            "apex_payload_keys", "avb_keys",
    }.issubset(candidate):
        raise SystemExit(
            f"INVALID  production Android signing sidecar is tracked as {relative}"
        )
PY
if git -C "$root" ls-files | grep -E '^build/|^out/|^worktrees/[^R]|^downloads/[^.]|^images/[^.]|^device-snapshot/[^R]'; then
    echo 'INVALID  generated/downloaded/device material is tracked' >&2
    exit 1
fi

# Every tracked Markdown file is a published document: one of the root
# documents, a README.md, an issue template, or a docs/ page (the exact docs/
# list is checked further down). A working note or plan therefore cannot be
# published by accident, whatever it is called.
if git -C "$root" ls-files '*.md' | grep -Ev \
        '^(README|CONTRIBUTING|SECURITY|SOURCE|THIRD_PARTY-NOTICES)\.md$|(^|/)README\.md$|^docs/[^/]+\.md$|^\.github/ISSUE_TEMPLATE/[^/]+\.md$'; then
    echo 'INVALID  a Markdown file that is not a published document is tracked' >&2
    exit 1
fi
if git -C "$root" ls-files | grep -E '^docs/(implementation|plans?)/|(^|/)(TODO|ROADMAP|WIP)(\.|$)'; then
    echo 'INVALID  plans or working records are tracked' >&2
    exit 1
fi

if git -C "$root" ls-files | grep -E \
        '^android/manifests/llvm-pin\.xml$|^manifests/(aosp-lfs\.sha256|aosp-redroid-12-pinned\.xml|target\.yaml)$|^manifests/(inherited-third-party|stock-boot-writers)-ferrari-(3\.27\.1\.0|3\.28\.0\.(164|169)\.)|^scripts/(apply-rm-appload-patches|build-appload-3\.28)\.sh$|^xovi/patches/'; then
    echo 'INVALID  obsolete Android 12, beta firmware experiment, or internal status input is tracked' >&2
    exit 1
fi

for required in \
        android/manifests/llvm-pin-13.xml \
        manifests/aosp-redroid-13-pinned.xml \
        manifests/aosp13-lfs.sha256 \
        manifests/stock-menu-sources.tsv \
        config/target.env \
        config/stock-bases.env \
        config/targets/ferrari.env \
        config/targets/chiappa.env \
        config/android-signing.example.json \
        scripts/android-signing-policy.py \
        scripts/sign-android-target-files.sh \
        scripts/prepare-release-target-files.py \
        scripts/build-signed-android-rootfs.sh \
        scripts/verify-signed-android-runtime.py \
        scripts/verify-production-android-runtime.sh \
        scripts/verify-pristine-data-image.sh \
        kernel/ferrari-gpu.fragment \
        quill/patches/0001-bind-paper-pro-vendor-swap-abis.patch; do
    test -s "$root/$required" || { echo "MISSING  current release input: $required" >&2; exit 1; }
done
grep -Fxq 'RM_ANDROID_VARIANT=user' "$root/config/targets/ferrari.env"
grep -Fxq 'RM_ANDROID_VARIANT=user' "$root/config/targets/chiappa.env"
grep -Fq '/absolute/path/outside/all/source-trees/' \
    "$root/config/android-signing.example.json"
if grep -Eq 'build/make/target/product/security/(testkey|platform|shared|media)' \
        "$root/config/android-signing.example.json"; then
    echo 'INVALID  signing example falls back to an AOSP default key' >&2
    exit 1
fi
grep -Fq 'must be outside the published source tree' \
    "$root/scripts/android-signing-policy.py"
grep -Fq 'is an AOSP/default signing key' \
    "$root/scripts/android-signing-policy.py"
grep -Fq 'signed archive contains a private-key member' \
    "$root/scripts/sign-android-target-files.sh"
grep -Fq 'Payload contains an Android signing sidecar' \
    "$root/scripts/build-host-payload.sh"
grep -Fq 'production overlay contains unexpected members' \
    "$root/scripts/verify-production-android-runtime.sh"
python3 - "$root/config/android-signing.example.json" <<'PY'
import json
import sys

data = json.load(open(sys.argv[1], encoding="utf-8"))
if set(data) != {
    "schema", "key_root", "requirements_sha256", "apk_certificates",
    "apex_payload_keys", "avb_keys", "presigned_packages",
} or data.get("schema") != 1:
    raise SystemExit("Android signing example has an unexpected schema")
serialized = json.dumps(data, sort_keys=True)
if "REPLACE_WITH_" not in serialized:
    raise SystemExit("Android signing example is not an unusable placeholder")
if any(value in serialized for value in (
        "target/product/security/testkey", "target/product/security/platform",
        "target/product/security/shared", "target/product/security/media")):
    raise SystemExit("Android signing example selects an AOSP development key")
PY

# Every supported stock base is a complete, separately pinned input set for
# both tablets. A base named in config/stock-bases.env without its configuration
# and reviewed manifests, or a configuration for an unlisted base, is an error.
# An empty inherited-third-party manifest is meaningful: it proves the audit
# found no additional proprietary/non-system payloads beyond the separately
# tracked stock files, so it must exist without requiring bytes.
stock_bases="$(sed -n "s/^RM_STOCK_BASES='\(.*\)'$/\1/p" "$root/config/stock-bases.env")"
stock_base_default="$(sed -n 's/^RM_STOCK_BASE_DEFAULT=//p' "$root/config/stock-bases.env")"
[[ -n "$stock_bases" && " $stock_bases " == *" $stock_base_default "* ]] || {
    echo 'INVALID  config/stock-bases.env does not name a default among its supported stock bases' >&2
    exit 1
}
# Support is additive: a stock base that has shipped stays buildable. Add each
# base here once it has been released; remove one only when its support is
# ended on purpose.
shipped_stock_bases=(3.28.0.172 3.29.1.0)
for shipped_base in "${shipped_stock_bases[@]}"; do
    [[ " $stock_bases " == *" $shipped_base "* ]] || {
        echo "INVALID  shipped stock base is no longer supported: $shipped_base" >&2
        exit 1
    }
done
for stock_base in $stock_bases; do
    [[ "$stock_base" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] || {
        echo "INVALID  malformed stock base: $stock_base" >&2
        exit 1
    }
    for family in ferrari chiappa; do
        stock_config="config/stock/$family-$stock_base.env"
        test -f "$root/$stock_config" || {
            echo "MISSING  stock base configuration: $stock_config" >&2
            exit 1
        }
        if grep -Evq '^(#.*|[A-Z0-9_]+=[^[:space:]$`;&|<>]*)$' "$root/$stock_config"; then
            echo "INVALID  $stock_config must stay flat KEY=VALUE" >&2
            exit 1
        fi
        grep -Fxq "RM_STOCK_BASE_OS=$stock_base" "$root/$stock_config" || {
            echo "INVALID  $stock_config does not describe stock $stock_base" >&2
            exit 1
        }
        grep -Eq '^RM_STOCK_CGROUP_HIERARCHY=(hybrid|unified)$' "$root/$stock_config" || {
            echo "INVALID  $stock_config must declare RM_STOCK_CGROUP_HIERARCHY as hybrid or unified" >&2
            exit 1
        }
        for required_key in RM_STOCK_KERNEL_RELEASE RM_STOCK_QUILL_SHA256 \
                RM_QUILL_PMODE_INVOKER_OFFSET RM_QUILL_PMODE_TIMER_OFFSET \
                RM_ANDROID_KERNEL_RELEASE RM_KERNEL_SOURCE_ARCHIVE RM_KERNEL_SOURCE_DIR \
                RM_KERNEL_BUILD_DIR RM_KERNEL_ARTIFACT_DIR RM_DEVICE_SNAPSHOT_DIR \
                RM_DEVICE_FILES_MANIFEST RM_HOST_TARGET_BUILD_DIR RM_HOST_TARGET_STAGE_DIR \
                RM_ANDROID_PAYLOAD_DIR RM_STOCK_MENU_BUILD_DIR RM_STOCK_MENU_PATCH \
                RM_STOCK_BOOT_WRITER_MANIFEST RM_STOCK_THIRD_PARTY_MANIFEST \
                RM_STOCK_FIT_CONFIGURATIONS; do
            grep -Eq "^$required_key=.+" "$root/$stock_config" || {
                echo "MISSING  $required_key in $stock_config" >&2
                exit 1
            }
        done
        grep -Eq '^RM_STOCK_FIT_CONFIGURATIONS=conf-[A-Za-z0-9._-]+(,conf-[A-Za-z0-9._-]+)*$' \
                "$root/$stock_config" || {
            echo "INVALID  RM_STOCK_FIT_CONFIGURATIONS in $stock_config is not a list of boot configurations" >&2
            exit 1
        }
        # The list may be empty, but the key is mandatory so that every base states
        # its decision. The installer applies these names inside the Android slot,
        # so they are plain stock unit names and never one of this project's units.
        grep -Eq '^RM_STOCK_EXTRA_SLOT_MASKS=([A-Za-z0-9@_-][A-Za-z0-9@._-]*\.(service|socket|timer|path)(,[A-Za-z0-9@_-][A-Za-z0-9@._-]*\.(service|socket|timer|path))*)?$' \
                "$root/$stock_config" || {
            echo "INVALID  RM_STOCK_EXTRA_SLOT_MASKS in $stock_config is not a list of unit names" >&2
            exit 1
        }
        if grep -Eq '^RM_STOCK_EXTRA_SLOT_MASKS=(.*,)?(rm-android|rm-inkd)' "$root/$stock_config"; then
            echo "INVALID  RM_STOCK_EXTRA_SLOT_MASKS in $stock_config masks a unit of this project" >&2
            exit 1
        fi
        for referenced_key in RM_DEVICE_FILES_MANIFEST RM_STOCK_MENU_PATCH \
                RM_STOCK_BOOT_WRITER_MANIFEST RM_STOCK_THIRD_PARTY_MANIFEST; do
            referenced="$(sed -n "s/^$referenced_key=//p" "$root/$stock_config")"
            git -C "$root" ls-files --error-unmatch -- "$referenced" >/dev/null 2>&1 || {
                echo "MISSING  $stock_config names an untracked input: $referenced" >&2
                exit 1
            }
        done
        kernel_archive="$(sed -n 's/^RM_KERNEL_SOURCE_ARCHIVE=//p' "$root/$stock_config")"
        grep -Eq "^[0-9a-f]{64}  $kernel_archive$" "$root/manifests/downloads.sha256" || {
            echo "MISSING  checksum pin for $kernel_archive ($stock_config)" >&2
            exit 1
        }
        # Per-base outputs must not collide between bases or tablets.
        for output_key in RM_KERNEL_BUILD_DIR RM_KERNEL_ARTIFACT_DIR RM_HOST_TARGET_BUILD_DIR \
                RM_HOST_TARGET_STAGE_DIR RM_ANDROID_PAYLOAD_DIR RM_STOCK_MENU_BUILD_DIR; do
            grep -Eq "^$output_key=build/stock-$stock_base/$family/" "$root/$stock_config" || {
                echo "INVALID  $output_key in $stock_config is not under build/stock-$stock_base/$family/" >&2
                exit 1
            }
        done
    done
done
while IFS= read -r stock_config; do
    listed="${stock_config#config/stock/}"
    listed="${listed%.env}"
    [[ " $stock_bases " == *" ${listed#*-} "* ]] || {
        echo "INVALID  $stock_config is not listed in config/stock-bases.env" >&2
        exit 1
    }
done < <(git -C "$root" ls-files 'config/stock/*.env')
# Device files hold device constants only; the stock base is never pinned there.
for family in ferrari chiappa; do
    if grep -Eq '^RM_(STOCK_BASE_OS|STOCK_KERNEL_RELEASE|STOCK_QUILL_SHA256|ANDROID_KERNEL_RELEASE|KERNEL_SOURCE_DIR)=' \
            "$root/config/targets/$family.env"; then
        echo "INVALID  config/targets/$family.env pins a stock base" >&2
        exit 1
    fi
done

if grep -Fq 'redroid-12.0.0' "$root/manifests/downloads.sha256"; then
    echo 'INVALID  Android 12 runtime remains in the Android 13 download set' >&2
    exit 1
fi

expected_docs="$(cat <<'EOF'
docs/ANDROID_AUTH.md
docs/ANDROID_SLEEP.md
docs/APP_STARTERS.md
docs/ARCHITECTURE.md
docs/ASSET_INVENTORY.md
docs/BRIGHTNESS.md
docs/DEVICE_BRINGUP.md
docs/DUAL_BOOT.md
docs/EINK_UI.md
docs/FILES_APK_INSTALL.md
docs/GPU.md
docs/OS_UPDATES.md
docs/PAPER_PRO_MOVE.md
docs/PERFORMANCE.md
docs/SAFETY.md
docs/SESSION_SWITCH.md
docs/STOCK_PASSCODE_BOOT.md
docs/SUPPORT_KERNEL_RETENTION.md
docs/USB.md
docs/WEBVIEW.md
docs/XOVI.md
EOF
)"
actual_docs="$(git -C "$root" ls-files 'docs/*.md' | LC_ALL=C sort)"
[[ "$actual_docs" == "$expected_docs" ]] || {
    echo 'INVALID  public documentation set contains a missing or unreviewed file' >&2
    diff -u <(printf '%s\n' "$expected_docs") <(printf '%s\n' "$actual_docs") >&2 || true
    exit 1
}

if git -C "$root" grep -Ein \
        'next steps|roadmap|work[- ]in[- ]progress|future work|remaining work|open questions|first device iteration|attended results|historical gate|original diagnosis' \
        -- README.md CONTRIBUTING.md SECURITY.md docs; then
    echo 'INVALID  public documentation contains internal status or planning language' >&2
    exit 1
fi

for licence in Apache-2.0.txt GPL-2.0-only.txt GPL-3.0-only.txt GPL-3.0-or-later.txt \
        Linux-syscall-note.txt MIT.txt; do
    test -s "$root/LICENSES/$licence" || { echo "MISSING  licence text: $licence" >&2; exit 1; }
done
# The backticks below are literal Markdown delimiters, not shell expressions.
# shellcheck disable=SC2016
grep -Fq '| `kernel/patches/`, `kernel/modules/`' "$root/THIRD_PARTY-NOTICES.md"
# shellcheck disable=SC2016
grep -Fq '| `android/patches/android-13.0.0_r82/` | Apache-2.0 |' \
    "$root/THIRD_PARTY-NOTICES.md"
# shellcheck disable=SC2016
grep -Fq '| `quill/patches/` | MIT |' "$root/THIRD_PARTY-NOTICES.md"
# shellcheck disable=SC2016
grep -Fq '| `xovi/stock-menu/` | GPL-3.0-or-later |' \
    "$root/THIRD_PARTY-NOTICES.md"
grep -Fq '0c8d5269b55c851901d4e4a754dc2d7deab40b17' \
    "$root/THIRD_PARTY-NOTICES.md"
grep -Fq '25681c3cc7addb93fdbb41ceac1f1bdce8b2625d' \
    "$root/THIRD_PARTY-NOTICES.md"

python3 - "$root/manifests/redistributed-copyleft-ferrari.txt" \
        "$root/manifests/copyleft-source-map-ferrari.txt" \
        "$root/manifests/aosp-redroid-13-pinned.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET

reviewed_path, map_path, manifest_path = sys.argv[1:]
components = set()
for line in open(reviewed_path, encoding="utf-8"):
    line = line.rstrip("\n")
    if not line or line.startswith("#"):
        continue
    family, _, component = line.partition("\t")
    if family in {"GPL", "LGPL", "GPL-CPE"}:
        components.add(component)

mapping = {}
for line in open(map_path, encoding="utf-8"):
    line = line.rstrip("\n")
    if not line or line.startswith("#"):
        continue
    component, separator, targets = line.partition("\t")
    if not separator or component in mapping:
        raise SystemExit(f"invalid or duplicate copyleft source mapping: {line}")
    projects = [project for project in targets.split(",") if project]
    if not projects or "AOSP-TREE" in projects:
        raise SystemExit(f"mapping must name source projects, not a manifest: {component}")
    mapping[component] = projects

missing = sorted(components - mapping.keys())
if missing:
    raise SystemExit("unmapped copyleft components:\n  " + "\n  ".join(missing))

manifest_projects = {
    project.get("path") or project.get("name")
    for project in ET.parse(manifest_path).getroot().iter("project")
}
absent = sorted({
    project
    for component in components
    for project in mapping[component]
    if project not in manifest_projects
})
if absent:
    raise SystemExit("mapped source projects absent from pinned manifest:\n  " +
                     "\n  ".join(absent))
print(f"OK       source mapping for {len(components)} copyleft components")
PY

python3 - "$root" <<'PY'
import pathlib
import subprocess
import sys

root = pathlib.Path(sys.argv[1])
extensions = {".c", ".cc", ".cpp", ".h", ".hpp", ".java", ".kt", ".py", ".sh", ".js"}
tracked = subprocess.check_output(["git", "-C", str(root), "ls-files"], text=True).splitlines()
missing = []
for name in tracked:
    path = root / name
    if path.suffix not in extensions:
        continue
    text = path.read_text(encoding="utf-8", errors="ignore")[:4096]
    if "SPDX-License-Identifier:" not in text:
        missing.append(name)
if missing:
    raise SystemExit("authored/redistributed source lacks an SPDX identifier:\n  " + "\n  ".join(missing))
print(f"OK       SPDX identifiers on {sum((root / n).suffix in extensions for n in tracked)} source files")
PY

grep -Fq 'Port source commit:' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'credential-free HTTPS source endpoint' "$root/scripts/archive-copyleft-source.sh"
grep -Fq -- '--reuse-archive ARCHIVE' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'Reused verified local Android source' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'source/android/REVISIONS.tsv' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'release-signed Android product' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'PRIVATE-KEY-REDACTIONS.tsv' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'REMARKABLE_ANDROID_PRIVATE_KEY_PLACEHOLDER' \
    "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'RM_CORRESPONDING_SOURCE_LOCAL_ROOT' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'Pinned kernel source checksum mismatch' "$root/scripts/archive-copyleft-source.sh"
grep -Fq 'RM_CORRESPONDING_SOURCE_LOCAL_ROOT=/path/to/development-checkout' "$root/SOURCE.md"
grep -Fq 'filter="data"' "$root/scripts/archive-copyleft-source.sh"
if grep -Fq 'source/project/installer' "$root/scripts/archive-copyleft-source.sh"; then
    echo 'INVALID  corresponding-source builder still expects the combined repository' >&2
    exit 1
fi
grep -Fq 'reMarkable-Android-Installer' "$root/README.md"
grep -Fq 'See [SOURCE.md](SOURCE.md).' "$root/README.md"
grep -Fq 'credential-free HTTPS source endpoint' "$root/THIRD_PARTY-NOTICES.md"
grep -Fq 'Android 13' "$root/README.md"
grep -Fq '1620 x 2160' "$root/README.md"
grep -Fq 'There is no boot menu.' "$root/docs/DEVICE_BRINGUP.md"
grep -Fq 'Android remains selected after a healthy boot' "$root/docs/DUAL_BOOT.md"
grep -Fq 'RM_ANDROID_DPI=228' "$root/config/targets/ferrari.env"
grep -Fq 'RM_PANEL_BUFFER_WIDTH=1620' "$root/config/targets/ferrari.env"
grep -Fq 'RM_DEVICE_COMPATIBLE=fsl,imx93' "$root/config/targets/chiappa.env"
grep -Fq 'RM_ANDROID_DPI=264' "$root/config/targets/chiappa.env"
grep -Fq 'RM_PANEL_BUFFER_WIDTH=960' "$root/config/targets/chiappa.env"
grep -Fq 'RM_ANDROID_GPU_MODE=software' "$root/config/targets/chiappa.env"
grep -Fq 'RM_KERNEL_FIT_OUTPUT=fitImage.ahab' "$root/config/targets/chiappa.env"
grep -Fq 'kernel/ferrari-gpu.fragment' "$root/scripts/archive-copyleft-source.sh"

while IFS= read -r action; do
    action="${action%% #*}"
    ref="${action##*@}"
    [[ "$ref" =~ ^[0-9a-f]{40}$ ]] || {
        echo "INVALID  GitHub Action is not pinned to a commit: $action" >&2
        exit 1
    }
done < <(sed -n 's/^[[:space:]]*- uses: //p' "$root/.github/workflows/source.yml")

"$root/scripts/lint-shell.sh"
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover \
    -s "$root/deployment/tests" -p 'test_*.py'

echo 'Port-source publication boundary checks passed'
