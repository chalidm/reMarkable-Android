#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

# Assemble the corresponding source for the copyleft components inside the
# locally built, release-signed Android product. The result is uploaded to the matching
# credential-free HTTPS source endpoint; the installer signs its URL, size,
# and digest alongside the private runtime artifacts.
# Shipping the source with the release (GPLv2 section 3a) rather than promising
# it on request (3b) is deliberate: it leaves nothing outstanding once a
# release is out.
#
# This is a release step, not a build step. Run it once per release, whenever
# the release port commit or manifests/redistributed-copyleft-ferrari.txt
# changes. An earlier complete archive for the same immutable Android tree may be
# supplied with --reuse-archive; its checksum, provenance and source mapping
# are verified before source/android is reused. The current project, kernel and
# host-tool source are always rebuilt from the exact local release checkout.
#
#   scripts/archive-copyleft-source.sh [OUTPUT_DIR] [--reuse-archive ARCHIVE]
#
# Android source is taken from the exact pinned local AOSP checkout used by the
# build. This release step never substitutes source from a similarly named tag.

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# A clean publication checkout deliberately excludes ignored build/source
# caches. Release operators may point this at an existing development checkout
# so exact-revision host sources and the checksum-pinned kernel tarball are
# reused instead of downloaded again. Tracked project source and all manifests
# still come exclusively from workspace_root.
local_source_root="${RM_CORRESPONDING_SOURCE_LOCAL_ROOT:-$workspace_root}"
[[ -d "$local_source_root" ]] || {
    echo "Missing local corresponding-source cache root: $local_source_root" >&2
    exit 1
}
local_source_root="$(realpath "$local_source_root")"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"

output_root="$workspace_root/build/source-offer"
reuse_archive="${RM_CORRESPONDING_SOURCE_REUSE_ARCHIVE:-}"
if (($#)) && [[ "$1" != --* ]]; then
    output_root="$1"
    shift
fi
while (($#)); do
    case "$1" in
        --reuse-archive)
            reuse_archive="${2:?Missing archive after --reuse-archive}"
            shift 2
            ;;
        -h|--help)
            echo 'usage: scripts/archive-copyleft-source.sh [OUTPUT_DIR] [--reuse-archive ARCHIVE]'
            exit 0
            ;;
        *)
            echo "Unknown source-archive option: $1" >&2
            exit 2
            ;;
    esac
done
reviewed="$workspace_root/manifests/redistributed-copyleft-ferrari.txt"
source_map="$workspace_root/manifests/copyleft-source-map-ferrari.txt"
pinned_manifest="$workspace_root/$RM_ANDROID_PINNED_MANIFEST"
release_id="${RM_ANDROID_RUNTIME_CHANNEL}-${RM_ANDROID_PRODUCT}-${RM_ANDROID_AOSP_TAG}"

for command in git python3 tar gzip sha256sum sleep cargo realpath cmp cut find diff; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing source-archive command: $command" >&2
        exit 1
    }
done

archive_pinned_git() {
    local label="$1" local_source="$2" remote="$3" revision="$4" destination="$5"
    mkdir -p "$destination"
    if [[ -d "$local_source/.git" &&
          "$(git -C "$local_source" rev-parse HEAD 2>/dev/null || true)" == "$revision" ]] &&
       git -C "$local_source" diff --quiet --exit-code -- . &&
       git -C "$local_source" diff --cached --quiet --exit-code -- .; then
        echo "  $label @ ${revision:0:12} (verified local source)"
        git -C "$local_source" archive --format=tar "$revision" |
            tar -x -C "$destination"
        return 0
    fi

    # These repositories are small and this branch is reached only when the
    # exact ignored local source is genuinely absent or modified.
    echo "  $label @ ${revision:0:12} (exact local source missing; fetching)"
    local bare="$destination.git"
    git init -q --bare "$bare"
    fetch_exact_ref "$bare" "$remote" "$revision"
    git -C "$bare" archive --format=tar "$revision" | tar -x -C "$destination"
    rm -rf "$bare"
}

