# reMarkable Android vendor layer

This tree is copied into `vendor/remarkable/ferrari` by
`scripts/install-aosp-overlay.sh`. It adds the native-resolution frame client,
an HWC 1.5 module with conservative surface-damage forwarding (adapted to
Composer 2.1 by Android), target-selected Paper Pro/Paper Pro Move geometry,
the privileged host-control companion, and the reference low-latency ink
canvas. Paper Pro uses the etnaviv-backed product path; Paper Pro Move builds
the same interface around a software-rendered client target.

It also carries the e-ink UI layer documented in the repository's
`docs/EINK_UI.md`: opaque high-contrast resource overlays, motion/shadow
removal, SettingsProvider animation defaults, SystemUI colour/alpha fixes, the
paged `launcher/` home screen selected before its first activity, and the
E-Ink Center's per-app waveform, refresh, colour, pen and standby controls.

The Android 13 ARM64-only core product already emits
`dalvik.vm.dex2oat64.enabled=true`; this layer deliberately does not duplicate
that property, while the release gate still verifies its final value.

The apps in this tree never open the panel, eMMC or boot-control devices; they
talk only to permission-restricted Unix sockets provided by the Linux host. Wi-Fi
is the exception to host mediation: the radio is moved into the container's
network namespace and Android's own Wi-Fi stack drives it. Android's Health HAL
likewise reads battery state from sysfs.
