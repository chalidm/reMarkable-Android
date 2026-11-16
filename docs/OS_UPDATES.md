# Stock OS updates

The port supports a fixed set of stock reMarkable OS releases. Each one is a
*stock base*: an exact, separately pinned build input for both tablets. The
supported bases are listed in `config/stock-bases.env`:

| Stock release | Vendor kernel source | Host cgroup layout | Panel-library layout | Verification |
| --- | --- | --- | --- | --- |
| 3.28.0.172 | `2418a6dae57b` | hybrid (cgroup v1 controllers) | PMode invoker `0xf0` | run on a Paper Pro; see `SECURITY.md` for the Move |
| 3.29.1.0 | `eadc2c7b4701` | unified (cgroup v2) | PMode invoker `0x150` | built and verified offline; attended tablet test pending |

Support is additive. Adding a base does not remove an older one: a tablet that
stays on 3.28.0.172 keeps installing and updating Android while a tablet on
3.29.1.0 receives the payload built for it. A base is removed only on purpose
(see *Ending support for a base*).

A tablet is compatible only when its device family, stock version, kernel
release and Quill digest equal one base exactly. A different device family,
kernel, Quill build or OS version is not compatible merely because it happens
to boot.

## How a base is selected

Two switches select a complete build:

- `RM_TARGET` (`ferrari` or `chiappa`) selects the tablet. Its constants live in
  `config/targets/<family>.env` and never name a stock release.
- `RM_STOCK_BASE` selects the stock release. Everything that moves with the
  stock OS lives in `config/stock/<family>-<release>.env`: the stock kernel and
  Quill pins, the panel-library layout, the host cgroup layout, the kernel
  source archive, the device snapshot and its manifest, the reviewed boot-writer
  and third-party manifests, the boot configurations the bootloader selects, the
  sidebar menu patch and any additional Android-slot unit masks.

Scripts source `config/target.env`, which combines the two. Without
`RM_STOCK_BASE` the default from `config/stock-bases.env` applies.

```sh
RM_TARGET=ferrari RM_STOCK_BASE=3.28.0.172 ./scripts/build-kernel.sh
RM_TARGET=ferrari RM_STOCK_BASE=3.28.0.172 ./scripts/build-target.sh
RM_TARGET=ferrari RM_STOCK_BASE=3.28.0.172 ./scripts/build-stock-menu.sh
RM_TARGET=ferrari RM_STOCK_BASE=3.28.0.172 ./scripts/build-host-payload.sh
RM_TARGET=ferrari RM_STOCK_BASE=3.28.0.172 make verify-build
```

The kernel, host services, sidebar menu and host payload are built once per
tablet and base, under `build/stock-<release>/<family>/`, so the outputs of two
bases never mix. The signed Android images depend only on `RM_TARGET`; every
base of a tablet packages the same images, and adding a base does not require
rebuilding Android or changing its signing identity. An existing development
installation must retain compatible Android signing keys when preserving its
app data.

`scripts/verify-stock-base-payload.sh` (run by `make verify-build`) proves that
a built payload belongs to the selected base: kernel release, module tree, boot
image, boot configurations, kernel source pin, panel-library digest and layout,
cgroup overlay and menu patch. A payload assembled from another base's outputs
fails there instead of on the tablet.

## What differs between the supported bases

### 3.28.0.172

The kernel is built from the published `2418a6dae57b` source for both tablets.
The Move USB IPL fix is upstream. Android keeps uncompressed kernel modules so
their installed paths continue to match the runtime audits. Stock systemd 255
runs in hybrid mode and the container uses the cgroup v1 controllers.

### 3.29.1.0

- **Kernel.** Same 6.12.49 version from the newer vendor commit
  `eadc2c7b4701`. The vendor configuration no longer signs modules during the
  build, so `kernel/ferrari-android.fragment` turns signing back on; Android's
  modules are signed with the build's own key as before. The Move device tree
  changed and is pinned separately for this base.
