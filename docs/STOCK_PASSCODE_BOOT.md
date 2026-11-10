# Stock passcode before Android cold boot

## Problem and approach

Stock's `homecryptor` asks `homekey` to unlock encrypted `/home`. With a
stock passcode enabled, `homekey` waits for its systemd password request to be
answered by stock Xochitl. The Android host does not start Xochitl
automatically, and Android's runtime and userdata are under encrypted home, so
without that early stock UI the container could never start.

The fix is a single-boot sequence on the **Android host slot**:

1. Stock homecryptor starts normally.
2. A live `homekey` password request starts unmodified `xochitl --system`
   in the dedicated `rm-android-unlock-ui.service`.
3. The user enters the passcode into the original stock pad. Stock code
   handles authentication, incorrect attempts and encryption keys.
4. `rm-android-home-unlock` verifies successful homecryptor completion and the
   correct dm-crypt device mounted read-write as ext4 at `/home`.
5. Stop the temporary stock UI, verify clean exit and release its panel lock.
6. Allow Android startup, display, input and container services to start.

The existing display daemon paints `android-starting.jpg` immediately during
its post-unlock startup and holds it until Android Home is ready. Keep stock
`rm-sync.service` disabled at **multi-user boot**, not masked: its `BindsTo`
on Xochitl otherwise pulls in a conflicting regular Xochitl start and cancels
the display's boot job before Xochitl's condition is evaluated. Normal stock
sessions still start document sync through Xochitl's own `Wants=` dependency.

Unlocking the healthy stock slot and then rebooting into Android would lose
the unlocked mapping. No kernel, bootloader or stock authentication changes
are needed for this single-boot path.

## Safety and scope

- The helper reads only request metadata, service/process state and mount
  metadata. It never reads or answers a password socket, stores a PIN,
  inspects owner configuration, exports a key or changes the passcode.
- The early stock UI is separate from the normal session-switch service and
  does not load the project's XOVI extension. Its stdout/stderr are discarded
  to avoid collecting owner data.
- Android panel/touch owners require the gate to succeed. The UI must not
  conflict with their queued jobs, which would cancel Android startup.
- An empty home directory, a marker, wrong block device, read-only mount,
  bind-mounted subdirectory or stacked ambiguous mount cannot authorize it.
- No PIN-entry deadline applies while the stock request remains live. Wrong
  or unentered PINs cannot release the gate. No progress without a live
  request eventually fails closed; a crashed UI or failed cleanup does too.
- Without a PIN, homecryptor unlocks normally and Xochitl is not started.
  The gate stays satisfied until reboot: this is **cold-boot storage unlock**,
  not a new Android screen lock on resume or on same-boot session switching.
- The helper never selects slots, reboots, repartitions or writes the healthy
  stock root. The existing stock fallback remains the recovery procedure.

Neither gate nor UI waits for `home.mount` to complete before starting. The
gate must not order before `basic.target`, which homecryptor itself needs.

## Build and deployment

The shared helper is compiled with each model's pinned SDK. `build-target.sh`
installs it and its checksum; the payload builder requires it. Both payload
verifiers compare the helper and all affected units with the current sources.
Enabled Android services pull the gate in; never enable the temporary UI
independently. Apply the helper and units together to the Android root only.

`deploy-overlay.sh` rejects older hosts missing this gate before replacing any
runtime units. A live overlay update cannot safely add a cold-boot unlock path.

Only fixed non-sensitive states are logged and written under
`/run/rm-android-unlock/state`. The read-only `--probe` prints two booleans:
encrypted home mounted, and live homekey request pending. It changes nothing.

## Validation

Automated checks cover request parsing, mount validation, fail-closed handoff,
unit dependencies, packaging and offline systemd dependency verification. The
helper's read-only `--probe` recognizes an unlocked `/home` on a live Paper Pro,
and both ARM64 variants are compiled by the payload build.

A hardware check on each model covers:

- the stock pad is shown, and no Android appears before entry or after an
  incorrect PIN;
- the correct PIN hands over to Android and Android Home is reached with the
  PIN still enabled;
- a boot without a PIN unlocks normally and never starts the temporary UI;
- warm stock/Android switching afterwards, including that document sync still
  runs in a stock session;
- interrupted-unlock recovery to the untouched stock slot.

Never collect the PIN or inject a synthetic password request on a user's device.
After a correct unlock, the display service paints the startup artwork as soon
as the gate releases and holds it until Android Home has been acknowledged; the
Android slot's failure counter is cleared only by that acknowledgement. Only the
Paper Pro has been exercised on hardware.

## Identifying the running session

A same-slot stock UI session on an Android host looks like a stock boot: Xochitl
is active and the Android display service is stopped. Slot roles must therefore
be assigned from the running root's own evidence, not from Xochitl's state or
from artifacts missing in the other slot: check the Android artifacts in the
running root, `device.env`, the session broker and the container state before
deciding which slot is Android and which is stock.
