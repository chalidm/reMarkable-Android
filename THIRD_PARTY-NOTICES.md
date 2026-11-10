# Third-party notices

This product includes software developed by third parties. The components
listed below are distributed under their own licences and copyrights, which
are stated here.

Except where noted, this project is licensed under GPL-3.0-or-later,
Copyright (C) 2026 Chalid Raqami. See [LICENSE](LICENSE).

Runtime distributions contain GPL- and LGPL-licensed software. The matching
credential-free source endpoint carries `corresponding-source-<release>.tar.gz`
with an exact checksum, and the signed installer index authenticates and
exposes the archive to every binary recipient. See *Corresponding source*
below.

Authored and redistributed source files carry SPDX identifiers. Patch series
retain the licence of the upstream work they modify, as mapped below. Complete
licence texts are in `LICENSES/`.

## Licence map

| Path | Licence |
| --- | --- |
| `host/`, `scripts/`, `packaging/`, `deployment/`, `diag/` | GPL-3.0-or-later |
| `android/vendor/remarkable/ferrari/` (`com.remarkable.*` applications) | GPL-3.0-or-later |
| `android/vendor/remarkable/ferrari/` (HAL modules, `systemui/`) | Apache-2.0 |
| `android/vendor/remarkable/ferrari/framebridge/include/rm_sync_fence.h` | GPL-2.0-only WITH Linux-syscall-note |
| `android/patches/android-13.0.0_r82/` | Apache-2.0 |
| `android/patches/mesa-24.0.8/` | MIT |
| `kernel/patches/`, `kernel/modules/`, `host/tools/rm_sync_fence_test.c` | GPL-2.0-only |
| `kernel/support/` (C sources, headers and kernel patches) | GPL-2.0-only |
| `kernel/support/` (Rust tools, scripts and configuration) | GPL-3.0-or-later |
| `quill/patches/` | MIT |
| `xovi/appload-apps/` | GPL-3.0-or-later |
| `xovi/stock-menu/` | GPL-3.0-or-later |

## Components

### Linux kernel

Source: https://github.com/reMarkable/linux-imx-rm
Version: 6.12.49 (`linux-imx-rel-5.8-xenu-3.28.0.172-2418a6dae57b` and
`linux-imx-rel-6.0-y-3.29.1.0-eadc2c7b4701`, one per supported stock release)
Licence: GPL-2.0-only
Copyright: (C) Linus Torvalds and others

Referenced by `kernel/patches/`, `kernel/ferrari-android.fragment` and the
target and stock-base configurations. Each
tarball is pinned in `manifests/sources.lock.json` and its checksum recorded in
`manifests/downloads.sha256`. The stock ABIs are
`6.12.49+git-imx8mm-ferrari-g2418a6dae57b` (Paper Pro) and
`6.12.49+git-imx93-chiappa-g2418a6dae57b` (Paper Pro Move) for stock
3.28.0.172, and `6.12.49+git-imx8mm-ferrari-geadc2c7b4701` and
`6.12.49+git-imx93-chiappa-geadc2c7b4701` for stock 3.29.1.0. A release built
for a stock base redistributes the kernel built from that base's archive, and
the corresponding-source archive carries every pinned kernel archive. The Move uses the
official `chiappa_defconfig`/`chiappa.its` and reMarkable/NXP IMX9 AHAB image
flow.

`kernel/modules/rm_sync_fence/` is an out-of-tree Linux kernel module and is
GPL-2.0-only.

### Android Open Source Project

Source: https://android.googlesource.com (`android-13.0.0_r82`)
Licence: Apache-2.0
Copyright: (C) The Android Open Source Project

Referenced by `android/patches/android-13.0.0_r82/`, which contains patches
against `frameworks/base`, `frameworks/native` and `hardware/interfaces`.

`android/vendor/remarkable/ferrari/systemui/EinkNavButtonView.java` is derived
from AOSP SystemUI.

### Broadcom Bluetooth vendor interface

File: `android/vendor/remarkable/ferrari/bluetooth/include/bt_vendor_lib.h`
Licence: Apache-2.0
Copyright: (C) 2009-2012 Broadcom Corporation

### AOSP and reDroid Android product

Source: https://source.android.com/ and https://github.com/remote-android/
Licence: Apache-2.0 for reDroid's own code. The locally built product is a
mixed-licence AOSP build containing Apache-2.0, BSD, MIT, MPL, zlib and OpenSSL
components alongside GPL-2.0, LGPL and GPL-2.0-with-Classpath-Exception ones.

The exact Android projects are pinned by commit in
`manifests/aosp-redroid-13-pinned.xml`; the reDroid patch set is applied before
the tracked device and framework patches. Production uses a `user` build and
AOSP releasetools with maintainer-owned release identities stored outside all
source trees. Neither those identities nor a default AOSP test key is selected
by the public source.

The product carries its generated attribution internally. Its copyleft
components are enumerated in
`manifests/redistributed-copyleft-ferrari.txt`, audited by
`scripts/audit-redistributed-licences.sh`, and mapped to their exact Android
projects in `manifests/copyleft-source-map-ferrari.txt`.

