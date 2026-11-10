# Build-input inventory

All downloadable inputs are pinned in `manifests/sources.lock.json` and
`manifests/downloads.sha256`. Generated trees and proprietary inputs are
ignored by Git.

## Public upstream inputs

- AOSP Android 13 at `android-13.0.0_r82`, resolved to a commit-level manifest
- reDroid Android 13 manifests, patches, device reference and ARM64 OCI base
- Mesa 24.0.8 source for the Paper Pro Ferrari EGL/etnaviv patch set
- reMarkable's published Paper Pro and Paper Pro Move Linux/U-Boot source,
  plus the official Cortex-A55 SDK used for the Move's IMX9 AHAB wrapper
- pinned Android iproute2 and iptables source used for ARM64 host tools
- pinned Quill and e-paper integration references
- Google's `repo` launcher and Git LFS client

The scripts fetch or verify these inputs rather than copying their full source
trees into this repository. A distributed runtime is accompanied by the exact
corresponding-source archive described in `THIRD_PARTY-NOTICES.md`.

## Owner-supplied device inputs

The display adapter links to the matching tablet's proprietary
`libqsgepaper.so`. The inactive-root composer also needs the user's own stock
root backup of a supported stock release. These files are not redistributable and are never tracked.

The read-only snapshot used by the build contains only the target panel
library and audited stock OS/kernel identity files.
FIT images and modules are built from pinned public kernel source; firmware,
waveform and colour tables are inherited from the owner's verified stock-root
backup during offline composition. Collection must exclude documents,
notebooks, account data, network credentials, SSH material, certificates,
tokens, machine identity, encrypted data partitions and eMMC boot areas.

## Generated outputs

APKs and their matching ODEX/VDEX files, kernel/FIT output, SquashFS layers,
host payloads, data images and installer feed artifacts are generated locally
and ignored. Deployable artifacts always carry exact-basename SHA-256 sidecars.
