# Corresponding source

The authored source, patches, manifests, and build tooling for this port are
browsable in this repository. Runtime releases also redistribute copyleft
components from the Android base and host payload, so every binary release has
a corresponding-source archive.

## Where to download it

Each release has its own archive and an adjacent SHA-256 file on a
credential-free HTTPS source endpoint. They sit in a directory named for the
port commit the release was built from:

```text
https://raqami.io/files/reMarkable-Android/sources/<port-commit>/corresponding-source-<runtime-channel>-<android-product>-<aosp-tag>.tar.gz
https://raqami.io/files/reMarkable-Android/sources/<port-commit>/corresponding-source-<runtime-channel>-<android-product>-<aosp-tag>.tar.gz.sha256
```

Archives published so far:

| Port commit | Archive | Size | SHA-256 |
| --- | --- | --- | --- |
| `0564b07` | [`corresponding-source-android13-redroid_arm64_only-android-13.0.0_r82.tar.gz`](https://raqami.io/files/reMarkable-Android/sources/0564b07/corresponding-source-android13-redroid_arm64_only-android-13.0.0_r82.tar.gz) | 576,705,712 bytes | `f7e5f6f5cb8e95c6e63d6d1007020bf9fdb44a0cdaf3bf7f8b300840dfc7e252` |

Check a download with `sha256sum -c` against the adjacent `.sha256` file.

After the installer authenticates the signed release index, it also offers a
**Download the Android source** link. The archive's URL, size and SHA-256 come
from that signed metadata. The archive is not needed for installation and is
never downloaded automatically.

## Availability

This is a hobby project. The archives are hosted on a best-effort basis and
nothing here promises how long an archive stays online or that it will not be
replaced. If an archive cannot be downloaded, you can open an issue in this
repository.

## Release commits and this repository

The port commit in an archive's path and in its `PROVENANCE.txt` names the
commit the release was built from. This repository is published as a snapshot
and does not preserve that commit id, and it can be ahead of the newest
release. The archive's `source/project/` holds the complete tracked source of
the release commit and is the source of record for that release.

## Contents

The archive includes:

- the complete tracked port source at the release commit;
- source for every copyleft-bearing Android project in the locally built
  release product, at its exact pinned or recorded reDroid-patched commit;
- the pinned iptables and iproute2 source used by the host payload; and
- reMarkable's published kernel source plus this port's configuration,
  patches, and out-of-tree modules.

## Rebuilding an archive

Release maintainers can rebuild an archive from a clean publication checkout
without downloading sources already held in a development checkout:

```sh
RM_CORRESPONDING_SOURCE_LOCAL_ROOT=/path/to/development-checkout \
  ./scripts/archive-copyleft-source.sh /path/to/output \
  --reuse-archive /path/to/previous-complete-source.tar.gz
```

The previous archive must match its adjacent SHA-256, pinned Android manifest,
reDroid patch-set digest, source map, and exact per-project revision ledger.
Ignored local Git clones are accepted only at the revisions pinned by this
release, and the cached kernel source must match the tracked checksum. All
tracked project source and release metadata still come from the clean
publication checkout. Android release keys and the production signing sidecar
are deliberately excluded; only the unusable placeholder contract is present.
Publicly known AOSP development/test private-key fixtures found in mapped
upstream projects are also replaced by unusable text placeholders. The archive
keeps their filenames for build-contract review and records the original path,
size, and SHA-256 in `PRIVATE-KEY-REDACTIONS.tsv`; downstream release builders
must provide an independent external signing identity.
