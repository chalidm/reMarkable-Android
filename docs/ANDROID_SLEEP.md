# Android sleep and panel standby

The Android guest cannot suspend the tablet directly. The stock host owns
physical autosleep, while Android publishes enough state for a fail-closed host
coordinator to decide when suspend is safe. The same ownership model is used
on Paper Pro and Paper Pro Move.

## Ownership model

`rm-android-sleepd` is the sole owner of the host wake lock
`remarkable-android-sleep`. It releases that lock only when all required state
is fresh and consistent:

- Android is the foreground session;
- E-Ink Center reports the screen off through a renewable lease;
- Android SystemSuspend reports zero native blockers through a renewable lease;
- no session or maintenance inhibit exists;
- the selected Android Wi-Fi standby policy has completed;
- the standby frame has settled and displayd/inkd are stopped;
- the panel PMIC is idle;
- the reviewed wake sources and suspend-event observer are armed;
- USB power is absent; and
- host NetworkManager has completed its sleep handoff.

SystemSuspend renews its value every two seconds and E-Ink Center every five.
Missing processes, stale leases, failed socket operations or unknown hardware
state reacquire or retain the host wake lock. A resume marker prompts both
guest publishers immediately; the periodic leases remain the fallback.

The guest's patched SystemSuspend service reports the aggregate blocker count
over `/dev/remarkable/sleep-control.sock` and does not write the container's
private `/sys/power/state`. Android's power HAL forwards interactive edges to
the host, while `power.suspend` injects Android `KEYCODE_SLEEP` rather than
calling host suspend behind Android's blockers.

## Standby frame and wake input

Screen-off first presents a settled full-colour standby frame. A custom image
is stored atomically at
`/home/root/.local/share/remarkable-android/standby.raw`, so it survives host
reboots and immutable-image updates. E-Ink Center stores a thumbnail alongside
it and its **Clear standby image** action removes both. With no custom image,
displayd composites the packaged transparent standby marker inside the panel
backend over the last frame that was successfully submitted to the glass. It
does not use SurfaceFlinger's canonical screen-off frame, which may already be
black. The composition observes the vendor buffer stride on each device and
refuses to paint if neither input, or no submitted panel frame, is valid.

Paper Pro keeps using the established live vendor-buffer composition. Paper
Pro Move instead maintains a lazily allocated panel-authoritative shadow: its
CPU/staging path can overwrite the live Quill buffer with Android's black
screen-off target before standby is painted. On Move, the framework's power
Notifier sends an authenticated `rm-sleep-v1 prepare off` request before
posting ActivityManager's sleep callbacks. Sleepd creates
`/run/remarkable-android/standby-base-frozen` and acknowledges it; the framework
waits for that acknowledgement with a bounded 200 ms timeout. This preparation
does not replace the completed screen/blocker leases or permit kernel suspend.
The later Power HAL interactive-off edge remains a fallback, but alone is too
late: Android delivers it after window teardown. Displayd observes the early
latch before consuming frames, freezes the shadow and acknowledges subsequent
Android frames without painting them. It restores the shadow to Quill and then
applies the transparent marker. Preparation-on and interactive-on remove the
latch and the next successful visible update resumes shadow maintenance. This
is compile-time target gated, so Paper Pro has neither the extra framebuffer
allocation nor per-update shadow copies.

The guest hook checks the immutable `ro.remarkable.device_family=chiappa`
property. Its UID-authenticated `sleep-control.sock.prepare` endpoint uses a
connected Unix sequenced-packet socket so replies cross the guest network
namespace reliably. Missing or unresponsive host support is logged and
does not block Android's power transition indefinitely.

Freezing is an owner-thread barrier, not an asynchronous flag flip. Any Quill
submission already in progress finishes first, still-pending replaceable work
is canceled, and the complete buffer matching the last finished panel update
is copied. On wake, sleepd removes a surviving latch before starting displayd;
this prevents the new Quill instance from mistaking the prior screen-off edge
for a request to freeze its not-yet-populated buffer.

After the standby frame reaches the panel, Move also parks Android frame
ingestion until the explicit screen-on clear. This closes the final race in
which a late black or transient SurfaceFlinger target could overwrite the
correct standby image before sleepd stopped displayd. A premature removal of
the power-edge latch cannot release the frozen base while this parked-frame
ownership is active.

Move also completes an already-started standby paint across temporary native
suspend-blocker changes. Such blockers still prevent kernel suspend, but they
do not mean the screen became interactive and therefore cannot cancel and
replay the expensive visible colour transaction. A real screen-on edge,
session change, or stale screen-state lease still aborts immediately. Paper Pro
keeps its established quiesce eligibility behavior.

Displayd acknowledges standby only after the vendor update and settle dwell.
Sleepd then stops inkd and displayd in order. Screen-on starts displayd before
inkd and forces one complete refresh of current Android content.

