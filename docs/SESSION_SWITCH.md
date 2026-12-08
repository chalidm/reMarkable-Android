# Rebootless Android and Xochitl sessions

The selected Android host can lend panel, input, Wi-Fi and USB ownership to
Xochitl without changing the persistent boot slot. This is a userspace session
handoff, not dual-boot selection; stock fallback remains on the untouched root.

## Components

- `rm-android-sessiond` owns the transition state machine and rollback.
- `rm-androidd` exposes the authorized Android control method.
- the Android companion activity and stock menu/AppLoad shortcuts are thin
  clients.
- systemd actions stop, freeze, thaw or restart services in a fixed order.
- `/run/remarkable-android/session` contains only volatile state and requests.

After initial encrypted-home unlock, only sessiond changes ownership. A UI shortcut cannot stop Android, start
Xochitl or alter the boot selector directly.

## Passcode-protected cold boot

Before the first Android session, `rm-android-home-unlock.service` keeps every
Android panel/input owner and the session broker behind a required, ordered
gate. A live stock `homekey` password request starts a separate early-boot
`rm-android-unlock-ui.service` running the unmodified `xochitl --system`.
This is the real stock passcode pad, with stock authentication and retry rules;
it does not use XOVI or the regular session-switch shortcut.

The gate never reads or answers a PIN, changes the PIN setting, exports a key,
or modifies boot slots. It observes request metadata and the encrypted-home
mount. Only successful stock homecryptor completion, the correct writable
dm-crypt-backed ext4 mount, and a verified clean stop of the temporary stock
UI permit Android to start. There is no deadline while a live PIN request is
pending. Wrong/unentered PINs do not let Android proceed. Failed unlock/UI
services fail closed; the untouched stock slot remains the recovery path.

Without a PIN, homecryptor unlocks normally and no stock screen is started.
The gate remains satisfied for the rest of that boot, so warm/cold same-slot
session switching retains its existing behavior. This is a **cold-boot storage
unlock**, not a new Android screen lock after suspend or an authentication
requirement for every warm session switch.

The stock UI runs on the Android host slot *before the container*, not by first
booting the other slot and rebooting again (that would discard the unlocked
storage mapping). No kernel changes are needed. See `STOCK_PASSCODE_BOOT.md`
for validation, packaging and remaining device-test requirements.

## Transition tiers

Cold switching stops the Android container stack before Xochitl starts and
starts it again on return. It has the smallest retained-memory footprint.

Warm switching quiesces Android input/display activity, disarms USB and Wi-Fi,
then freezes the container cgroup. Before the freeze it waits, for at most six
seconds, until Android's broadcast queues are idle. ActivityManager times every
broadcast against uptime, which keeps running while the guest is frozen, so a
screen-off broadcast still pending at the freeze point used to be reported as
not responding the moment the guest thawed. While the guest is frozen the host
runs with stock's own swap policy (`PERFORMANCE.md`). The broker accepts a freeze only when the
kernel confirms it: `freezer.state` on a cgroup v1 host, the `frozen` flag in
`cgroup.events` on a unified cgroup v2 host. A freeze that fails or times out is
always released again, on the unified layout if necessary by clearing the
`cgroup.freeze` request that runc leaves set. Return thaws the guest and waits
for fresh framework and display state. The broker automatically uses the cold path when
warm preconditions are absent or inconsistent.

Warm switching is automatic on both Paper Pro and Paper Pro Move; it is not a
user-selectable mode. Every normal handoff requests warm, then the freezer,
container-health and maximum-freeze checks can downgrade that individual
handoff to the safe cold path. A stale preference file from an older build is
ignored.

Both tiers use the same ownership actions:

```text
Android -> inhibit sleep and USB changes
        -> hide transition-sensitive UI
        -> stop panel/input brokers
        -> disarm guest Wi-Fi and MTP
        -> stop or freeze Android
        -> grant stock devices and start Xochitl

Xochitl -> inhibit sleep and USB changes
        -> stop Xochitl and remove optional XOVI injection
        -> revoke stock device grants
        -> start or thaw Android
        -> restore prior Wi-Fi/MTP ownership
        -> start display, ink and control brokers
        -> require framework/display readiness
```

On a stock-to-Android tap, the fixed-function menu bridge first paints the
transition artwork as an opaque item in Xochitl's existing QQuickWindow. It
waits for `frameSwapped` before publishing the request, so the first feedback
does not depend on the slower service handoff. Xochitl's normal shutdown then
waits for that panel update. The display daemon uses the same artwork whenever
it subsequently owns the transition, making the handoff visually continuous.
Signal handlers never invoke Quill; shutdown is requested through the daemon's
normal event path so the vendor Qt owner thread can release cleanly.

## Convergence and rollback

Each action has an explicit inverse. Failure begins a bounded rollback toward
the origin session. If that rollback cannot prove convergence, sessiond enters
a failed state with both UI owners stopped rather than starting two panel
owners at once.

The state file is written atomically and records `android`, `to-stock`,
`stock`, `to-android`, `recovering` or `failed`. Daemon restart reconstructs
ownership from live units and cgroup state; it does not trust a stale file.

A session transition creates `/run/remarkable-android/inhibit-suspend` before
changing ownership and removes it only after convergence. Power-key requests
during a transition are serialized with the same state machine.

## USB and networking

Android MTP is disarmed before the guest stops or freezes. A volatile marker
records whether it should be restored. The USB broker independently reconciles
the cable state after a crash, so an interrupted switch cannot leave two gadget
owners.

Wi-Fi ownership is explicit. The host network stack is restored before a stock
session and the physical radio is handed back to the Android namespace only
after the guest is ready to rebuild its Wi-Fi service state.

## Stock-side shortcut and XOVI

The final **Android** item in Xochitl's main menu is present in every
broker-owned same-slot stock session. Its fixed-function bridge writes one
atomic request and contains no boot, slot or panel logic. AppLoad may expose a
second shortcut when the owner installed it, but is not required.

Sessiond injects a pinned minimal XOVI/QMLDiff runtime into only the Xochitl
process it starts and verifies that the menu object instantiated. Compatible
owner extensions remain opt-in; their failure falls back to the minimal menu
runtime, while failure of that mandatory runtime rejects the stock session.
Autonomous XOVI launch paths remain disabled. See `XOVI.md`.

The broker masks only stock updater units while this session is active. It
does not mask `sleep.target`, `suspend.target`, or hold a session-long kernel
wake lock: both supported targets use Xochitl's normal suspend/resume path.
The broker also removes any stale runtime mask or `rm-session-stock` lock it
finds, which prevents Xochitl's six-failed-suspends self-wake loop.

## Interface

Android requests `session.switchToStock` through the protected host control
socket; the method needs the signature-only `HOST_POWER_CONTROL` role. The
companion's launcher entry is exported, so it sends the request only after a
tap on its own confirmation button, which ignores touches while another app's
window covers it. The power menu is not exported. The stock shortcut requests
`android` through the volatile session directory. `session.status` reports the
active tier and state without exposing user content.

`power.reboot` (formerly `power.rebootStock`, still accepted from older guests)
is a plain host reboot. It does not select the stock slot, so Android comes back
up; the rebootless switch above is the way to reach stock from Android.

The deterministic session tests cover every transition step, failure inverse,
restart reconstruction and double-owner exclusion. The packaged device check
verifies unit layout and broker state without initiating a session switch.
