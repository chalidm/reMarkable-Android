# Persistent Android boot and stock fallback

The release boot policy has no interactive “select system” screen. After a
fully verified installation, the installer selects the Android host slot and
leaves it selected. A normal reboot or complete power-off therefore returns to
Android without requiring touch input during early boot.

This policy changes only the ordinary A/B selector (the eMMC boot-partition
selection plus the vendor failure counters; see `SAFETY.md`). Vendor U-Boot, both
eMMC boot areas, the partition table, the user's documents and the running stock
root are never written by the installer.

## Normal boot

```text
power on
  -> vendor U-Boot attempts the selected Android slot
  -> Android host systemd starts the display/input/runtime services
  -> Android reports framework readiness
  -> ack-android-boot verifies the kernel release, the display/Android/ink
     services, framework boot completion and version, and the selected slot
  -> only then is the Android slot's failure counter cleared
  -> a resume from hibernation later in the same boot gets that
     acknowledgement back (see Automatic recovery)
  -> Android remains selected for the next reboot or power-on
```

No chooser or stock-preselection service is enabled in a release image.
Android remains selected after a healthy boot and complete power-off.

The immutable base and overlay hashes are verified before the container starts,
so a mismatch prevents Android from starting and from being acknowledged. The
packaged `device-smoke-test` is an attended, deeper check run after
acknowledgement; it does not gate the failure counter.

Development builds can additionally enable `rm-android-test-return.timer`
(`build-android-host-image.sh --enable-test-return`), which selects the stock
slot and reboots 12 minutes after boot for unattended lab runs. A
`/run/remarkable-android/inhibit-test-return` marker defers it. Release images
never enable it.

## Automatic recovery

U-Boot increments the attempted slot's LPGPR failure counter before booting it.
The installer arms a new Android installation at count 2, so its first
unacknowledged boot gets exactly one attempt and the next restart selects the
untouched stock slot. A healthy Android boot clears the counter to 0; from
then on, three later consecutive unacknowledged boots activate the vendor's
normal A/B fallback.

A resume from hibernation is a power-on as well, so U-Boot counts it as an
attempt even though no boot service runs again. Stock hibernates after
four hours of sleep and clears the counter afterwards in its own sleep hook;
the Android slot masks that hook with the other stock boot writers. Instead,
`ack-android-boot` records the boot it acknowledged in `/run`, and after every
resume the `system-sleep` hook runs `restore-boot-acknowledgement`. It clears
the Android counter only for that acknowledged boot, and only while the Android
root is still running and selected. A boot that was never acknowledged keeps
counting, and a fallback that U-Boot has already chosen is left alone.

The official USB recovery route, the untouched running
stock root and the verified backup of the overwritten slot (the developer
tooling also keeps a backup of the running root) remain the last recovery layers.

This is deliberately different from selecting stock before every Android
boot: a healthy Android installation is the daily-driver default, while an
unhealthy one still falls back without relying on Android userspace.

## Boot an existing installation

The public installer exposes a separate **Boot installed Android** action. It
does not reinstall a root, recreate Android data, or replace runtime files. It:

1. inventories the inactive Android root through a transient `ro,noload` mount;
2. chooses the matching authenticated release;
3. downloads only the signed host payload and audited slot tool, then derives
   the exact installed-file manifest locally;
4. verifies every installed host payload file, the exact `device.env`, immutable
   Android root/overlay hashes, data-image ownership/mode/size, unit enablement,
   updater masks, OS/kernel/Quill ABI, and A/B polarity;
5. changes the selector only after all checks pass, requests reboot, and waits
   for Android's normal health acknowledgement.

Any mismatch refuses the boot rather than guessing which historical build is
installed. Users can then install the matching/current release normally or use
the documented recovery flow.

## reMarkable UI while Android is installed

Warm switching between Android and Xochitl on the Android host is a session
operation, not a boot selector; see [`SESSION_SWITCH.md`](SESSION_SWITCH.md).
The untouched stock root is reserved for vendor fallback and deliberate
recovery, so ordinary session switching cannot damage that escape hatch.

## Installer transaction guarantees

`rm-slotctl` requires the observed running slot, source slot, target slot,
device, and a generated confirmation token to agree. The installer reads the
selector back after changing it. An EXIT/signal trap restores the running stock
selector and its previous Android failure counter if the transaction fails
before reboot, and a detached watchdog does the same if systemd accepts but
does not begin the reboot. An unmarked SSH disconnect is reported as uncertain,
never as success.

The boot-only action obeys the same final consent and device-write
acknowledgement as installation because selecting a slot is persistent state.
