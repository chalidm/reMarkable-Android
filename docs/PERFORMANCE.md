# Display and runtime performance

The port is optimized around two constraints: e-paper updates are much slower
than Android rendering, and both supported tablets have about 2 GiB of shared
system memory.
The design therefore releases Android buffers early, coalesces panel work and
keeps reclaim focused on disposable application state.

## Frame pipeline

The target HWC receives SurfaceFlinger damage and exports an RGB565 client
target when the negotiated host supports it. Paper Pro can pass eligible
linear GPU targets through DMA-BUF. Move always uses bounded CPU staging from
its software-composed client target. One in-flight present per connection and
strict sequence/size validation prevent an unbounded queue.

Displayd copies accepted pixels into a host canonical frame, returns the
release acknowledgement, then schedules Quill work independently. A latest-win
mailbox replaces panel jobs which have not begun. A full clean cannot be
overtaken by a partial update, and predictive ink remains serialized through
the same Quill owner.

Incoming 16- and 32-bit formats are compared in one canonical RGB order.
Wire-format changes do not invalidate history. Tile comparison uses 32 x 32
cells, exact visible-channel comparison and bounded region merging; alpha-only
changes are ignored. Complete-scene modes scan all pixels but submit nothing
when RGB content is identical.

## E-paper policy

No display mode refreshes merely because a wall-clock timer expired. A clean
requires qualifying pixel or application activity and a settled boundary.
Clock, battery, caret and status-only changes remain localized and cannot earn
a whole-panel clean by themselves. Sparse one-pixel runs belonging to a system
bar are grouped, padded to an 8-pixel panel cell and clipped to that bar before
the static-UI waveform is submitted; app content retains the narrow Pen path.
The system-strip classifier ignores sub-visible RGB565 channel quantization,
but retains the colour waveform for visibly chromatic indicators.

`Color, flicker-reduced` deposits changed-area pigment debt. An enabled idle
value controls how long already-earned debt must remain quiet; page-turn and
changed-finger-tap counters provide additional semantic endpoints.

`Color, clean` begins from a complete composed scene, coalesces changing material
frames and gives the settled scene one whole-panel colour update. Small
status-only frames bypass that full clean. Duplicate scene hashes and already
scheduled cleans are suppressed, including application-to-home transitions.

Monochrome modes condition the complete output to black and white. The clean
variant uses the quality waveform for material changes, while isolated status
changes stay partial. Large-animation detection can temporarily select the
fast monochrome waveform for modes that do not already use it.

Manual refresh, wake, standby exit and required mode transitions obtain an
exact complete SurfaceFlinger scene before cleaning. This avoids repainting an
incomplete retained-bar or transitional overlay frame.

## Touch and pen latency

Finger input is never delayed. Optional finger feedback draws a short local
mono-fast ring independently of the foreground waveform.

Fast Ink bypasses the Android input-to-composite round trip for the temporary
visible stroke while Android still receives and owns the real input. The host
path is bounded to the foreground content area and to a renewable owner lease.
It retires only after explicit timestamp or spatial reconciliation with a newer
Android frame, with cleanup on every loss-of-owner edge.

Pen Refresh grabs the marker and prevents Android interaction; it performs one
full refresh per completed short pen contact. It cannot run together with
Fast Ink.

## Android scheduling

The product disables framework animations and compiles the shipped SystemUI,
Launcher3, E-Ink Center and InkLauncher APKs ahead of time. Matching APK,
ODEX and VDEX files are exported together. PackageManager cache is cleared when
an immutable overlay changes so manifest state cannot remain pinned to an older
epoch-mtime package.

Power hints and short host CPU boosts cover input, launch and frame bursts
without fixing the CPU at its maximum frequency. High-rate spinner/animation
frames are coalesced rather than queued for the panel.

Android reports an app as not responding when input, a broadcast or a service
start misses a fixed deadline (5, 10 and 20 seconds on a phone). Each tablet
sets `ro.hw_timeout_multiplier` in its vendor properties, which scales those
deadlines: 3 on the Paper Pro Move, which composes on two CPU cores without a
GPU, and 2 on the Paper Pro (`RM_ANDROID_HW_TIMEOUT_MULTIPLIER` in
`config/targets/`). On a Move first boot both cores stay saturated for more than
a minute, and with the phone deadlines SystemUI was reported as not responding
while it was still building its status bar. A real hang is still reported,
only later.

