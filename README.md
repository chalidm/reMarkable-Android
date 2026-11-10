# reMarkable Android

Source for Android 13 reDroid ports to the reMarkable Paper Pro (`ferrari`)
and Paper Pro Move (`chiappa`) at their native portrait resolutions.

The port, kernel integration, runtime layers, inactive-slot composer, recovery
flow, and device-side safeguards are implemented. This source release is
strictly gated to these two devices on the supported stock releases, currently
**3.28.0.172** and **3.29.1.0**, each with the device's exact kernel and vendor
display ABI. The two are built side by side: adding a stock release does not
remove an older one. Support for 3.29.1.0 is built and verified offline and has
not yet been run on a tablet ([docs/OS_UPDATES.md](docs/OS_UPDATES.md)). Android runs at native resolution with USI 2.0 pen and
capacitive touch, keeps its data in a dedicated 8 GiB image, and remains the
normal boot target after a healthy installation. The untouched stock slot is
the vendor A/B failure fallback.

This repository contains the independently useful source of the port: authored
integration code, patches, packaging, safety tooling, pinned provenance and
licence material. It intentionally contains neither a complete AOSP checkout
nor the separate end-user installer.

## Project status

This is an independent community project: an unofficial source release for
people to audit, use and build on. It is not affiliated with or endorsed by
reMarkable AS, and it is not a supported commercial product, and compatibility must not
be inferred for another device or stock release. The build inputs are pinned,
the supported boundary is explicit, and the licence permits forks and further
development.

## Implemented baseline

- AOSP `android-13.0.0_r82`, ARM64-only, with the pinned reDroid Android 13
  patch series applied transactionally
- reMarkable 6.12.49 Ferrari or Chiappa kernel with Binder, namespaces, cgroups,
  eBPF, networking, overlayfs, SquashFS, memfd, and 4 KiB ARM64 page support
- target-specific HWC 1.5 integration at 1620 x 2160 / 228 dpi (Paper Pro) or
  954 x 1696 / 264 dpi (Move), real surface damage, and a host frame broker
  with exact tile comparison and content-aware waveforms
- GPU-backed Android composition on Paper Pro; software Android composition
  and a three-lane CPU display scanner on the GPU-less i.MX93 Move
- Quill-backed e-ink updates with a deterministic host simulator
- touch/marker calibration plus host-side predictive pen rendering and Android
  reconciliation; each finger driver exposes only axes it actually
  reports so Android does not misclassify touches as hover
- Android-to-host RPC for frontlight, refresh, suspend, power and session
  switching
- isolated reDroid OCI runtime, immutable base/custom SquashFS layers, and an
  8 GiB persistent data image
- inactive-root image construction from a verified copy of the running stock
  root: offline from a backup in the developer tooling, or cloned on the tablet
  with full read-back verification by the installer
- fail-closed A/B installation with a verified backup of the overwritten
  inactive slot, exact read-back hashes, selector rollback, persistent Android
  boot, vendor boot-failure fallback, restore/uninstall, and a read-only
  post-install smoke test
- an e-ink-first monochrome, motion-free UI layer: immutable product
  overlays, boot-provisioned defaults, and a paged black-on-white home screen
  selected as HOME before the first launcher activity (see
  [`docs/EINK_UI.md`](docs/EINK_UI.md))

