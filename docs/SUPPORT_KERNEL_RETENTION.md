# Diagnostic-kernel retained boot recorder

An optional **diagnostic kernel image** records an Android boot attempt's kernel
log into a small, owned region of the inactive Android root partition. If the
attempt fails, the evidence can be recovered later from the untouched stock slot
and turned into a normalized, privacy-filtered report.

This repository contains the recorder (a kernel patch), the capsule helper, the
offline reader, an optional early-userspace observer and their build scripts
(`kernel/support/`, `scripts/build-support-*.sh`,
`scripts/package-support-kernel-source.py`). All of these only read and write
local files. A report is a local, mode-0600 JSON file that its owner may choose
to share; nothing in these repositories uploads it.

## Scope

Collect evidence without depending on SSH, systemd, the encrypted home mount or
Android starting; recover it from the healthy stock slot, leaving that slot's
boot image unchanged. Reports stay bounded and privacy-filtered.

The distinction between **recording into RAM** and **retaining across reset**
must stay visible in the design and any UI. Missing retained evidence does not
prove that U-Boot failed to enter Linux. No pre-eMMC reset retention, complete
final-panic capture or complete userspace logging is provided. A partial
capture's stopping reason remains unknown unless a valid durable end record
supports a stronger statement.

## Build

`scripts/build-support-kernel.sh` reuses the checksum-verified local kernel
archive of the selected stock base (`RM_STOCK_BASE`) and the port's existing
source with its six kernel patches. It builds isolated source/output trees
under `build/stock-<release>/{ferrari,chiappa}/support-kernel`.
`kernel/support/instrument.patch` adds the built-in recorder, initcall tracing
and a before-userspace milestone. The only configuration delta is
`LOG_BUF_SHIFT=20` instead of 17, to retain early messages until eMMC is ready;
the build fails on any other delta. No initramfs, startup unit, module loader,
SSH connection, `/home` decryption, stock-kernel patch, bootloader patch, PMIC
change or partition-table change is needed for recording. The ABI release is
unchanged and the device trees are byte-compared with the stock build.

## Recording region and ownership

The recorder uses 4 MiB at offset 1 GiB **inside the verified Android root
partition**, beyond the extent of its ext4 filesystem. The location is not
assumed safe merely because it looks unused. `capsulectl` requires the exact
inactive Android root mounted read-only, the expected identity and kernel
release, a valid checksummed ext4 superblock, at least 4 MiB of separation from
the filesystem, a large enough partition, and every byte of the proposed capsule
to be zero. Unsupported geometry is refused; no filesystem is resized.

An ownership header binds the capsule to the filesystem UUID/size, the partition
and a random attempt token. These identifiers are not part of any report.
Before each data write, the kernel revalidates the filesystem's on-disk
checksum and geometry. It uses aligned block I/O, FUA and cache flushes, bounded
to the capsule. Page CRCs, sequence numbers and the token make torn writes and
cross-attempt mixing detectable. A nonempty first record prevents the next boot
from overwriting an earlier capture (`-EALREADY`). Cleanup requires the same
token and a verified inactive Android identity; the owner header is cleared last.

## Recorder behaviour

