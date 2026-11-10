# Safety boundary

This port reduces installation to a recoverable A/B root transaction. It does
not make third-party system software risk-free. The installer and development
tools fail closed when the device, stock ABI, slot state, backups or hashes do
not match the supported configuration.

## Never-written targets

Normal installation has no code path to write:

- either eMMC boot hardware area or U-Boot copy;
- the partition table;
- the mounted active stock root;
- the user's documents, notebooks and account data;
- fuses, secure-boot state or recovery metadata.

The only system partition write is an exact-size image written to the
preflight-confirmed, unmounted inactive root. Runtime assets live in a
root-owned directory under encrypted `/home`. The 8 GiB Android data image is
created once and retained across compatible upgrades; it is never replaced
implicitly.

Some small, bounded state changes do happen outside the inactive root, and are
backed up or restored where they can be:

- the A/B selector is the eMMC `PARTITION_CONFIG` boot-partition-enable field
  (written through the MMC ioctl, read back, and restored on a mismatch) plus the
  vendor's LPGPR bookkeeping: the Android slot's failure counter, `boot_flow`,
  and `swu_status` when a pending stock update has to be cancelled. No boot-area
  contents are written;
- the stock preference `AutoUpdate=false` in `xochitl.conf` (with a backup copy
  that uninstall restores) and the Xovi kill-switch file under
  `/home/root/.xovi-boot`.

## Required install gates

1. Offline build and publication verification passes.
2. A fresh read-only preflight proves an exact supported device identity, one supported stock
   OS/kernel/Quill ABI, A/B root/selector agreement, clean counters, battery,
   storage, tools and an unmounted inactive slot.
3. The checksum-pinned official recovery utility detects exactly one selected target
   through its detect-only operation. Restore/reset are not used as a probe.
4. The root that is about to be overwritten (the inactive slot) is streamed
   off-device, size checked, hashed and bound to a one-way eMMC CID hash; a
   backup from another device or slot is rejected. The developer tooling
   (`rmdeploy.py backup`) additionally backs up both roots. The installer relies
   on the untouched running stock root as the recovery anchor instead: it is
   never written and is not copied to the computer.
5. The Android host is composed from a verified copy of the running stock root
   and targeted only at the other slot: offline from a backup by the developer
   tooling, or cloned on the tablet and verified by full read-back by the
   installer. Unknown inherited boot-state writers stop construction.
6. The inactive image or clone is written and read back in full.
7. Pending stock OTA state is cancelled through the stock update API,
   automatic updates are disabled, Xovi autonomous startup is disabled and
   updater entry points are masked while Android occupies the other slot.
8. The inactive root is verified again immediately before persistent Android
   selection: a whole-device hash in the developer tooling, and file-by-file
   verification of the composed root plus the signed manifest checks in the
   installer.

Every mutation needs both an execution flag and an operation-specific
confirmation string. Inventories expire after 15 minutes, and the tool repeats
the physical device/slot binding before it mutates anything.

## Boot recovery

`rm-slotctl` requires agreement between running root, current selector,
expected source slot, expected target and confirmation token. Selector writes
are read back; a failed read-back restores the original value.

The install transaction restores the still-running stock selector and its
previous Android failure counter if the reboot request fails. An EXIT/signal
trap and detached 45-second watchdog cover connection loss and a reboot
accepted but not started. An unmarked SSH disconnect is reported as uncertain,
never successful.

Android remains selected after a healthy boot; there is no boot-time chooser.
Its failure counter is cleared by `ack-android-boot` only after the running
kernel release matches the packaged one, the display, Android-bridge and ink
services are active, the framework reports `sys.boot_completed` with the
expected Android version, and Android is the persisted boot target. The
immutable base and overlay hashes are verified earlier, when the container
starts (a mismatch prevents Android from starting at all, so it is never
acknowledged). The attended `device-smoke-test` is a deeper, separate check; it
does **not** gate the counter, so a failure there after a healthy acknowledgement
has to be handled by returning to stock (see `DEVICE_BRINGUP.md`), not by waiting
for an automatic fallback. A new installation gets one unacknowledged attempt
before a restart returns to stock. After the healthy acknowledgement clears the
counter, the vendor's normal three-attempt fallback covers later failures.

