# Frontlight control

Android does not receive either supported tablet's physical frontlight device.
It is controlled through validated host RPC methods. Wi-Fi is not brokered the
same way; see the last section.

## Frontlight

`rm-androidd` owns `/sys/class/backlight/rm_frontlight` and implements
`brightness.get` and `brightness.set`. Values are clamped and read back; no
container-supplied host path is accepted. The hardware range is 0–2047, with
zero turning the frontlight off.

The shared AIDL lights service maps Android's 0–255 backlight level to that
host range through `/dev/remarkable/control.sock`. The framework overlay
publishes a manual 10–255 UI range, disables unavailable automatic brightness,
and supplies a default of 102. E-Ink Center observes the system brightness
setting and also exposes a direct frontlight slider, keeping Settings and Quick
Settings synchronized with the broker.

The product ships and verifies the lights service binary, init declaration and
VINTF fragment in the immutable Android overlay.

## Wi-Fi is not brokered

While the Android session runs, the radio's wireless PHY is moved into the
container's network namespace (`wifi-handoff`; see
[`SESSION_SWITCH.md`](SESSION_SWITCH.md)). Android's own `wificond` and
`wpa_supplicant` then own the radio and its saved networks, and the host takes
the PHY back before a stock session starts. E-Ink Center has no Wi-Fi switch of
its own; it only offers the **Keep Wi-Fi awake during sleep** policy described
in [`ANDROID_SLEEP.md`](ANDROID_SLEEP.md).

`rm-androidd` still carries `wifi.*` methods that drive the host's `wpa_cli`.
They can only act on a radio the host owns and are not used by E-Ink Center.
`wifi.connect` passes credentials directly to `wpa_cli` and never returns them
in RPC output or diagnostics.
