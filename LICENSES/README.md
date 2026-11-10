# Licence texts

This repository contains a GPL-3.0-or-later project plus patches and source
files that retain compatible upstream licences. `THIRD_PARTY-NOTICES.md` is the
authoritative path-to-licence map; SPDX identifiers on individual source files
take precedence for the file they annotate.

- `GPL-3.0-or-later.txt` covers the project's authored host, application,
  packaging, deployment and build code unless a file says otherwise.
- `GPL-3.0-only.txt` covers the pinned XOVI, qt-resource-rebuilder and QMLDiff
  components bundled for the broker-owned stock menu.
- `Apache-2.0.txt` covers Android Open Source Project patches and the Ferrari
  Android HAL/SystemUI files marked Apache-2.0.
- `GPL-2.0-only.txt` covers Linux kernel patches and modules. The copied Linux
  UAPI sync-fence header retains its declared exception, whose exact standard
  text is in `Linux-syscall-note.txt`.
- `MIT.txt` covers the Quill patch series and the Mesa patches, following the
  upstream licence of each.

Patch files are distributed under the licence of the upstream work they
modify, as recorded in `THIRD_PARTY-NOTICES.md`; applying a patch does not
relicense the surrounding upstream project.