## Container boundary

The runtime uses private PID, IPC, UTS, mount and network namespaces, a private
`/dev`, explicit cgroup limits, a device allowlist and no eMMC block device.
Boot-state sysfs is masked. Android opens a short, fixed list of host device
nodes directly: Binder, hwbinder and vndbinder, FUSE, `uhid`, the project's
sync-fence device, the Hall, marker and touch input nodes, one GPU render node
(or the system DMA heap on the GPU-less Move) and `dma_heap/system`. The
frontlight, power, standby, USB/MTP, Bluetooth and session operations go through
validated host brokers. Wi-Fi is not brokered: the radio's phy is moved into the
container's network namespace so Android's own `wificond` and `wpa_supplicant`
drive it, and Android's Health HAL reads battery and charger state from sysfs
(mounted read-only).

This is defense against accidents, not a strong boundary against hostile
container root. Android init still requires host UID 0 and `CAP_SYS_ADMIN` for
the current reDroid bootstrap. Do not install untrusted privileged/system
Android payloads and do not treat the container as equivalent to a VM.

Android runs **without SELinux**. reDroid's `libselinux` is stubbed so that every
access check succeeds, and the stock Paper Pro kernel has no SELinux security
module. Apps are therefore separated only by UIDs, file permissions and
seccomp, never by mandatory access control, and anything Android would normally
protect with a policy rule alone is open to every app. This port closes the
parts of that policy it depends on most:

- init's property service refuses every property write from an app UID except
  `debug.*` and `log.tag.*`
  (`android/patches/android-13.0.0_r82/system-core-init-app-property-restrictions.patch`).
  An app cannot start or stop init services (`ctl.*`), power the device off
  (`sys.powerctl`), store `persist.*` settings, create `ro.*` values or fire
  property-triggered init actions. Root, system, shell and the other platform
  UIDs below the app range keep their access, and denied writes appear in the
  init log.
- The upstream init actions that let a property rewrite `perf_event_paranoid`,
  the perf sampling limits, `kptr_restrict` or `vm.drop_caches` are removed from
  `init.rc`, so nothing in the guest changes those host-wide settings.
- reDroid's root VNC server and uinput daemon, their libraries and the
  world-writable `/ipc` directory they used are not shipped
  (`manifests/redroid-base-prune-ferrari.txt`).
- Guest network traffic can leave only through the Wi-Fi interface. Nothing is
  forwarded to or from the USB link, so an app cannot reach the computer the
  tablet is plugged into, and traffic from the guest to the host namespace is
  dropped at the veth (`runtime-prepare`).

Binder and HAL services that rely on SELinux for caller checks are still
reachable by any app. Treat every installed app as able to call the hardware
services this port adds, and see [`ANDROID_AUTH.md`](ANDROID_AUTH.md) for the
host-side checks that do not depend on SELinux.

Android init remounts `/proc` inside the container, which means guest writes to
`/proc/sys` can reach the host kernel. The overlay ships a no-op
`extra_free_kbytes.sh`, and runtime preparation restores
`vm.watermark_scale_factor=10` at every start. New guest sysctl writers must be
treated as host-kernel changes and rejected or brokered explicitly.

## Stock update policy

The installer does not remount or edit the active stock root to disable updates.
It sets the supported `AutoUpdate=false` preference, cancels staged state,
runtime-masks updater services in a stock session, and installs persistent masks
only in the disposable Android host. Uninstall restores the original preference
and removes installer-owned guards.

Installing a different stock version can overwrite the Android slot or change
the kernel/display ABI. `OS_UPDATES.md` lists the supported stock releases and
how another one is added; a payload built for one release must not accept a
merely similar version, including another supported one.

## Data boundary

Device tooling may inspect system metadata, boot state, device tree, kernel
configuration, units and system-root images. It must never collect documents,
notebooks, accounts, Wi-Fi credentials, SSH private keys, certificates, tokens
or identifiers unnecessary for recovery. Backups, inventories and proprietary
system material remain ignored and owner-readable only.

Follow `DEVICE_BRINGUP.md` in order for source-built installation. End users
should use the separately published installer, which implements the same gates.