- **cgroups.** Stock systemd 259 only supports the unified cgroup v2 hierarchy.
  The container service delegates its cgroup
  (`packaging/stock-overlays/cgroup-unified`), `oci-device-policy` renders the
  container below it and translates the resource limits, `runtime-prepare`
  skips the v1 controller mounts, `rm-android-sessiond` confirms a freeze from
  `cgroup.events` and withdraws a freeze request that runc gave up on, and the
  guest's low-memory killer works without per-app memory cgroups and reads the
  v2 memory and swap files. Android's init creates a process group for every
  service it starts, as a directory in the v2 tree mounted at `/sys/fs/cgroup`.
  On a unified host that tree is the one runc mounts, so `oci-device-policy`
  renders it writable and adds a cgroup namespace that confines it to the
  container's own cgroup, and `runtime-prepare` sets the `nsdelegate` mount
  option so the container cannot rewrite the limits of that cgroup. With the
  read-only mount of the v1 layout, init cannot start a single service and
  Android shuts down within seconds. CPU priority is carried by service weights instead
  of nice values. Every payload carries both code paths and decides from the
  running host, so the same scripts serve both bases. `docs/PERFORMANCE.md`
  lists where the v2 limits differ from v1.
- **Panel library.** All bound symbols are present. The private offset of the
  delayed-PMode invoker moved from `0xf0` to `0x150`; the timer offset is
  unchanged. Both are compiled in from the stock-base file, and the shim still
  refuses to act unless the vtable and timer it finds there agree. The screen
  mode enumeration gained values after the ones the port uses.
- **Sidebar.** The `FocusScope` and `ArkControls.SidebarItem` anchors the
  Android return button attaches to are unchanged, so both bases use
  `xovi/stock-menu/remarkable-android-menu.qmd`.
- **Boot image.** The boot configuration names the bootloader selects are
  unchanged. The Paper Pro's `/boot/fitImage` is now a regular file rather than
  a link to a versioned name; nothing in the port depends on that name.
- **Stock units.** `mdm-software-force-restart.service` can reboot the tablet
  for a pending stock update before hibernation. It is masked in the Android
  slot through `RM_STOCK_EXTRA_SLOT_MASKS`.
- **Bootloader.** The stock update installs a newer vendor U-Boot 2025.04 build
  (`caca3f2591c5`, previously `a8ec0b6d5d53`). Its update scripts are
  byte-identical and its boot-selection, failure-counter and boot-configuration
  strings are unchanged; the readable difference is the removal of an Android
  boot-image parser the port never used. This is a comparison of the published
  binaries, not of source.

The stock Android return button follows the sidebar structure. Verify an
Android → reMarkable → Android round trip on each tablet and base: boot health
alone does not exercise this menu. Device checks also require the running
display process to confirm that delayed refresh suppression is active.

## Why updates are disabled

The vendor updater writes the inactive A/B root and then changes activation
state. While Android occupies that slot, an ordinary stock OTA can overwrite
the Android host or leave selector/failure-counter state inconsistent.

Before Android is selected, `prepare-stock`:

- cancels supported staged OTA state through the stock update manager's D-Bus
  API;
- writes `AutoUpdate=false` to Xochitl's shared configuration while preserving
  the prior value;
- enables XOVI's autonomous-start kill switch when applicable; and
- runtime-masks known updater/OTA shutdown units for the current stock session.

Repeating preparation preserves an already stopped, runtime-masked updater
when the firmware update state is idle.

The active stock root is never remounted or edited for this policy. Persistent
unit masks are installed only in the disposable Android host. Uninstall
restores the saved preference and removes installer-owned policy files.

## Returning to stock

Do not enable or accept a stock OTA while the other slot contains the only
working Android host. First use the documented restore/uninstall flow so both
root slots and the selector have an intentional stock state, then allow the
vendor update process to operate normally.

An unexpected power cycle during a temporary stock session clears runtime
masks. The session broker and installer therefore re-check OTA state before any
new Android boot selection; a pending or ambiguous update blocks the operation.

## Supporting another stock release

A new stock release becomes one more base next to the existing ones. Work
through this list for both tablets; nothing here edits an existing base.

1. **Obtain the release.** Download the official update image for each tablet,
   check its published checksum and unpack its root filesystem read-only into
   an ignored work directory. Vendor files are inspected and compared, never
   tracked or redistributed.
