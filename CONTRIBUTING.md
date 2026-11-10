# Working on the port

This repository is the preferred source for the Paper Pro Android port, not a
mirror of AOSP and not an artifact host. Fork it to experiment with display
policy, Android integration, kernel support, packaging, or a newer pinned base.
The end-user installer is maintained separately in
[`reMarkable-Android-Installer`](https://github.com/chalidm/reMarkable-Android-Installer).

## Source workflow

1. Keep upstream revisions and checksums immutable in `manifests/` and
   `config/target.env`.
2. Put AOSP changes in `android/patches/<tag>/`, Linux changes in
   `kernel/patches/`, and Quill changes in `quill/patches/`; do not commit a
   full upstream checkout.
3. Keep editable Ferrari-specific source under `android/vendor/remarkable/`,
   `host/`, `packaging/`, or the other existing authored-source directories.
4. Never commit proprietary reMarkable binaries, device snapshots, backups,
   credentials, user data, generated build trees, APK/ODEX/VDEX files, runtime
   images, or payload archives.
5. Preserve the native 1620 × 2160 portrait display at 228 dpi unless creating
   an explicitly separate target.

Run `make test` and `make verify-source` for changes that do not need the full
Android/toolchain inputs. A release build uses `make baseline`, followed by
`make verify-build`; see `docs/DEVICE_BRINGUP.md` before any authorized device
phase. Host-only work never grants permission to contact a tablet.

`make verify-source` scans tracked working files, staged bytes and locally
available Git history for private material. History scans refuse shallow
checkouts; use a full clone or fetch complete history with
`git fetch --unshallow`. CI uses `fetch-depth: 0`.
Before publishing, run the gate on the exact branch being pushed with all
branches and tags intended for publication present locally.
A scanner cannot identify every secret: review the
diff and selected history too. If a real credential was already published,
revoke it; deleting its current file does not remove it from Git history.

## Bug reports and community feedback

Use the public issue templates for reproducible port bugs, questions and
feedback. Include the tablet model, stock OS version, port release/commit,
reproduction steps and expected versus actual behavior. Installer-only issues
belong in the separate installer repository linked above.

Public issues are visible to everyone. Inspect and redact logs and screenshots
before attaching them; never include passwords, keys, serial numbers, account
details, notes or recovery backups. Report security-sensitive failures through
the private route in [SECURITY.md](SECURITY.md), not a public issue.

## Licensing

Add an SPDX identifier and copyright line to new source. Modifications to
upstream projects retain their upstream licence; update
`THIRD_PARTY-NOTICES.md` when adding a new component or licence family. Do not
copy code into this tree if its terms are unknown or incompatible. Complete
licence texts and the current path map are under `LICENSES/`.
