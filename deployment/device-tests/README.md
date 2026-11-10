# Packaged device verification

`packaging/rootfs/usr/lib/remarkable-android/device-smoke-test` is the
read-only health gate installed in the Android host. It verifies:

- the running and selected Android slot agree;
- the packaged kernel and module release match `config/target.env`;
- immutable Android base/overlay hashes match their manifest;
- Android 13 reached framework readiness at 1620 x 2160 and 228 dpi;
- Ferrari HWC, RGB565 transport, etnaviv cache handling and host brokers are
  active;
- the input device capability tables expose marker pressure/tilt but no false
  finger pressure/hover axes; and
- no forbidden root or boot-state device is visible inside the container.

The test does not touch the panel, synthesize input, change a slot, clear a
failure counter or reboot. It is an attended post-install check and is **not**
part of the boot acknowledgement: the separate boot-success service
(`ack-android-boot`) clears the Android failure counter on its own, after the
kernel release, bridge services, framework readiness and selected slot check
out (the immutable image hashes are verified earlier, when the container
starts).

Run it after Android reaches host SSH:

```sh
/usr/lib/remarkable-android/device-smoke-test
```

A failure must not be bypassed or acknowledged manually. Because the failure
counter has already been cleared by the time this test can run, no automatic
fallback follows: preserve system logs and return to the untouched stock slot
with the recovery path in `docs/DEVICE_BRINGUP.md`.
