# Device bring-up runbook

This is the developer runbook (`deployment/rmdeploy.py`) for a source build. The
separate public installer follows the same safety principles but not every step:
it takes one backup (the inactive slot) and clones the running stock root on the
tablet instead of composing from a backup of both roots. Complete every gate in
order from a developer-unlocked boot of a supported stock release (`OS_UPDATES.md`), with `RM_STOCK_BASE` set to that
release for every build and tool below. A failed gate means stop, keep or restore stock selection, and
correct the host-side cause before retrying.

Never write an eMMC boot area, U-Boot, the partition table, active stock root
or encrypted user-data partition. Do not infer slot letters from an earlier
device: every command must use the fresh inventory.

## Gate 0: offline verification

```sh
make verify-build
```

This gate performs no device access. Keep the exact verified outputs and their
basename checksum sidecars together.

## Gate 1: stock inventory

Verify the tablet's SSH host-key fingerprint through a trusted channel and
place the key in your known-hosts file before connecting. Developer scripts
require strict verification; `RMDEPLOY_SSH_KNOWN_HOSTS` and
`RMDEPLOY_SSH_IDENTITY` select explicit absolute files for the Python tool.
The shell tools use `RM_ANDROID_SSH_KNOWN_HOSTS` and `RM_ANDROID_SSH_IDENTITY`.
Do not disable host-key checking to get past a changed-key warning.

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-recovery.json
```

Preflight is read-only. It requires the selected target identity, the selected stock release and its
exact kernel/Quill ABI, developer unlock, running-root/selector agreement,
read-only active stock, unmounted inactive root, clean stock counter, adequate
battery/storage and required host commands. The owner-only inventory stores a
one-way eMMC CID hash to bind every later operation to the same tablet.
The CLI reports success without printing that device-bound inventory to the
terminal. Keep the inventory and backups private, even though the CID is hashed.

Inventories used for mutation expire after 15 minutes. Backup, deploy, asset,
prepare-stock, restore and boot operations repeat the physical device and slot
checks immediately before executing.

## Gate 2: recovery attestation

Enter the tablet's official USB recovery mode and run only the pinned
detect-only wrapper:

```sh
./scripts/verify-recovery-route.sh \
  --output build/device/recovery-attestation.json \
  --confirm detect-only:${RM_TARGET:-ferrari}
```

It must detect exactly one tablet. The wrapper never invokes recovery
restore/reset. Return to a normal stock boot afterward. Keep the recovery host,
attestation and cable available until Android has passed its health gate.

## Gate 3: two-root backups

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-backup.json

python3 deployment/rmdeploy.py backup \
  --inventory build/device/inventory-backup.json \
  --output build/device/stock-roots
```

The second command first prints its operation-specific confirmation. Repeat it
only with `--execute --confirm '<printed value>'`. It streams root A and root B,
checks their exact sizes and writes checksum sidecars plus the bound inventory.

Copy the complete backup directory to independent storage and verify all
sidecars there. A single-root backup does not satisfy the gate.

## Gate 4: compose the inactive Android host

Build the host payload and compose a local image from the backed-up running
stock root. Outputs that depend on the stock release are written below
`build/stock-<release>/<family>/`; the examples use `STOCK_BUILD` for that
directory:

```sh
export RM_TARGET=ferrari RM_STOCK_BASE=3.29.1.0
STOCK_BUILD="build/stock-$RM_STOCK_BASE/$RM_TARGET"

./scripts/build-host-payload.sh

./scripts/build-android-host-image.sh \
  --base build/device/stock-roots/root_<STOCK_SLOT>.img \
  --payload "$STOCK_BUILD"/payload/android13/remarkable-android-host-payload.tar \
  --output build/device/android13-root-<ANDROID_SLOT>.img \
  --stock-slot <STOCK_SLOT> \
  --android-slot <ANDROID_SLOT> \
  --mmc <MMC_DEVICE> \
  --root-state <ROOT_STATE_PATH>
```

The builder edits only a local copy. It checks ext4 before and after, preserves
the exact partition size and verifies the stock OS/display ABI. It audits all
inherited paths capable of changing boot state against
the selected base's `manifests/stock-boot-writers-<family>-<release>.sha256`, neutralizes only the
reviewed paths in the disposable copy, and then requires the project
`rm-slotctl` to be the sole remaining A/B writer.

An unknown or changed finding stops the build. Never weaken or delete the
audit to force a result. The release image enables neither a timed return (the
unit is packaged, but only the development-only `--enable-test-return` flag
enables it) nor an interactive system selector; healthy Android remains selected
and unhealthy boots use the vendor failure counter.

## Gate 5: write and read back the inactive root

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-deploy.json

python3 deployment/rmdeploy.py deploy \
  --inventory build/device/inventory-deploy.json \
  --image build/device/android13-root-<ANDROID_SLOT>.img \
  --backup build/device/stock-roots
