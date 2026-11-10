# Architecture

The port keeps each tablet's vendor Linux hardware support as a thin host
and runs Android 13 in a reDroid OCI container. The host remains responsible
for the panel, boot state, battery, frontlight, Wi-Fi ownership and suspend;
Android receives narrow brokers for the operations it needs.

```text
Android apps / SystemUI (native target geometry)
        |
SurfaceFlinger -> target HWC -> frame protocol + DMA-BUF/shared memory
        |                                      |
companion and E-Ink Center -> control sockets  v
        |                               rm-android-displayd
        v                                      |
  rm-androidd / rm-inkd                  Quill C adapter
        |                                      |
stock Linux services/devices             vendor e-paper stack

SystemSuspend + screen-state leases -> rm-android-sleepd -> host autosleep
```

## Boot and storage

Vendor U-Boot and both eMMC boot areas are left untouched. The installer
clones a checksum-verified running stock root into the inactive system slot,
then replaces only the files needed for the Android host. Both original stock
roots are backed up twice before that write and the inactive slot is read back
in full afterward.

After installation the Android slot is selected persistently. There is no
interactive boot menu and no service that preselects stock. U-Boot increments
the selected slot's failure counter before boot; Android clears only its own
counter after the kernel, services, immutable images and framework readiness
have been verified. Installation starts at count 2, giving the first boot one
attempt before a restart falls back to untouched stock. Once acknowledged,
the counter is 0 and the normal three-attempt vendor fallback covers later
failures. A resume from hibernation also passes through U-Boot and counts as an
attempt; the `system-sleep` hook restores the acknowledgement for a boot that
already earned it (`restore-boot-acknowledgement`, see `DUAL_BOOT.md`).

The host mounts two immutable SquashFS layers:

- the pinned reDroid Android 13 base;
- the device-specific product overlay containing the port's Android components.

A boot-scoped tmpfs supplies the overlay upper/work directories. Only Android
`/data` is persistent, in a dedicated 8 GiB ext4 image. Full hashes for both
immutable layers are embedded in the Android host and checked before mount.
Runtime preparation also verifies each loop device's backing path. A stale
development overlay mount is replaced before the merged root is assembled;
an already-active merged root fails closed instead of silently booting a
different layer than the selected artifact.

Every container start is covered by a boot-scoped presentation gate. The gate
acquires finger and marker input before the standby or predictive-ink readers
can start, and displayd places one fixed Android-starting frame on glass while
suppressing intermediate Android frames. The readiness helper waits for
Android boot completion, the current E-Ink provisioning revision, InkLauncher
as the effective Home activity, a fresh Home-settled marker and the required
UI processes. Displayd then requests an exact composition, waits for a quiet
endpoint, performs one synchronized full-colour presentation and releases
both the loading frame and input. That presentation consumes Home's pending
settled refresh when no substantive content changed, preventing a second
full-panel flash immediately after first launch.

On a new data image, the provisioning package receives `BOOT_COMPLETED` at
system priority. This preserves the complete readiness contract while avoiding
the extra ordered-broadcast delay previously added by unrelated base-image
receivers; subsequent boots normally take the already-provisioned fast path.

All port-owned APKs are dex-preoptimized against the pinned reDroid base.
Gallery's camera boot receiver is disabled because the container has no camera
provider; otherwise its synchronous provider wait can add a minute and an ANR
to an otherwise complete first boot.

The OCI runtime supplies private PID, IPC, UTS, mount and network namespaces,
a private `/dev`, explicit memory limits and a fixed device allow-list:
Binder, FUSE, the three input nodes below, the GPU render node or DMA heap and
the project's sync-fence device. Android has no eMMC block device and cannot
open the panel or boot-control devices. Two things are deliberately not
brokered: the Wi-Fi PHY is moved into the container's network namespace while
Android runs, and Android's Health HAL reads battery and charger state from
sysfs. Android runs without SELinux, so apps are separated only by UIDs, file
permissions and seccomp; [`SAFETY.md`](SAFETY.md) lists what compensates.

The three fixed evdev nodes (Hall, marker and touch) are the only input
devices admitted by the OCI device cgroup. They require `rw` access because
Android 13 EventHub opens evdev with `O_RDWR`; making the cgroup read-only does
not create a safer degraded mode, but instead leaves InputReader with no
physical devices. The device smoke test verifies both that open mode and the
live InputReader inventory.

## Display

SurfaceFlinger composes a native RGB565 client target: 1620 x 2160 at 228 dpi
on Paper Pro, or 954 x 1696 at 264 dpi on Paper Pro Move. The target HWC sends
versioned, bounded frame messages to displayd. Paper Pro may pass linear GPU
targets through DMA-BUF with explicit format and stride; shared-memory CPU
staging is the required Move path and the fallback on Paper Pro. RGB565
support is negotiated, so an older host reconnects using XRGB staging rather
than receiving an unknown format.

