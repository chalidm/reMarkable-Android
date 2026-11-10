# Android host authentication

Paper Pro and Paper Pro Move use the same permission contract. The host reads
Unix-socket peer credentials and supplementary groups from the kernel; a JSON
package name or owner string is not proof of identity. Host-control permissions
are platform-signature-only and map to explicit OEM groups.

| Client | Host authority |
| --- | --- |
| E-Ink Center | Display, standby, screen-state coordination, predictive ink, canonical-frame capture |
| Switcher / power menu | Bounded power and stock-session requests |
| E-Ink Metrics | Read-only display metrics |
| Sketch | Predictive ink and canonical-frame capture |
| Margin Notes | Predictive ink and canonical-frame capture |

Android itself runs without SELinux (see [`SAFETY.md`](SAFETY.md)), so none of
these decisions may rely on a policy rule: host authority comes only from the
caller's kernel-verified UID and supplementary groups, and the companion's
launcher entry sends its request only after a tap on its own button; its power
menu is not exported.

Each application must have its own UID. Sharing the platform certificate does
not require sharing a UID. The switcher requests neither an ink-canvas role
nor network-management permissions. Margin Notes embeds the
shared drawing editor in its own private activity, preserving notebook
ownership rather than depending on cross-app filesystem access.

## Canonical-frame capture

`display-snapshot.sock` returns a bounded RGB565 crop of displayd's canonical
frame, which is the composed screen exactly as it is sent to the panel. That
includes the content of apps that set `FLAG_SECURE`, because the flag only
restricts Android's own screenshot and recording paths. The socket admits any
peer that holds both the common control group (`HOST_CONTROL`) and the ink
group (`HOST_INK_CONTROL`) and is not the shared system UID. E-Ink Center,
Sketch and Margin Notes can therefore each read the whole screen. The
platform-signature requirement and the per-application UIDs are the only
barrier, so grant `HOST_INK_CONTROL` to a new client only with that in mind.

Native framework/HAL connections are separate: composition, USB, and standby
framework messages use their configured system identity; Bluetooth uses the
Bluetooth identity. Power/lights HALs hold only the common gate and HAL role.
These exceptions do not authorize shared-system-UID apps to make display,
capture, metrics, or power/session application requests.

## Local JSON-RPC boundary

`host/src/json_rpc.cpp` implements small field extractors for the bounded local
control protocol, not a general JSON parser. It does not validate complete JSON
syntax, nesting or duplicate-key scope, and does not support Unicode escapes.
Successful parsing is neither proof of identity nor authorization.

`androidd` authenticates the Unix-socket peer before parsing, caps requests at
16 KiB, authorizes the selected method and validates its parameters before
acting. Keep those checks at the call site. Do not expose these extractors to
public network input or reuse them as validators for untrusted documents.
A network-facing interface needs a proper JSON parser, schema validation and
its own authentication, authorization and resource limits.

## Install and update compatibility

On clean Android 13 installs, `sharedUserMaxSdkVersion=32` ignores the legacy
shared-UID declaration. APK updates do **not** migrate an existing shared UID.
Consequently a granted-permission list alone is insufficient: the same old
shared UID can show the union of several applications' permissions while the
host correctly refuses it.

Sketch has a bounded compatibility fallback through the already-authorized
E-Ink Center controller. That does not repair other legacy app identities or
make a legacy installation equivalent to a clean one. Such an installation
needs a backed-up identity migration or a clean data image, not relaxed host
authorization, repeated permission grants, or a Dalvik cache wipe.

Production data images are verified pristine. Both product build gates check
the compiled package identities, common platform signer, and exact requested host roles against
`host-app-auth.tsv`. The device smoke test and attended overlay deployment
also run `check-host-app-auth`: it checks private UIDs, exact granted roles,
real supplementary groups for running clients, and credential/device-encrypted
data ownership. Cache directories must use the app's cache GID; current and
reference ART profile directories must use Android's respective app/shared GIDs.
It rejects excess roles, missing roles, and another UID's retained files. It is read-only and does
not open applications or change user data. An incompatible legacy identity
must not be reported as a successful authenticated deployment.

Persistent E-Ink Center APK updates use Android's staged-update mechanism and
activate when Android restarts. Do not remove persistence or weaken an
authorization check to bypass the live-update restriction.