```

Run the deploy command first without execution, then repeat only with its exact
confirmation. It rehashes both backups, writes only the confirmed unmounted
inactive root and reads the whole block device back for an exact image hash.
It does not select Android or reboot.

## Gate 6: install immutable runtime assets

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-assets.json

python3 deployment/rmdeploy.py install-assets \
  --inventory build/device/inventory-assets.json \
  --rootfs "$STOCK_BUILD"/payload/android13/redroid-rootfs.squashfs \
  --overlay "$STOCK_BUILD"/payload/android13/remarkable-android-overlay.squashfs \
  --data "$STOCK_BUILD"/payload/android13/android-data.ext4 \
  --channel android13
```

After reviewing the dry run, repeat with its confirmation. Files upload as
`.partial`, are hashed remotely, permissioned and atomically renamed beneath
`/home/root/.local/share/remarkable-android/android13`. Matching files are
retained. A non-matching Android data image is never overwritten.

For a compatible upgrade which must retain populated Android data, use
`--preserve-existing-data` in both invocations. That path requires an exact
8 GiB root-owned `0600` ext4 image and a clean read-only filesystem check.

## Gate 7: neutralize stock update writers

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-prepare-stock.json

python3 deployment/rmdeploy.py prepare-stock \
  --inventory build/device/inventory-prepare-stock.json
```

After confirmation, this cancels staged OTA state through the stock D-Bus API,
sets `AutoUpdate=false`, enables Xovi's autonomous-start kill switch when
present, and runtime-masks stock updater entry points. It changes neither root
partition nor the A/B selector. A following preflight must report neutral OTA
state, automatic updates off and stock still running/selected.

## Gate 8: select Android persistently

Keep both backup copies and recovery access available. Capture one final
inventory, dry-run selection, then use only the generated confirmation:

```sh
python3 deployment/rmdeploy.py preflight \
  --host root@10.11.99.1 \
  --output build/device/inventory-boot.json

python3 deployment/rmdeploy.py boot-android \
  --inventory build/device/inventory-boot.json \
  --slotctl "$STOCK_BUILD"/target-stage/usr/sbin/rm-slotctl \
  --image build/device/android13-root-<ANDROID_SLOT>.img \
  --backup build/device/stock-roots
```

The execution rehashes backups and the installed inactive root, verifies the
slot tool, arms only Android's counter for one first-boot attempt and reads the
selector back. An EXIT/signal trap restores the still-running stock selector
and previous counter until the non-blocking reboot is explicitly queued; a
detached watchdog covers a reboot request which does not begin. An unmarked SSH
disconnect is uncertain state, not success.

There is no boot menu. A failed first boot returns to stock on the next
restart. Android remains selected after its health acknowledgement and after
complete power-off; from then on, three later unacknowledged attempts activate
U-Boot's stock fallback. A resume from hibernation within an acknowledged boot
does not count as such an attempt.

## Post-boot verification

After Android reaches host SSH, run the packaged read-only check:

```sh
/usr/lib/remarkable-android/device-smoke-test
```

It verifies selected/running slot, packaged kernel/modules, immutable image
hashes, Android 13 readiness, 1620 x 2160 at 228 dpi, Ferrari HWC, GPU/cache
path, broker services and corrected input capabilities. This check is attended
and is **not** part of the boot acknowledgement: `ack-android-boot` has already
cleared the failure counter by the time it can run, so no automatic fallback
follows a failure. A failure must not be acknowledged manually and the
installation is not validated: preserve system logs and return to the untouched
stock slot (the installer's **Boot stock** action, or `rm-slotctl select` with
its printed confirmation from the running Android host).

The Android-starting frame may remain visible while the first data image is
provisioned. It is released only after boot completion, E-Ink defaults,
InkLauncher Home and a fresh exact panel frame agree. Do not bypass the input
gate or create readiness marker files manually. On the supported build this
phase is bounded by actual readiness rather than a fixed delay; a persistent
loading frame is a failed health condition whose service journal should be
preserved. The reviewed 3:4 artwork is fitted without distortion and padded
white at runtime, so the narrower Paper Pro Move panel cannot reject the
display service's first frame merely because its aspect ratio differs from
Paper Pro.

The installer's separate **Boot installed Android** action performs read-only
identity checks on an existing installation, selects it and reboots. It does
not rewrite the root, runtime images or Android data.

## Restore

From a healthy selected stock boot, collect a fresh inventory and dry-run:

```sh
python3 deployment/rmdeploy.py restore-inactive \
  --inventory build/device/inventory-restore.json \
  --backup build/device/stock-roots
```

Confirm only the exact printed operation. Restore writes and read-back verifies
the inactive root from its device-bound backup. Runtime asset removal is a
separate explicit cleanup; never combine it with an ambiguous slot state.