## Memory policy

The Android cgroup uses a high watermark of 1,476,395,008 bytes and a hard
limit of 1,610,612,736 bytes. Android's low-RAM configuration, cached-process
limit, background-app budget and host memory guard work together:

- RGB565 halves client-target storage and the product selects two framebuffer
  buffers rather than three;
- Mesa's etnaviv BO cache has a bounded retained size;
- task snapshots and disposable system features are reduced;
- E-Ink Center can retain zero to three background user apps and force-stops
  excess packages while keeping their Recents cards;
- the host memory guard watches global `MemAvailable` and memory PSI, reprioritizes
  third-party cgroups, requests trim, then evicts the oldest cached package;
- required platform UI processes are excluded from that eviction set.

Global host pressure matters because this kernel does not charge every
etnaviv/GEM page to the Android memory cgroup. The guard therefore uses host
signals instead of treating the container counter as complete.

The hard memory limit is the same on both host cgroup layouts (`OS_UPDATES.md`);
the rest is translated, and the translation is not exact. On a stock release
whose systemd uses the unified cgroup v2 hierarchy:

- The hard limit is `memory.max`. The v1 layout caps memory and swap together
  at 2 GiB; v2 has no combined cap, so the swap allowance becomes its own
  `memory.swap.max` of 512 MiB (the 2 GiB minus the 1.5 GiB hard limit). Memory
  plus swap therefore still never exceeds 2 GiB, but Android can no longer use
  more than 512 MiB of swap while it is below its memory limit, as it could on
  v1. That is the conservative reading: it never leaves the host worse off
  than v1 did.
- The soft memory reservation has no safe v2 equivalent and is not set: as
  `memory.low` it would protect the container against the host instead of
  merely hinting.
- v2 has no per-cgroup swappiness either, and stock sets the host-wide value to
  0 at boot, because its encrypted disk swap partition is reserved for the
  hibernation image. Left alone, that kept every Android page out of the
  in-memory zram swap device. While Android runs, `runtime-prepare` therefore
  applies the container's v1 swappiness (10, from the OCI template) to the
  whole host, but only when a zram device ranks above every other swap device.
  Android's 512 MiB swap allowance is smaller than the zram device, so Android
  alone never reaches the disk partition. Stock's own value returns whenever
  stock is in charge: when the container stops, for the length of a warm
  switch to stock (`rm-android-sessiond`) and of a hibernation (the
  `system-sleep` hook), through `runtime-prepare session-swap`.
- Android 13 cannot mount the v1 memory controller there, so there are no
  per-app memory cgroups. The guest's low-memory killer switches that mode off
  and keeps registering processes; its container guard reads the cap as
  `memory.max` plus `memory.swap.max`. The host memory guard still requests
  trim and evicts cached packages, but it cannot reprioritize individual app
  cgroups.
- CPU priority moves from nice values to service weights. With the cpu
  controller enabled, every service is its own CPU group and a nice value only
  counts inside its group. The unified overlay
  (`packaging/stock-overlays/cgroup-unified`) therefore gives the container
  service `CPUWeight=50` and each service that sets a negative `Nice=` the
  equivalent weight (display 305, ink 932, power 155), which reproduces the
  ratios of the v1 layout, where the container was one 512-share group beside
  the host's ungrouped tasks. `scripts/verify-stock-base-payload.sh` refuses a
  unit that asks for priority through `Nice=` without that weight.

This path has been measured on a Paper Pro Move running stock 3.29.1.0. The
Paper Pro has not yet run a unified-cgroup stock release.

At container start, runtime preparation restores
`vm.watermark_scale_factor=10`. Android's `extra_free_kbytes.sh` is replaced by
a no-op because its additive update would otherwise tune the host kernel on
every container restart and eventually force continuous reclaim.

## Observability

The host publishes bounded metrics for frame admission, tile comparison,
coalescing, waveform selection, cleanup causes, ink reconciliation, memory
pressure and suspend state. Logs and metrics contain system counters and
package identifiers needed for policy selection; they exclude documents,
accounts, credentials, input text and frame contents.

The deterministic simulator and host tests cover protocol bounds, RGB565
conversion, damage, policy transitions, cleanup ownership, input transforms,
memory guard parsing and session rollback without requiring panel hardware.