Displayd expands RGB565 once into its 32-bit canonical frame, compares exact
RGB pixels in 32 x 32 tiles and submits panel work through Quill. Android
release fences are acknowledged after the host has copied the accepted pixels,
not after the slower e-paper waveform completes. Panel work is serialized on
one Quill owner thread which also pumps the vendor Qt event queue.

The user-facing policies are:

| Mode | Host behavior |
| --- | --- |
| Monochrome, fast | Converts output to black and white and uses the fastest localized waveform. |
| Monochrome, clean | Converts every accepted frame to black and white and uses the quality monochrome waveform; small clock/status changes stay localized. |
| Color, flicker-reduced | Updates changed areas in colour and earns content/activity-driven cleanup without periodic refresh timers. |
| Color, clean | Scans the complete composed scene, coalesces changing frames, and gives a settled material scene a whole-panel colour clean. Small status-only changes remain localized. |

Unrecognized legacy display-policy preferences migrate to the supported
flicker-reduced colour mode rather than selecting an unavailable renderer.

On Paper Pro, the Mesa path uses only the GC600 render node. Quill and
the stock imx-drm/SWTCON stack remain the sole panel owners, and cached
DMA-BUF reads are fence ordered and invalidated before CPU inspection. The
i.MX93 Move has no 3D GPU or render node: Android uses software composition,
the HWC always stages its client target through CPU memory, and displayd scans
the panel in three bounded CPU lanes. The user-facing modes and Quill waveform
policy remain the same on both devices; no Move mode silently selects a GPU
path.

## Input and ink

The container sees only the target marker and finger devices. IDC calibration
maps them to the native Android surface. The kernel input patch removes
pressure and hover-distance axes from finger touch because the controller does
not emit those values; the marker retains pressure, tilt, distance, eraser and
button data.

`rm-inkd` can render a bounded predictive pen path directly on the panel while
the original evdev stream continues to Android. InkPad reconciles with an
explicit frame watermark. Per-app Fast Ink uses spatial comparison against the
next SurfaceFlinger frame and fails closed on lease expiry, app switch,
screen-off or controller loss.

Pen Refresh is mutually exclusive with predictive ink. While enabled,
`rm-inkd` exclusively grabs the marker device, so Android receives no pen UI
input. A short pen contact requests one manual full refresh; a stationary long
contact opens E-Ink Center. Finger input is unaffected.

## Host control and networking

Android receives seven root-owned sockets under `/dev/remarkable` (frame
transport, host control, ink control, sleep control, USB, Bluetooth and the
canonical-frame snapshot) and a read-only foreground display policy file.
Peer credentials and strict request schemas protect control operations. The
control broker exposes frontlight, battery, display, suspend, session and
stock-return operations; it never accepts host filesystem paths from Android.

Android uses an isolated veth subnet. The host owns forwarding and narrow NAT
rules: guest traffic may leave only through the Wi-Fi interface (masqueraded),
traffic from the guest to the host namespace is dropped at the veth, and
nothing is forwarded to or from the USB link, so an app cannot reach the
computer a tablet is plugged into. Physical Wi-Fi ownership is moved between
host and guest by an explicit handoff, so Android's own Wi-Fi stack drives the
radio while it runs; Android never controls the stock slot's network manager
directly.

## Sleep and sessions

Android SystemSuspend publishes its aggregate blocker count as a renewable
lease and E-Ink Center publishes screen state independently.
`rm-android-sleepd` owns the host wake lock, standby frame, panel bridge
ordering, pen suppression, user-selected guest Wi-Fi standby policy, PMIC
readiness, wake-source policy and final autosleep release. Stale or missing
state always keeps the host awake.

During a cold Android start, displayd paints one host-owned loading frame and
holds panel output and input until the exact, quiet Home readiness handshake.
Android's own bootanimation surface is disabled because it is never visible
behind that gate and costs sustained software composition on Paper Pro Move.

The Android host can also hand panel and radio ownership to Xochitl without
changing the boot slot. The session broker automatically uses a warm
transition when its safety checks pass and a cold transition otherwise, with
one rollback state machine for both. A minimal XOVI injection supplies
the verified Android return item only inside a broker-owned stock session;
additional owner extensions remain opt-in. See `ANDROID_SLEEP.md`,
`SESSION_SWITCH.md`, `USB.md` and `XOVI.md` for those boundaries.

## Safety boundary

The install path never writes an eMMC boot area, bootloader, partition table,
active stock root or encrypted stock user-data partition. Its only system-root
write is the preflight-confirmed inactive slot after backup and before a full
read-back. Runtime assets live under root-owned encrypted `/home` storage.
Every operation rediscovers the live A/B state; no slot identity is inferred
from documentation.
