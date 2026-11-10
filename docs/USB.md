# Android USB and MTP

The stock host owns the physical USB controller and configfs gadget. Android
never receives the UDC or configfs mount. A narrow host broker exposes only the
compositions needed for Android file transfer while preserving the USB/RNDIS
SSH recovery path.

## Architecture

```text
Android Settings / UsbDeviceManager
        |
patched UsbDeviceManager control client
        |
/dev/remarkable/usb-control.sock
        |
rm-android-usbd (host, peer-credential checked)
        |
stock configfs gadget + FunctionFS MTP endpoint
```

The socket accepts root or Android `AID_SYSTEM` peers and a fixed schema. It
does not accept shell commands, paths, arbitrary descriptors or configfs
attributes from the guest.

## Supported states

The broker supports the normal network/debug composition and a composition
which adds MTP. Product/vendor IDs, manufacturer/device strings and function
ordering are fixed by the host configuration. Android publishes the user's
choice, but the host remains authoritative.

Changing composition is transactional:

1. validate peer and requested supported state;
2. keep the current gadget record for rollback;
3. unbind the UDC;
4. apply only the known links and descriptors;
5. bind and verify the resulting state;
6. publish an atomic runtime marker; or
7. restore and verify the previous composition on failure.

The broker serializes changes and coalesces duplicate requests. A watchdog
reconciles runtime markers, FunctionFS and actual configfs state after daemon or
Android restart.

## File-transfer boundary

Android's MTP server exposes only Android `/data/media` through FunctionFS.
The host does not mount that filesystem and the guest cannot browse stock
documents or encrypted home storage through MTP. USB diagnostics redact device
identity and never record filenames or transferred content.

## Session switching and sleep

MTP is disarmed before Android is stopped or frozen for a Xochitl session. A
volatile marker records whether it was active, and return to Android restores
it only after the guest and USB broker are ready. Crash reconciliation always
prefers the safe base composition.

VBUS is a hard suspend blocker. Sleepd does not put host NetworkManager to sleep
or release the USB-related wake path while cable presence is unknown or active.
Cable attachment during a suspend transaction cancels the final unlock.
The target build reads the board's real charger signal (`max77963-charger` on
Paper Pro, `max77818-charger` on Move); the two paths are never guessed at
runtime or shared across device builds.

## Android integration

The framework patch routes supported USB function changes to the host socket
and reports the acknowledged state back to UsbDeviceManager. Unsupported
functions fail rather than being silently mapped. The immutable overlay ships
the patched framework artifacts and their matching precompiled output.

The host and Android sides use the same protocol version. Build verification
checks the socket group, service ordering, framework markers and complete
payload membership so a one-sided update cannot be packaged.

## Attended interface hot-patches

`scripts/deploy-overlay.sh` stages and verifies USB, Bluetooth, FunctionFS and
the guest health checks alongside the new OCI runtime. For an interface-only
repair, `scripts/deploy-host-interfaces.sh` uses the attached device's verified
family and its matching cross-built binaries. It does not replace display,
waveform or Android data files.

Both entry points back up runtime units and helpers, arm automatic rollback,
and start activation independently of SSH because USB may re-enumerate. Android
is restarted once: publishing a missing USB state directory after system_server
has started does not construct its missing USB manager. A transaction is accepted
only after Android is ready, both native guest interfaces are reachable, the
app-authentication audit passes, and running daemon hashes match the bundle.

The recovery bundle path is printed after deployment. Its
`guest-interface-transaction.sh restore BUNDLE` command restores the previous
runtime interfaces even after a successful transaction. This is a runtime-only
hot-patch: rebooting the host removes its unit overrides and bind mounts; fresh
payload builds include the permanent service/helper definitions instead. No
stock root partition, boot selector or USB SSH authentication is changed.

## SSH credential continuity

USB SSH terminates in the host Dropbear service in both Android and the
same-slot Xochitl session. Xochitl persists the developer password shown in
Settings on encrypted `/home`, but the composed Android host uses a volatile
`/etc` overlay. Before every Android container start, a fixed helper validates
the root-owned Xochitl settings file and synchronizes that password into the
live shadow database through `chpasswd` stdin. The value is never placed in a
command argument or journal message.

This makes the password shown by reMarkable Settings valid again as soon as
Android starts, including after a direct cold boot that never launched
Xochitl. A missing, ambiguous or unsafe settings file is logged generically
and does not block the Android boot; recovery can still use the untouched
stock slot or an installer-created one-boot key.

### SSH host identity when alternating tablets

Both tablet models use `10.11.99.1` for USB networking, but each has its own SSH
host key. Stock Dropbear stores that key in `/home/root/.dropbear`, bind-mounted
at `/etc/dropbear`; ordinary Android/same-slot switches do not replace it.
Switching physical tablets, or a factory reset that removes the persistent
key, can therefore produce a host-key warning for the same address.

Keep separate, verified `UserKnownHostsFile` records (or `HostKeyAlias` values)
for each tablet. Do not disable host-key checking or automatically accept a
replacement. Confirm the physical device and its fingerprint first; a changed
key on the same tablet without a reset still requires investigation.