# android.googlesource occasionally closes a long sequence of shallow fetches
# between projects. Retry the one immutable ref in its existing bare staging
# repository instead of discarding every source tree already verified in this
# archive run. The final archive is still produced only after every fetch and
# archive operation succeeds.
fetch_exact_ref() {
    local repository="$1" remote="$2" revision="$3" attempt
    for attempt in 1 2 3 4; do
        if git -C "$repository" fetch -q --depth 1 "$remote" "$revision"; then
            return 0
        fi
        if ((attempt == 4)); then
            echo "Source fetch failed after four attempts: $remote $revision" >&2
            return 1
        fi
        echo "    fetch interrupted; retrying project ($attempt/4)" >&2
        sleep "$((attempt * 2))"
    done
}
for required in "$reviewed" "$source_map" "$pinned_manifest"; do
    [[ -f "$required" ]] || { echo "Missing $required" >&2; exit 1; }
done
mapfile -t dirty_entries < <(
    git -C "$workspace_root" status --porcelain=v1 --untracked-files=all
)
((${#dirty_entries[@]} == 0)) || {
    echo 'Refusing to archive corresponding source from a dirty worktree.' >&2
    echo 'Commit and verify the exact source used for the release first.' >&2
    exit 2
}
project_commit="$(git -C "$workspace_root" rev-parse HEAD)"

# Refuse to assemble source for a component set nobody has reviewed. The audit
# is what proves this list still describes the image being shipped.
"$workspace_root/scripts/audit-redistributed-licences.sh" >/dev/null

stage="$output_root/$release_id"
rm -rf "$stage"
mkdir -p "$stage/source/android" "$stage/source/host"

# Host daemons, Android overlay applications, kernel modules and device
# integration code are GPL-covered binaries this project builds itself. A
# repository tag is useful provenance, but the distribution archive carries
# the exact source too rather than relying on a future GitHub checkout.
mkdir -p "$stage/source/project"
git -C "$workspace_root" archive --format=tar "$project_commit" \
    | tar -x -C "$stage/source/project"

# Production Android identities are intentionally not corresponding source.
# Prove the archived project carries only the unusable example contract, not a
# private sidecar, key, keystore, or an AOSP test-key fallback selected by us.
python3 - "$stage/source/project" <<'PY'
import json
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
allowed = root / "config/android-signing.example.json"
for path in root.rglob("*"):
    if not path.is_file():
        continue
    relative = path.relative_to(root).as_posix()
    lower = path.name.lower()
    if lower in {"android-signing.json", "release-signing.json"}:
        raise SystemExit(f"private signing sidecar entered source archive: {relative}")
    if path.suffix.lower() in {
        ".pk8", ".pem", ".key", ".der", ".jks", ".keystore", ".p12", ".pfx"
    }:
        raise SystemExit(f"private signing file entered source archive: {relative}")
    if path.stat().st_size <= 8 * 1024 * 1024:
        data = path.read_bytes()
        if re.search(
                br"(?m)^-----BEGIN (?:RSA |EC |ENCRYPTED )?PRIVATE KEY-----\r?$",
                data):
            raise SystemExit(f"private signing key entered source archive: {relative}")
        # Inspect JSON values, not source-code text that happens to implement
        # the public signing policy.  A production sidecar remains forbidden
        # even if it has been renamed to an innocuous extension.
        if path != allowed and data.lstrip().startswith(b"{"):
            try:
                candidate = json.loads(data)
            except (UnicodeDecodeError, json.JSONDecodeError):
                candidate = None
            if isinstance(candidate, dict) and {
                    "key_root", "requirements_sha256", "apk_certificates",
                    "apex_payload_keys", "avb_keys",
            }.issubset(candidate):
                raise SystemExit(
                    f"production Android signing sidecar entered source archive: {relative}"
                )
if not allowed.is_file():
    raise SystemExit("Android signing placeholder is missing from source archive")
example = allowed.read_text(encoding="utf-8")
if "/absolute/path/outside/all/source-trees/" not in example or "REPLACE_WITH_" not in example:
    raise SystemExit("Android signing example is not an unusable placeholder")
if "build/make/target/product/security/" in example:
    raise SystemExit("Android signing example selects public AOSP test keys")
PY

# Resolve every mapped component to its pinned project, refusing any that the
# map does not cover: an unmapped copyleft component means source we could be
# asked for and could not produce.
mapfile -t plan < <(python3 - "$reviewed" "$source_map" "$pinned_manifest" <<'PY'
import sys, xml.etree.ElementTree as ET

reviewed, source_map, manifest = sys.argv[1:4]

components = set()
for line in open(reviewed, encoding="utf-8"):
    line = line.rstrip("\n")
    if not line or line.startswith("#"):
        continue
    family, _, component = line.partition("\t")
    if family in ("GPL", "LGPL", "GPL-CPE"):
        components.add(component)

mapping = {}
for line in open(source_map, encoding="utf-8"):
    line = line.rstrip("\n")
    if not line or line.startswith("#"):
        continue
    component, _, target = line.partition("\t")
    mapping[component] = target

missing = sorted(c for c in components if c not in mapping)
if missing:
    sys.exit("unmapped copyleft components:\n  " + "\n  ".join(missing))

tree = ET.parse(manifest)
default_revision = tree.getroot().find("default").get("revision")
projects = {}
for project in tree.getroot().iter("project"):
    path = project.get("path") or project.get("name")
    projects[path] = (project.get("name"), project.get("revision") or default_revision)

wanted = sorted({
    project
    for component in components
    for project in mapping[component].split(",")
    if project
})
absent = [p for p in wanted if p not in projects]
if absent:
    sys.exit("mapped projects absent from the pinned manifest:\n  " + "\n  ".join(absent))

for path in wanted:
    name, revision = projects[path]
    if not revision or len(revision) != 40 or any(c not in "0123456789abcdef" for c in revision):
        sys.exit(f"mapped project is not pinned to a commit: {path}: {revision}")
    print(f"{path}\t{name}\t{revision}")
PY
)

aosp_root="$local_source_root/$RM_ANDROID_WORKTREE"
patch_state="$aosp_root/.repo/remarkable-android/redroid-patches"
[[ -d "$aosp_root/.repo" && -f "$patch_state/progress.tsv" &&
   -f "$patch_state/patch-set.sha256" && -f "$patch_state/complete" ]] || {
    echo "Missing the verified local Android source state: $aosp_root" >&2
    echo 'Restore/sync the pinned local checkout before creating corresponding source.' >&2
    exit 1
}
patch_set_sha256="$(tr -d '\n' < "$patch_state/patch-set.sha256")"
[[ "$patch_set_sha256" =~ ^[0-9a-f]{64}$ &&
   "$(tr -d '\n' < "$patch_state/complete")" == "$patch_set_sha256" ]] || {
    echo 'The local reDroid patch state is incomplete or inconsistent.' >&2
    exit 1
}
pinned_manifest_sha256="$(sha256sum "$pinned_manifest" | cut -d' ' -f1)"
expected_revisions="$stage/.android-revisions.expected.tsv"
: > "$expected_revisions"
for entry in "${plan[@]}"; do
    IFS=$'\t' read -r path name revision <<< "$entry"
    source_dir="$aosp_root/$path"
    [[ -d "$source_dir" ]] || {
        echo "Pinned Android project is missing locally: $path" >&2
        exit 1
    }
    archived_head="$(git -C "$source_dir" rev-parse HEAD)"
    recorded="$(awk -F '\t' -v project="$path" '$1 == project { print $0 }' \
        "$patch_state/progress.tsv")"
    if [[ -n "$recorded" ]]; then
        [[ "$(printf '%s\n' "$recorded" | cut -f2)" == "$revision" &&
           "$(printf '%s\n' "$recorded" | cut -f3)" == "$archived_head" ]] || {
            echo "Patched Android project does not match its pinned transition: $path" >&2
            exit 1
        }
    else
        [[ "$archived_head" == "$revision" ]] || {
            echo "Android project moved away from its pinned revision: $path" >&2
            exit 1
        }
    fi
    printf '%s\t%s\t%s\t%s\n' "$path" "$name" "$revision" "$archived_head" \
        >> "$expected_revisions"
done

if [[ -n "$reuse_archive" ]]; then
    reuse_archive="$(realpath "$reuse_archive")"
    [[ -f "$reuse_archive" && -f "$reuse_archive.sha256" ]] || {
        echo "Reusable source archive or checksum sidecar is missing: $reuse_archive" >&2
        exit 1
    }
    reuse_name="$(basename "$reuse_archive")"
    read -r reuse_digest reuse_sidecar_name reuse_extra < "$reuse_archive.sha256"
    [[ -z "${reuse_extra:-}" && "$reuse_sidecar_name" == "$reuse_name" &&
       "$reuse_digest" =~ ^[0-9a-f]{64}$ ]] || {
        echo 'Reusable source archive has a malformed checksum sidecar.' >&2
        exit 1
    }
    [[ "$(sha256sum "$reuse_archive" | cut -d' ' -f1)" == "$reuse_digest" ]] || {
        echo 'Reusable source archive failed its checksum.' >&2
        exit 1
    }
    reuse_provenance="$(tar -xOzf "$reuse_archive" ./PROVENANCE.txt)"
    for exact_line in \
        "Android AOSP tag: $RM_ANDROID_AOSP_TAG" \
        "Android product:  $RM_ANDROID_PRODUCT" \
        "Android variant:  $RM_ANDROID_VARIANT" \
        "Pinned manifest:  $pinned_manifest_sha256" \
        "reDroid patches:  $patch_set_sha256"; do
        grep -Fxq "$exact_line" <<< "$reuse_provenance" || {
            echo "Reusable source archive has incompatible provenance: $exact_line" >&2
            exit 1
        }
    done
    cmp <(tar -xOzf "$reuse_archive" ./redistributed-copyleft.txt) "$reviewed" >/dev/null || {
        echo 'Reusable source archive covers a different copyleft component set.' >&2
        exit 1
    }
    cmp <(tar -xOzf "$reuse_archive" ./copyleft-source-map.txt) "$source_map" >/dev/null || {
        echo 'Reusable source archive has a different copyleft source map.' >&2
        exit 1
    }
    cmp <(tar -xOzf "$reuse_archive" ./aosp-pinned-manifest.xml) "$pinned_manifest" >/dev/null || {
        echo 'Reusable source archive has a different pinned project map.' >&2
        exit 1
    }
    # Python's data filter rejects absolute/traversing members and unsafe link
    # targets. Extract only the immutable base-source subtree; never trust or
    # reuse an earlier project tree, kernel delta, notice or provenance file.
    python3 - "$reuse_archive" "$stage" <<'PY'
import pathlib
import sys
import tarfile

archive_path, stage_path = map(pathlib.Path, sys.argv[1:])
with tarfile.open(archive_path, "r:gz") as archive:
    members = [
        member
        for member in archive.getmembers()
        if pathlib.PurePosixPath(member.name).parts[:2] == ("source", "android")
    ]
    if not members:
        raise SystemExit("reusable archive contains no source/android tree")
    archive.extractall(stage_path, members=members, filter="data")
PY
    cmp "$stage/source/android/REVISIONS.tsv" "$expected_revisions" >/dev/null || {
        echo 'Reusable source archive has different Android project revisions.' >&2
        exit 1
    }
    expected_android="$(printf '%s\n' "${plan[@]}" | cut -f1 | tr / _ | LC_ALL=C sort)"
    actual_android="$(find "$stage/source/android" -mindepth 1 -maxdepth 1 -type d \
        -printf '%f\n' | LC_ALL=C sort)"
    [[ "$actual_android" == "$expected_android" ]] || {
        echo 'Reusable source archive does not contain the exact mapped project set.' >&2
        diff -u <(printf '%s\n' "$expected_android") \
            <(printf '%s\n' "$actual_android") >&2 || true
        exit 1
    }
    echo "Reused verified local Android source for ${#plan[@]} copyleft projects:"
    echo "  $reuse_archive"
else
    echo "Archiving verified local Android source for ${#plan[@]} copyleft projects."
    for entry in "${plan[@]}"; do
        IFS=$'\t' read -r path _name _revision <<< "$entry"
        destination="$stage/source/android/${path//\//_}"
        source_dir="$aosp_root/$path"
        archived_head="$(git -C "$source_dir" rev-parse HEAD)"
        echo "  $path @ ${archived_head:0:12}"
        mkdir -p "$destination"
        git -C "$source_dir" archive --format=tar "$archived_head" | tar -x -C "$destination"
    done
    cp "$expected_revisions" "$stage/source/android/REVISIONS.tsv"
fi
rm -f "$expected_revisions"

# The release also ships copyleft software this project builds itself, from
# different revisions than the base uses. Those binaries are distributed too,
# so their own corresponding source belongs in the same archive.
echo "Fetching corresponding source for the host payload's copyleft components."
host_revision() { sed -n "s/^expected_revision=\\([0-9a-f]\\{40\\}\\)$/\\1/p" "$1" | head -1; }
for entry in \
    "iptables|platform/external/iptables|$(host_revision "$workspace_root/scripts/build-iptables.sh")" \
    "iproute2|platform/external/iproute2|$(host_revision "$workspace_root/scripts/build-iproute2.sh")"; do
    IFS='|' read -r label name revision <<< "$entry"
    [[ "$revision" =~ ^[0-9a-f]{40}$ ]] || {
        echo "Could not read the pinned $label revision from its build script" >&2
        exit 1
    }
    archive_pinned_git "$label" \
        "$local_source_root/$RM_HOST_TOOLS_AOSP_WORKTREE/external/$label" \
        "https://android.googlesource.com/$name" "$revision" \
        "$stage/source/host/$label"
done

# The stock-session return menu is built from a deliberately small GPL stack.
# Reuse exact local clones first; unlike Android platform source, these are
# fetched only if their pinned revisions are missing.
stock_menu_manifest="$workspace_root/manifests/stock-menu-sources.tsv"
[[ -f "$stock_menu_manifest" ]] || {
    echo "Missing $stock_menu_manifest" >&2
    exit 1
}
echo "Archiving corresponding source for the broker-owned stock menu."
archive_pinned_git xovi \
    "$local_source_root/sources/xovi-v0.3.3" \
    https://github.com/asivery/xovi.git \
    0c8d5269b55c851901d4e4a754dc2d7deab40b17 \
    "$stage/source/host/stock-menu/xovi"
archive_pinned_git rm-xovi-extensions \
    "$local_source_root/sources/rm-xovi-extensions-v19-23052026" \
    https://github.com/asivery/rm-xovi-extensions.git \
    7874154dba6793cc68a15fae0fb9dd272c4ed20a \
    "$stage/source/host/stock-menu/rm-xovi-extensions"
archive_pinned_git QMLDiff \
    "$local_source_root/sources/qmldiff-25681c3" \
    https://github.com/asivery/QMLDiff.git \
    25681c3cc7addb93fdbb41ceac1f1bdce8b2625d \
    "$stage/source/host/stock-menu/QMLDiff"

# QMLDiff is linked statically. Include the exact source of every registry
# crate selected for the AArch64 build, including each crate's licence files.
# Cargo metadata supplies canonical package roots, avoiding guesses based on
# a hyphenated name. The local build cache is preferred and no dependency is
# downloaded when it already contains the locked set.
qmldiff_local="$local_source_root/sources/qmldiff-25681c3"
qmldiff_metadata_source="$stage/source/host/stock-menu/QMLDiff"
cargo_home="$stage/.stock-menu-cargo"
cargo_offline=false
qmldiff_revision=25681c3cc7addb93fdbb41ceac1f1bdce8b2625d
if [[ -d "$qmldiff_local/.git" ]] &&
   [[ "$(git -C "$qmldiff_local" rev-parse HEAD 2>/dev/null || true)" == "$qmldiff_revision" ]] &&
   [[ -d "$qmldiff_local/.cargo-cache/registry/src" ]]; then
    qmldiff_metadata_source="$qmldiff_local"
    cargo_home="$qmldiff_local/.cargo-cache"
    cargo_offline=true
else
    echo "  QMLDiff Cargo cache missing; fetching only its locked dependencies"
    mkdir -p "$cargo_home"
fi
metadata="$stage/.qmldiff-metadata.json"
if [[ "$cargo_offline" == true ]]; then
    CARGO_HOME="$cargo_home" CARGO_NET_OFFLINE=true cargo metadata \
        --manifest-path "$qmldiff_metadata_source/Cargo.toml" --locked \
        --filter-platform aarch64-unknown-linux-gnu --format-version 1 \
        > "$metadata"
else
    CARGO_HOME="$cargo_home" cargo metadata \
        --manifest-path "$qmldiff_metadata_source/Cargo.toml" --locked \
        --filter-platform aarch64-unknown-linux-gnu --format-version 1 \
        > "$metadata"
fi
python3 - "$metadata" \
    "$stage/source/host/stock-menu/QMLDiff-rust-dependencies" <<'PY'
import json
import pathlib
import shutil
import sys

metadata_path, output_path = map(pathlib.Path, sys.argv[1:])
data = json.loads(metadata_path.read_text(encoding="utf-8"))
output_path.mkdir(parents=True, exist_ok=True)
records = []
for package in sorted(data["packages"], key=lambda item: (item["name"], item["version"])):
    source = package.get("source") or ""
    if not source.startswith("registry+"):
        continue
    source_root = pathlib.Path(package["manifest_path"]).parent
    destination = output_path / f'{package["name"]}-{package["version"]}'
    if destination.exists():
        raise SystemExit(f"duplicate Rust dependency source: {destination.name}")
    shutil.copytree(source_root, destination, symlinks=True)
    records.append(f'{package["name"]}\t{package["version"]}\t{source}\n')
(output_path / "PACKAGES.tsv").write_text("".join(records), encoding="utf-8")
if not records:
    raise SystemExit("Cargo metadata contained no registry dependency source")
PY
rm -f "$metadata"
[[ "$cargo_home" == "$stage/.stock-menu-cargo" ]] && rm -rf "$cargo_home"
cp "$stock_menu_manifest" "$stage/source/host/stock-menu/SOURCES.tsv"

# The kernel is reMarkable's published source plus this project's configuration
# and patches; complete corresponding source is the tarball and both deltas.
# Each supported stock base builds its kernel from that release's own tarball,
# so every checksum-pinned kernel archive is part of the offer.
mapfile -t kernel_pins < <(grep -E '^[0-9a-f]{64}  downloads/linux-imx-[A-Za-z0-9._-]+\.tar\.gz$' \
    "$workspace_root/manifests/downloads.sha256")
(( ${#kernel_pins[@]} > 0 )) || {
    echo "No kernel source tarball is pinned in manifests/downloads.sha256." >&2
    exit 1
}
mkdir -p "$stage/source/host/kernel"
for kernel_pin in "${kernel_pins[@]}"; do
    kernel_digest="${kernel_pin%% *}"
    kernel_relative="${kernel_pin#*  }"
    kernel_tarball="$local_source_root/$kernel_relative"
    [[ -f "$kernel_tarball" ]] || {
        echo "Missing the pinned kernel source tarball: $kernel_tarball" >&2
        echo "Restore the checksum-pinned downloads before archiving." >&2
        exit 1
    }
    [[ "$(sha256sum "$kernel_tarball" | cut -d' ' -f1)" == "$kernel_digest" ]] || {
        echo "Pinned kernel source checksum mismatch: $kernel_tarball" >&2
        exit 1
    }
    cp "$kernel_tarball" "$stage/source/host/kernel/"
done
cp -r "$workspace_root/kernel/patches" "$stage/source/host/kernel/patches"
cp "$workspace_root/kernel/ferrari-android.fragment" "$stage/source/host/kernel/"
cp "$workspace_root/kernel/ferrari-gpu.fragment" "$stage/source/host/kernel/"
cp -r "$workspace_root/kernel/modules" "$stage/source/host/kernel/modules"

# The host payload redistributes the official runc release binary, which links
# libseccomp (LGPL-2.1) statically. Upstream publishes the source of both next
# to that binary; the pinned copies are carried here unmodified.
mkdir -p "$stage/source/host/runc"
for runtime_pattern in 'downloads/runc-v[0-9.]+\.tar\.xz' 'downloads/libseccomp-[0-9.]+\.tar\.gz'; do
    mapfile -t runtime_pins < <(grep -E "^[0-9a-f]{64}  $runtime_pattern\$" \
        "$workspace_root/manifests/downloads.sha256")
    (( ${#runtime_pins[@]} == 1 )) || {
        echo "Expected exactly one pinned container-runtime source archive for $runtime_pattern." >&2
        exit 1
    }
    runtime_digest="${runtime_pins[0]%% *}"
    runtime_tarball="$local_source_root/${runtime_pins[0]#*  }"
    [[ -f "$runtime_tarball" &&
       "$(sha256sum "$runtime_tarball" | cut -d' ' -f1)" == "$runtime_digest" ]] || {
        echo "Pinned container-runtime source is missing or does not match: $runtime_tarball" >&2
        exit 1
    }
    cp "$runtime_tarball" "$stage/source/host/runc/"
done

# Some upstream AOSP project archives contain publicly known development or
# test private keys. They are not production secrets, but redistributing them
# would undermine the source offer's deliberately key-free contract and invite
# accidental fallback to a default identity. Retain each expected filename so
# references remain reviewable, replace its contents with an unmistakably
# unusable placeholder, and record the upstream byte digest for provenance.
python3 - "$stage" <<'PY'
import hashlib
import pathlib
import re
import stat
import sys

root = pathlib.Path(sys.argv[1])
private_suffixes = {".pk8", ".p12", ".pfx", ".jks", ".keystore"}
private_markers = re.compile(
    br"(?m)^-----BEGIN (?:RSA |EC |ENCRYPTED )?PRIVATE KEY-----\r?$"
)
placeholder_header = "REMARKABLE_ANDROID_PRIVATE_KEY_PLACEHOLDER\n"
records = []
for path in sorted(root.rglob("*")):
    if path.is_symlink() or not path.is_file():
        continue
    is_container = path.suffix.lower() in private_suffixes
    if not is_container and path.stat().st_size > 8 * 1024 * 1024:
        continue
    data = path.read_bytes()
    if not is_container and not private_markers.search(data):
        continue
    relative = path.relative_to(root).as_posix()
    records.append((relative, hashlib.sha256(data).hexdigest(), len(data)))
    mode = stat.S_IMODE(path.stat().st_mode)
    path.write_text(
        placeholder_header
        + "Private key bytes are intentionally absent from this source offer.\n"
        + "This filename is retained only to expose the upstream build contract.\n"
        + "Generate an independent external identity and supply it through the "
          "documented signing configuration.\n",
        encoding="utf-8",
    )
    path.chmod(mode)

ledger = root / "PRIVATE-KEY-REDACTIONS.tsv"
ledger.write_text(
    "path\tupstream_sha256\tupstream_size_bytes\treplacement\n"
    + "".join(
        f"{path}\t{digest}\t{size}\texternal-key-placeholder\n"
        for path, digest, size in records
    ),
    encoding="utf-8",
)
if not records:
    raise SystemExit("expected at least one reviewed upstream private-key fixture")
PY

cat > "$stage/PROVENANCE.txt" <<EOF
Corresponding source for the copyleft components in the locally built,
release-signed Android product of release $release_id.

Android AOSP tag: $RM_ANDROID_AOSP_TAG
Android product:  $RM_ANDROID_PRODUCT
Android variant:  $RM_ANDROID_VARIANT
Pinned manifest:  $pinned_manifest_sha256
reDroid patches:  $patch_set_sha256
Component set:   redistributed-copyleft.txt (included here)
Port source commit: $project_commit

source/android/  One directory per copyleft-bearing Android project, archived
                 at the exact pinned or recorded reDroid-patched commit used by
                 the local production build. REVISIONS.tsv binds every path to
                 its manifest and archived revisions. Project-owned patches,
                 device integration and build scripts are in source/project/.

source/host/  The copyleft software this project builds into the Android host
              payload, at the revisions its build scripts pin: iptables,
              iproute2, the minimal XOVI/QMLDiff stock-menu runtime (including
              QMLDiff's linked Rust dependency source), and the kernel
              (reMarkable's published source tarball plus this project's
              common/device-specific configuration fragments, patches and
              out-of-tree modules). source/host/runc/ holds the unmodified
              upstream source of the redistributed runc release binary and
              of the libseccomp it links statically.

source/project/  The complete tracked source of this port's exact release
                 commit, including host daemons, Android overlay applications,
                 integration scripts, patches and build files.

PRIVATE-KEY-REDACTIONS.tsv  Upstream development/test private-key fixtures
                 replaced by explicit unusable placeholders. The ledger binds
                 every redaction to its upstream path, size and SHA-256. No
                 release identity or AOSP default private key is redistributed.

This archive is published at the matching credential-free HTTPS source
endpoint. Its URL, size and digest are authenticated alongside the runtime
binaries by the installer's signed release index. See THIRD_PARTY-NOTICES.md.
EOF

cp "$pinned_manifest" "$stage/aosp-pinned-manifest.xml"
cp "$reviewed" "$stage/redistributed-copyleft.txt"
cp "$source_map" "$stage/copyleft-source-map.txt"
cp "$workspace_root/THIRD_PARTY-NOTICES.md" "$stage/THIRD_PARTY-NOTICES.md"

# Apply the signing-material boundary to the complete assembled offer, not
# merely source/project.  This also prevents a future source-map expansion from
# accidentally carrying AOSP's publicly known development .pk8 files.  Public
# certificates and public keys are source data and may remain; private material
# and a usable production sidecar may not.
python3 - "$stage" <<'PY'
import json
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
private_suffixes = {".pk8", ".p12", ".pfx", ".jks", ".keystore"}
private_markers = re.compile(
    br"(?m)^-----BEGIN (?:RSA |EC |ENCRYPTED )?PRIVATE KEY-----\r?$"
)
allowed_example = root / "source/project/config/android-signing.example.json"
placeholder = b"REMARKABLE_ANDROID_PRIVATE_KEY_PLACEHOLDER\n"
for path in root.rglob("*"):
    if path.is_symlink() or not path.is_file():
        continue
    relative = path.relative_to(root).as_posix()
    is_container = path.suffix.lower() in private_suffixes
    if not is_container and path.stat().st_size > 8 * 1024 * 1024:
        continue
    data = path.read_bytes()
    if is_container and not data.startswith(placeholder):
        raise SystemExit(f"private-key container entered source archive: {relative}")
    if data.startswith(placeholder):
        continue
    if private_markers.search(data):
        raise SystemExit(f"private PEM key entered source archive: {relative}")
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
        if path == allowed_example and "REPLACE_WITH_" in data.decode("utf-8", "strict"):
            continue
        raise SystemExit(f"production Android signing sidecar entered source archive: {relative}")
PY

archive="$output_root/corresponding-source-$release_id.tar.gz"
rm -f "$archive" "$archive.sha256"
# Sorted, ownerless and timestampless so re-running against the same tag
# produces the same bytes, and a recipient can confirm they got what was
# published rather than merely something plausible.
tar -C "$stage" --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 \
    -cf - . | gzip -n -9 > "$archive"
(cd "$output_root" && sha256sum "$(basename "$archive")" > "$(basename "$archive").sha256")

echo
echo "Corresponding source archived:"
echo "  $archive"
echo "  $(du -h "$archive" | cut -f1), sha256 $(cut -d' ' -f1 < "$archive.sha256")"
echo
echo 'Upload this archive and its checksum to the matching credential-free HTTPS source endpoint.'