The recorder drains printk for at most 600 seconds, polls idle logs at 100 ms
intervals, and stops when the capsule is full or I/O fails. A total panic or
hang may prevent the recorder thread from running: **only successfully flushed
records are guaranteed to be recoverable, not the final panic text**. This is
not a panic-context MMC driver; see the [kernel pstore documentation's
panic-I/O restrictions](https://docs.kernel.org/admin-guide/pstore-blk.html#attentions-in-panic-read-write-apis).
Before eMMC/backend readiness, messages exist only in RAM. A long power-button or
power-cut test is a separate hardware test that a successful software reset does
not imply.

At a normal reboot a notifier requests a final drain while block I/O is still
available, waiting at most two seconds. Only a durable final frame containing
that request qualifies as `reboot_flush_completed`; later shutdown activity is
outside that boundary. A missing end marker never implies success, and a
completed recording window is not a healthy-boot verdict.

## Recovery and the offline reader

`capsulectl inspect/read` can recover from a healthy stock slot without booting
the Android filesystem. `read` emits private raw kernel data and must never be
sent anywhere. `scripts/build-support-report.sh` builds the Rust offline reader,
which checks capsule CRCs and the expected token, accepts only a valid record
prefix, and creates a new mode-0600 normalized JSON report.

The report contains fixed milestones, bounded initcall history with
microsecond timings and return codes, recognized fault signatures (errno,
approved PC/LR and stack symbols) and descriptions of warnings and errors taken
from the compiled-in catalog `kernel/support/messages.tsv`. It never contains
raw kernel messages, addresses, process names, paths, command lines or device
identifiers; symbol names come only from the compile-time allowlist of the
matching diagnostic kernel. Each message states whether it matched a known
template, only a broad category, or remained unrecognized. Errno, public stack
functions and the latest initcall without an observed return provide context,
not automatic fault attribution; a nonzero initcall return is not by itself a
fatal boot failure. Healthy boots also produce known warnings (for example the
early `class_find_device` warning from the recorder and SquashFS xattr notices),
so treat the catalogued baseline messages as observations rather than evidence
that Android cannot boot.

Kernel-detail schema 2 allows 768 initcalls, 128 warning/failure entries and 16
stack frames per entry. At capacity, severe faults displace less important
entries; within one priority, the earliest are retained. Explicit coverage,
omission and rejected-record counts prevent a claim of complete evidence when
data is unavailable. The initcall and stack-symbol allowlists are the public
`initcall-symbols.txt` and `stack-symbols.txt` produced by the matching kernel
build; they are never generated from device logs.

## Optional startup observer and runtime trace

The independent kernel recorder never depends on userspace. A temporary early
unit (`kernel/support/observer.service`, `observer.rs`) can additionally write
bounded, structured service-state records to `/dev/kmsg` so they are retained in
the capsule. Service names are reduced to public aliases, and any journal text it
forwards passes the targeted redaction rules in `redact.rs` (credential-like
assignments, bearer tokens, URLs, e-mail addresses, UUIDs, MAC/IP addresses,
long identifiers and private path prefixes). `manager.conf` makes PID 1 log to
the kernel buffer, and `runtime-trace.sh` adds line-number checkpoints (never
expanded arguments or environment) around runtime preparation. These files exist
only in a diagnostic attempt.

## Bootloader and retained-memory constraints

The 3.29.1.0 stock update installs a newer vendor U-Boot (`caca3f2591c5`). Its
boot-selection strings are unchanged, but the retained-memory findings below
have not been re-derived from its source and hold for 3.28.0.172 only.

The design rests on source evidence for the exact 3.28 sources (kernel
`linux-imx-rel-5.8-xenu-3.28.0.172-2418a6dae57b`; U-Boot from reMarkable's
`uboot-imx-rm` repository, branch `rmpp_2025.04_v3.28.x`, archive
`uboot-imx-rel-5.8-xenu-3.28.0.172-a8ec0b6d5d53.tar.gz`, 48540124 bytes, SHA-256
`40447ebd6ac1b2cb44357880a496ed0becd778b917d8275642092e3d62e9824f`):

- In that U-Boot, `common/bootlog.c:bootlog_relocate()` clears the entire DDR
  bootlog buffer before copying the new SPL log, and `bootlog_get()` also clears
  the initial SPL buffer. `board/reMarkable/ferrari/spl.c:board_init_f()` calls
  DDR initialization and then bootlog relocation. The vendor bootlog region
  therefore cannot preserve the previous kernel's evidence through a restart.
  This concerns the verified 2025 source, not older bootloaders.
- The kernel's `drivers/platform/remarkable/bootlog.c` only reads the **current
  bootloader's** handed-over buffer. `CONFIG_BOOTLOG=y` does not make it a
  persistent printk recorder.
- `Documentation/admin-guide/ramoops.rst` requires retained, early-reserved
  memory. Reserving RAM in the Android device tree alone does not reserve it in
  the unchanged stock kernel, nor prove survival of a long power-button reset. No
  safe shared retained region has been verified on these tablets.
- `fs/pstore/blk.c` supports durable block-backed capture once storage is usable,
  but its generic backend opens a whole dedicated block device. Pointing it at an
  existing filesystem partition would be destructive; the Android, root, data and
  swap partitions must not be supplied as whole pstore devices, and apparent
  filesystem slack is not automatically an owned log area.
- A 3.28 OS version does not establish which bootloader executed: each slot's
  eMMC boot area can carry a different U-Boot build.

## Coverage distinction

Two different coverage claims must not be conflated:

1. **Kernel-only storage-backed logging** (what this implements): no userspace
   recorder or SSH dependency. Earlier printk records can be copied once eMMC and
   the logging backend are usable. A hang before that point, or a storage failure,
   can still leave no durable record.
2. **Retained evidence from the earliest kernel execution**: additionally needs a
   separately verified persistent-memory mechanism across the actual reset and
   stock boot, or independent external capture such as serial. It cannot
   establish events before kernel entry unless the bootloader is also observed.
   No such mechanism has been verified here.

OP-TEE reservations, undocumented SNVS bits, arbitrary RAM and seemingly unused
raw sectors are not valid retention mechanisms for the second, and a userspace
script or initramfs recorder is not a substitute for kernel-only capture.

## Test requirements

Any test must keep a verified original Android FIT, leave the stock FIT intact,
verify both slot mappings and the return path, bind records to a single attempt,
recover before cleanup, and exercise retained evidence after an intentional
failure before PID 1. Restoring a FIT must restore its owner and mode as well as
its content. Hardware retention claims additionally require testing the actual
forced-reset procedure, not only a normal reboot. The capsule parser validates
checksum and geometry for 1, 2 and 4 KiB ext4 block sizes; the Paper Pro Move's
Android filesystem uses 1 KiB blocks, unlike the Paper Pro's 4 KiB.