### Quill

Source: https://github.com/MaximeRivest/quill
Licence: MIT
Copyright: (C) 2026 Maxime Rivest

Referenced by `quill/patches/` and pinned in `manifests/repositories.tsv`. The
upstream repository's `CLEANROOM.md` records the provenance of its framebuffer
adapter.

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.

### XOVI stock-menu runtime and AppLoad application

The host payload includes a minimal open-source XOVI stack so the
broker-owned same-slot stock session always has a visible Android return item,
even when AppLoad is not installed:

| Component | Source and revision | Licence |
| --- | --- | --- |
| XOVI v0.3.3 | https://github.com/asivery/xovi @ `0c8d5269b55c851901d4e4a754dc2d7deab40b17` | GPL-3.0-only |
| qt-resource-rebuilder | https://github.com/asivery/rm-xovi-extensions @ `7874154dba6793cc68a15fae0fb9dd272c4ed20a` | GPL-3.0-only |
| QMLDiff | https://github.com/asivery/QMLDiff @ `25681c3cc7addb93fdbb41ceac1f1bdce8b2625d` | GPL-3.0-only |

QMLDiff and its Rust dependencies are statically linked into the resource
rebuilder. Their exact source is included in the matching corresponding-source
archive. Runtime licence texts and revision notices are installed under
`/usr/share/licenses/remarkable-android-stock-menu/`.

The menu `.qmd`, fixed-function QML bridge, and small optional
switch-to-Android AppLoad application are original project code under
GPL-3.0-or-later. The implementation uses XOVI/QMLDiff's published extension
format; it copies no Vellum or reManager code. No rm-appload binary is bundled,
and owner-supplied extensions retain their own licences.

### iptables

Source: https://netfilter.org/projects/iptables/
Licence: GPL-2.0

Built by `scripts/build-iptables.sh` and included in the Android host image.

### iproute2

Source: https://git.kernel.org/pub/scm/network/iproute2/iproute2.git
Licence: GPL-2.0

Built by `scripts/build-iproute2.sh` and included in the Android host image.

### runc and libseccomp

Source: https://github.com/opencontainers/runc (runc v1.4.2) and
https://github.com/seccomp/libseccomp (libseccomp 2.6.0)
Licence: Apache-2.0 (runc), LGPL-2.1 (libseccomp)

The Android host image includes the official runc release binary for ARM64,
checksum-pinned in `manifests/downloads.sha256` and not modified or rebuilt
here. That binary links libseccomp statically. The unmodified source archives
upstream publishes with the same release are pinned alongside it and included
in the corresponding-source archive under `source/host/runc/`.

## Corresponding source

Runtime distributions include GPL- and LGPL-licensed software. Each matching
credential-free HTTPS source endpoint therefore includes the source itself,
not merely a written offer, as `corresponding-source-<release>.tar.gz` with an
exact checksum. The signed release index authenticates its URL, size, and
digest alongside the binaries, so the source accompanies the binaries rather
than depending on a request. [SOURCE.md](SOURCE.md) lists the published
archives with their URLs and checksums.

It covers all three bodies of copyleft software in a release:

- this port repository's complete tracked release source, including host
  daemons, Android overlay applications, device integration, patches and
  kernel modules;
- separately fetched source for `iptables`, `iproute2`, the Android slot's
  Linux kernel, XOVI, qt-resource-rebuilder, QMLDiff and QMLDiff's linked Rust
  dependencies, from the revisions pinned in the manifests and build scripts,
  and the upstream source of the redistributed runc binary and its libseccomp;
- the copyleft components inside the locally built AOSP/reDroid Android product,
  enumerated in `manifests/redistributed-copyleft-ferrari.txt` and mapped to
  their upstream projects in `manifests/copyleft-source-map-ferrari.txt`.

`scripts/archive-copyleft-source.sh` assembles the archive from the exact local
checkout used for production. It validates the pinned manifest, completed
reDroid patch transition, and a per-project revision ledger before archiving or
reusing any Android source. `scripts/audit-redistributed-licences.sh` runs as
part of `make verify-build` and fails if the product's copyleft component set
ever stops matching the reviewed one.

OpenJDK, `libcore` and ART are GPLv2 **with the Classpath Exception**. They are
listed as `GPL-CPE` in the component manifest; the archive carries the exact
`art`, `libcore`, `external/oj-libjdwp`, and related project source revisions
used by the build. The Classpath Exception changes linking terms; the archive
still carries the source itself.

## Components not redistributed

The following are required to build or run this project and are not included
in this repository. `.gitignore` excludes `device-snapshot/`, `images/`,
`downloads/`, `sources/`, `toolchains/` and `worktrees/`; only checksums under
`manifests/` are committed.

- `libqsgepaper.so` — proprietary e-paper library, © reMarkable AS
- reMarkable device firmware and system binaries
- the reDroid OCI base image