The guest-visible runtime directory is a separate interface boundary, not just
a bind-mount rename. USB and Bluetooth must publish their socket and state files
under `/run/remarkable-android-guest`, with the native client's intended group.
`check-guest-interfaces` verifies both host ownership and access as Android's
actual system/Bluetooth identities. It also checks that `UsbDeviceManager` was
constructed and observes the host state. An active host service is not enough.

Attended deployments verify the SSH host key by default. Configure a trusted
known-hosts file with `RM_ANDROID_SSH_KNOWN_HOSTS`, or a device configuration
with `RM_ANDROID_SSH_CONFIG`; optional connection reuse uses
`RM_ANDROID_SSH_CONTROL_PATH`. Changed keys are never silently accepted.

After APK updates, `optimize-host-apps` asks PackageManager to compile only the
seven project applications still lacking accepted optimized code. It preserves
app data and unrelated ART caches, and is not an automatic boot-time workload.
`--check` reports state without compiling.

The provisioner declares package visibility only for the two optional resident
services it manages. Each boot reconciles actual package state, rather than
trusting an old completion counter, and disables at most one default-enabled
service. An explicitly user-enabled service is preserved. The diagnostic
`remarkable_eink_resident_trim_state` distinguishes absent, disabled, explicitly
enabled, pending and unknown packages; build checks require the matching APK.
Android may defer a never-opened app's boot broadcast even when it is a system
package. The host's UI-readiness gate checks the provisioner's current-boot
marker and makes one bounded, explicitly targeted boot delivery if needed. It
does not replay boot broadcasts to other apps or disable their background limits.

## Migrating a development data image (developers only)

Data images created by pre-release development builds gave four clients the
shared system UID: companion, Metrics, Sketch, and Margin Notes.
`deployment/android_identity.py` is an offline metadata preparer for them.
It is not an installer step, a live PackageManager editor, or a general-purpose
UID renumberer. It rejects missing, already migrated, ambiguous, or unexpected
records and never changes its inputs. Clean installations do not need it.

An attended repair requires all of the following:

1. Stop Android and unmount its data image. Make a complete image backup,
   verify both SHA-256 hashes, and keep an independent computer-side copy.
   Prepare a tested rollback before modifying the original.
2. Capture `packages.xml`, `packages.list`, `appops.xml`, and
   `occupied-uids.txt` from that same offline image into a private input folder.
   Include existing app-data owners in the occupied UID list. This workflow
   supports the single Android user 0; do not apply it blindly to other users.
3. Run `python3 deployment/android_identity.py --input PRIVATE_INPUT --output NEW_PRIVATE_OUTPUT`.
   It allocates unused application IDs and changes only typed UID fields in
   the current and disabled-system package records. Certificates, signatures,
   interned strings, and unrelated ABX bytes remain unchanged. It changes only
   the affected packages' AppOps identities, never the global system-UID policy.
   `packages.list` does not inherit the old shared permission-group union.
4. Recheck source/replacement hashes immediately before applying. Update both
   CE and DE directory/file owners while Android is stopped; preserve document
   contents and directory inodes. Reject symlinks, hard-linked files, or
   unexpected ownership. Quarantine regenerable caches/profiles in the private
   backup and recreate their directories with Android's cache/profile ownership.
   Do not change unrelated applications, the system UID, or global keystore data.
5. Restart Android, update the affected APKs using PackageManager, and run the
   runtime authentication/ownership audit. Check saved-file hashes and actual
   app operations, including Margin Notes capture, saving, and its private editor.
   Inspect recents for obsolete tasks retaining the old UID/affinity; remove
   only confirmed stale task IDs through ActivityManager, not all user tasks.
   Verify a subsequent ordinary restart before retiring automatic rollback.

Migration output contains private package metadata and must remain outside
published source and release artifacts. It is covered by the full data backup;
changing an APK or clearing Dalvik alone cannot undo or perform this migration.

The embedded editor's format strings must not collide with the host app's
resources. `inkpad_page_label` is deliberately distinct from Margin Notes'
three-field `page_label`; AAPT otherwise silently overrides the library string
and the editor crashes when opened, despite valid permissions and ownership.