2. **Kernel source.** Find the vendor's published kernel source for the release
   and pin the archive in `manifests/downloads.sha256`,
   `manifests/sources.lock.json` and `manifests/repositories.tsv`. Confirm that
   `kernel/patches` still applies and compare the vendor configuration against
   the `kernel/*.fragment` files; a vendor option that changes module paths,
   compression or signing needs an explicit line there.
3. **Device snapshot.** Place the panel library, `os-release` and the kernel
   banner under `device-snapshot/<release>/<family>/` (ignored) and write
   `manifests/device-files-<family>-<release>.sha256`.
4. **Panel library.** Record its digest. Confirm that every symbol the shim
   binds is still exported, read the delayed-PMode invoker and timer offsets
   from the `EPFramebufferAcep2` and `Acep2_PModeInvoker` constructors, and
   check that the screen-mode values the port uses kept their numbers.
5. **Boot-state writers.** Run `scripts/audit-stock-boot-writers.sh` on the
   unpacked root and review the result into
   `manifests/stock-boot-writers-<family>-<release>.sha256`. Add the (possibly
   empty) `manifests/inherited-third-party-<family>-<release>.sha256`. The
   inactive-root builder must reach zero unknown boot-state writers.
6. **Boot image.** List the stock boot configurations with
   `scripts/fit-configurations.py <stock boot image>` and record them in
   `RM_STOCK_FIT_CONFIGURATIONS`. For the Move, pin the device tree digest when
   the vendor source changes it.
7. **Bootloader.** Compare the bootloader and the update scripts in the update
   image with the previous base. A change to slot selection, the failure
   counter or the boot-image format needs its own review before anything is
   built; `rm-slotctl` and the acknowledgement units depend on that behaviour.
8. **systemd and units.** Set `RM_STOCK_CGROUP_HIERARCHY` from the stock
   systemd build (`hybrid` or `unified`). Compare the unit set with the previous
   base; a new unit that writes boot state, starts an update or reboots for one
   goes into `RM_STOCK_EXTRA_SLOT_MASKS`.
9. **Sidebar menu.** Check that the anchors in the selected menu patch exist in
   the release's sidebar. If they moved, add a new patch file and select it with
   `RM_STOCK_MENU_PATCH`; do not edit a patch another base uses.
10. **Configuration.** Create `config/stock/<family>-<release>.env` for both
    tablets and add the release to `RM_STOCK_BASES`. Move
    `RM_STOCK_BASE_DEFAULT` when the release should be the default build. A
    behavioural difference belongs behind a key in these files or behind a
    runtime check of the running host, never behind a version comparison in a
    script.
11. **Build and verify.** Build the kernel, host services, sidebar menu and
    host payload for each tablet on the new base and run `make verify-build`
    for each. Rebuild the existing bases as well: they share the scripts.
12. **Release.** Publish one signed catalog entry per tablet and base (the
    installer's feed builder takes `--stock-base`). The installer learns the
    base, its pins and its extra unit masks from the catalog; it needs a new
    build only when the catalog schema changes. The corresponding-source archive
    carries the kernel archive of every supported base.
13. **Tablet test.** Offline verification cannot replace an attended run on
    each tablet: first boot and acknowledgement, passcode unlock, the
    Android → reMarkable → Android round trip, freeze and resume, sleep and
    hibernation, Wi-Fi, USB and a return to stock. Record the result in the
    table above, and add the release to `shipped_stock_bases` in
    `scripts/verify-public-source.sh` once it has shipped.

Never bypass a mismatch by changing only the displayed version string or
loosening preflight checks.

## Ending support for a base

Removing a base is a deliberate decision, not a side effect of adding one.
Remove the release from `RM_STOCK_BASES` and `shipped_stock_bases`, delete its
`config/stock/` files and manifests, and stop publishing its catalog entries.
Tablets that already run Android on that base keep working but receive no
further updates until their stock OS is updated.

## Recovery after an overwrite

If stock has already replaced the Android slot, keep the healthy stock slot
selected. Do not boot the partial Android root. Use device-bound backups to
restore the inactive root or perform a complete compatible installation, then
read it back before selecting it. An uncertain selector or two unhealthy roots
requires the official recovery route, not ad-hoc bootloader commands.