Pen input is unavailable while the screen is off. Sleepd stops inkd and grabs
the physical marker device before standby; this blocks both Android InputReader
and the host ink path even when USB or another blocker keeps the CPU awake. On
wake, the grab remains until the marker has been out of proximity for a stable
interval, preventing delivery of an unmatched gesture tail. Finger input is
also ineffective because the Android display is non-interactive.

The power button and both Hall switches can cancel an in-flight standby. Folio
open wakes; removing a docked pen wakes; attaching the pen does not change
screen power. A host wake edge wins over a delayed guest screen-off event from
the previous transaction.

## Host suspend

Deep sleep is enabled unless the persistent opt-out file exists:

```sh
rm-android-sleepctl status
rm-android-sleepctl disable
```

`disable` creates
`/home/root/.local/share/remarkable-android/deep-sleep-disabled`. This affects
only the final kernel autosleep release; panel standby still operates. The file
survives Android-host image updates. `enable --experimental` removes the opt-out
and writes the legacy acknowledgement marker retained for command compatibility.

Before releasing the final lock, sleepd applies the stock wake-source allowlist
plus the port-required `gpio-hall-sensors` source, preserves and selects charger
mode, synchronizes filesystems and confirms VBUS is still absent. The Hall
source is resolved by exact sysfs name and must report `enabled`; a missing or
ineffective source keeps suspend fail-closed. This addition is necessary on
Paper Pro Move because its stock sleep allowlist contains only the power key.
Resume restores the previous charger mode and runtime wake sources. Power and
Hall wakes restart the panel; a positively identified background RTC alarm may
run with the panel off and return to sleep.

Panel-settle validation is target-specific. Paper Pro reads the PMIC and wake
source at I2C `1-0048`; Paper Pro Move uses `0-0048`. The target build embeds
exactly one pair, so a Move can never remain fail-closed merely because sleepd
looked for the Paper Pro PMIC. The on-device smoke test checks the executable
that systemd actually launched, not only the packaged file, and rejects a stale
hot-patch carrying the other tablet's panel pair.

The attended overlay deployer derives the connected target from the kernel
device tree before selecting any local artifact, cross-checks it against the
installed device identity, and includes `rm-android-sleepd` plus its unit in the
same rollback transaction as the guest and display stack. Omitting `RM_TARGET`
therefore auto-selects the attached tablet; explicitly naming the other tablet
fails before any upload. This pairing is required because a target-mismatched
daemon cannot observe the panel power-down boundary and will retain its
fail-closed wake lock indefinitely behind an apparently sleeping display.
The host-payload builder independently validates the sleep-daemon checksum and
the target-specific panel path/name before creating a release archive, so a
stale but otherwise valid host staging directory cannot reach a fresh
installation.

Host NetworkManager is put to sleep through its standard D-Bus API only after
the Wi-Fi owner and USB state are known. A retained stock `networkmanager` wake
lock is bridged only for that verified transaction. Cable attachment, session
exit, daemon restart, unknown ownership or an unclassified wake immediately
restores NetworkManager and keeps the host awake.

Android Wi-Fi has a separate user policy under **E-Ink Center → Display &
system → Keep Wi-Fi awake during sleep**. It is off by default. On an accepted
Android screen-off transition, sleepd reads Android's actual Wi-Fi setting
before it paints the final standby frame. If the radio was enabled, sleepd
writes a persistent restore marker before disabling it. An attended screen-on
transition re-enables Wi-Fi and removes the marker only after Android confirms
the enabled state. If Wi-Fi was already disabled, no marker is created and
wake never enables it.

The marker survives a sleep-daemon, guest or host restart, so a failure between
disable and wake cannot lose the user's prior on-state. Failed transitions
retain the host wake lock and retry. Background RTC maintenance leaves guest
Wi-Fi off and may return directly to suspend; only a real interactive wake
restores it. Opting into **Keep Wi-Fi awake during sleep** bypasses this radio
transition while retaining all panel and kernel-suspend safeguards. This guest
policy applies equally when USB or the deep-sleep opt-out keeps the CPU awake:
screen-off standby still powers Wi-Fi down by default.

Data images created by pre-release development builds can still assign E-Ink
Center the shared system UID; they cannot use the hardened host-control RPC.
For those images, sleepd falls back to this one exact private app preference
only when the modern host tuning field is absent; broker authorization remains
unchanged.

## Guest wakeup policy

The product shortens Android's initial DeviceIdle transitions to 60 seconds so
the guest reaches deep Doze without an hour of maintenance wakes. Normal
one-hour deep-maintenance and explicit alarm-clock behavior remain intact.

The example Health HAL is patched to use non-wakeup `CLOCK_BOOTTIME` for its
periodic battery poll. Battery and charger uevents remain event driven, and an
expired periodic poll runs on the next legitimate wake rather than waking the
host itself.

Runtime state is published atomically in
`/run/remarkable-android/sleep-state.json`; a bounded 32-entry wake history is
kept under `/run`. It records system timing and numeric ownership only, never
command lines, package names, alarm payloads, accounts or user content.