The display bridge deliberately keeps the proprietary panel stack in the small
Linux host. Android never opens the panel, the eMMC or any boot-control device.
It does open a short, fixed allow-list of device nodes directly (Binder, FUSE,
the marker, touch and Hall input nodes, a GPU render node or DMA heap, and the
project's sync-fence device; see [`docs/SAFETY.md`](docs/SAFETY.md)). Frontlight,
power, standby, USB/MTP, Bluetooth and session operations go through host
brokers. Wi-Fi is not brokered: the whole radio is handed to Android's network
namespace and Android's own `wificond`/`wpa_supplicant` drive it, and Android's
Health HAL reads battery and charger state from sysfs. Android runs without
SELinux, so apps are separated only by UIDs, file permissions and seccomp; see
[`docs/SAFETY.md`](docs/SAFETY.md) for what compensates.

## Separate installer

The fail-closed GUI/CLI installer source is maintained separately:
[reMarkable-Android-Installer](https://github.com/chalidm/reMarkable-Android-Installer).
That source edition uses ordinary HTTPS downloads from an operator-configured
signed feed; it contains neither this port's runtime images nor download
credentials. Maintainer-distributed installers may use a separate authenticated
feed. The installer backs up the inactive slot to the computer (hashed and bound
to the tablet), clones the verified running supported stock root onto it,
verifies the clone by full read-back, and composes the Android host there. The
running stock root is never written; it stays the recovery anchor and is not
copied to the computer.

### Production and test distribution

Normal releases use the installer's `production` distribution mode and immutable
artifact directories. Signed catalog expiry, anti-rollback, artifact hashes,
exact device/stock-ABI checks, backups and write consent are mandatory in every
mode.

The distribution mode is not an Android build variant. Both targets use Android
`user` builds and external release signing keys, not AOSP test keys. Promoting
verified runtime bytes to the production channel changes signed distribution
metadata, not their Android privileges, firmware compatibility or signing identity.
It does not imply vendor endorsement or replace hardware validation. A release
is withdrawn through the signed catalog, not by deleting its files.
Corresponding source remains available separately.

This repository intentionally contains the preferred source for the port—not a
full AOSP checkout, proprietary reMarkable libraries, device snapshots, stock
firmware, generated APK/ODEX/VDEX files, SquashFS images, or deployable payload
archives. Pinned upstream revisions, checksums, Android/Mesa/kernel patches,
device integration source, packaging, and reproducible build scripts are all
tracked so the approach can be audited, rebuilt, and extended.

## Build and verify

The large downloaded/source/generated paths are ignored by Git; their pinned
provenance is under `manifests/`.

A clone of this repository is not sufficient to build the display stack.
`scripts/build-target.sh` requires `libqsgepaper.so`, the proprietary vendor
e-paper library, which is not redistributed here and must be taken from a
matching tablet you own. Production Android is built from the pinned local AOSP
and reDroid source checkout as a `user` product, then rebuilt by AOSP
releasetools with a maintainer-supplied release identity. The older pinned
reDroid image remains only an explicit unsigned development input.
See [THIRD_PARTY-NOTICES.md](THIRD_PARTY-NOTICES.md).

```bash
# First setup only, after restoring the checksum-pinned downloads:
./scripts/install-host-tools.sh
./scripts/install-sdk.sh
./scripts/sync-aosp.sh

# A release invocation also exports the product-specific external signing
# sidecar; see below.
RM_TARGET=ferrari RM_ANDROID_SIGNING_CONFIG=/external/keys/ferrari/android-signing.json make baseline
RM_TARGET=chiappa RM_ANDROID_SIGNING_CONFIG=/external/keys/chiappa/android-signing.json make baseline
```

`make baseline` builds and verifies the selected configuration. `RM_TARGET`
defaults to `ferrari`; the exact values live in `config/targets/*.env`. The
individual scripts remain available for targeted development builds.

Release signing material is never part of this checkout or its corresponding-
source archive. For a new release identity, first produce only the unsigned
target-files package, then generate keys into an owner-only directory outside
every source tree:

```bash
RM_TARGET=ferrari RM_ANDROID_UNSIGNED_ONLY=1 ./scripts/build-android.sh

./scripts/android-signing-policy.py generate \
  --target-files /absolute/path/to/the/generated-target-files.zip \
  --workspace-root "$PWD" \
  --aosp-root "$PWD/worktrees/aosp13" \
  --output /absolute/private/path/outside/source/ferrari-android-release-keys

RM_TARGET=ferrari \
  RM_ANDROID_SIGNING_CONFIG=/absolute/private/path/outside/source/ferrari-android-release-keys/android-signing.json \
  ./scripts/build-android.sh
RM_TARGET=ferrari ./scripts/prepare-runtime.sh
RM_TARGET=ferrari ./scripts/build-host-payload.sh
```

Repeat the unsigned target-files and key-generation step for `RM_TARGET=chiappa`;
its exact package/AVB requirement digest intentionally has a separate sidecar.
The checked-in `config/android-signing.example.json` is an unusable shape
example only. The policy requires an exact identity map, private 0600 files in
an external 0700 directory, and rejects every known AOSP development-key
fingerprint. A production payload also refuses a non-pristine Android data
image, so old shared-UID assignments or user data cannot enter a release.
The generated `signed-target-files.zip` keeps the signed containers for audit,
but replaces APK/APEX/OTA/AVB key-path metadata with explicit “external key not
included” placeholders. It cannot be reused to sign a new release; downstream
builders must supply their own external key set against fresh unsigned
target-files.

`make verify-build` is offline and does not contact a device. It checks pinned
source state, the target's verified kernel boot image and DTBs, ARM64 host binaries,
the locally built Android 13 product, native geometry, runtime layers, OCI
isolation, checksums, the deployable payload, host unit/integration tests, and
deployment safety tests.

The frame path, pen path, refresh policy, CPU and memory design are documented
in [`docs/PERFORMANCE.md`](docs/PERFORMANCE.md); runtime privilege limitations
remain explicit in [`docs/SAFETY.md`](docs/SAFETY.md).
The Move's official kernel/AHAB flow and CPU-only graphics boundary are
documented separately in [`docs/PAPER_PRO_MOVE.md`](docs/PAPER_PRO_MOVE.md).

`build-android.sh` exports the completed product images and the small
device-specific integration set to a checksummed target artifact directory. After final
verification, the large AOSP `out/` intermediate tree can therefore be removed
without discarding the deployable/runtime inputs or the proof of the full build.

The final inactive-root image cannot be constructed honestly without verified
stock-root backups from the tablet. It is built offline later from the
ABI-matched running-stock backup with `scripts/build-android-host-image.sh`;
that script refuses to proceed until it has audited the exact source image for
inherited boot-state writers. The result is written only to the other slot,
whose original image remains preserved in both recovery backup sets.

## Repository layout

| Path | Purpose |
| --- | --- |
| `android/` | target HWC/frame clients, companion app, input calibration, e-ink UI overlays and launcher |
| `host/` | display/control/ink brokers, Quill adapter, simulator, slot tool |
| `kernel/` | minimal Android/reDroid kernel configuration delta |
| `runtime/` | isolated ARM64 OCI runtime definition |
| `packaging/` | systemd, udev, runtime preparation, first-boot safeguards |
| `deployment/` | fail-closed host orchestrator and authored device smoke test |
| `scripts/` | reproducible builds, packaging, recovery gate, verification |
| `docs/` | architecture, safety model, provenance, and device bring-up runbook |
| `manifests/` | pinned revisions and checksums |

## Hardware boundary

Continue only through [the device bring-up runbook](docs/DEVICE_BRINGUP.md).
Never assume which physical slot contains stock or Android: every persistent
deployment or boot-selection operation requires fresh slot, OTA, backup, hash,
and recovery checks.

A local device snapshot contains proprietary reMarkable binaries and is
ignored by Git. Do not redistribute it.

## Licence

Copyright (C) 2026 Chalid Raqami

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program. If not, see <https://www.gnu.org/licenses/>.

Portions of this repository are licensed under Apache-2.0, GPL-2.0-only or
MIT. SPDX identifiers, the path map and complete texts are in
[THIRD_PARTY-NOTICES.md](THIRD_PARTY-NOTICES.md) and [LICENSES/](LICENSES/).
Each binary release publishes its exact corresponding-source archive and
checksum at the credential-free HTTPS source endpoint named by the installer's
signed index. That index authenticates the archive's URL, size, and digest.
See [SOURCE.md](SOURCE.md).
