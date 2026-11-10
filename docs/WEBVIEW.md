# WebView startup: fixed-size shared memory

## Symptom and cause

The WebView shell (`org.chromium.webview_shell`) crashed during WebView
initialization, before loading a page. The installed provider was
`com.android.webview` 151.0.7922.71. The native crash was SIGTRAP in
`libwebviewchromium.so`, preceded by `SharedMemoryRegionGetProtectionFlags
failed` messages.

This Android 13 port uses memfd (`sys.use_memfd=1`). Its old libcutils allocator
created resizable memfds, without `F_SEAL_GROW | F_SEAL_SHRINK`. Chromium rejects
those descriptors because their size can change after validation. The subsequent
ashmem ioctl error is misleading: enabling an ashmem device is not the fix.

Primary sources:

- [Chromium's size-seal security change, April 14, 2026](https://github.com/chromium/chromium/commit/e5c6c0be532cd4f1c8a4a358eb38fa12b4027ed7).
- [The installed Chromium version's shared-memory implementation](https://github.com/chromium/chromium/blob/151.0.7922.71/base/android/linker/ashmem.cc).
- [Android's current libcutils implementation](https://android.googlesource.com/platform/system/core/+/refs/heads/main/libcutils/ashmem-dev.cpp).

## Repository fix

`android/patches/android-13.0.0_r82/system-core-ashmem-size-seals.patch` backports
size sealing immediately after memfd allocation/truncation. A sealing failure
closes the descriptor and returns an error. Shared writes remain allowed, and
clients can still restrict future writable mappings. No Chromium checks,
sandbox settings, API levels, kernel configuration, or provider APKs are changed.

The common Android patch pipeline applies the backport for both products.
Artifact export and the focused development-overlay builder carry
`system/lib64/libcutils.so`; full AOSP images already include that library.

## Verification

The patch is exercised by a native regression test, `AshmemTest.MemfdSizeSeals`,
built from the patched `libcutils_test` and run on a Paper Pro against both the
original and the patched library:

| Check | Original library | Patched library |
| --- | --- | --- |
| Size seals / reject growing and shrinking (including duplicated fd) | Fail | Pass |
| Shared writes and later read-only protection in the new regression test | Pass | Pass |
| BasicTest, ForkTest, FileOperationsTest, ForkMultiRegionTest | Pass | Pass |
| Existing ProtTest and ForkProtTest | Fail | Fail, same assertions |

The two unchanged failures exercise legacy ashmem ioctl/protection semantics
that differ on this memfd-backed system, including a write-only/read-denial
assumption. They remain visible; the full native suite is **not** green.

Application-level behaviour with the patched library on a Paper Pro:

- HTML renders and JavaScript changes the visible page.
- Repeated cold launches survive, each with a sandboxed renderer.
- An HTTPS page renders.
- Framework boot completion stays set; no new native fatal crash is logged.
- Chromium tile-memory warnings still appear; the patch is not a claim that
  every rendering or performance issue is resolved.

Only the Paper Pro was exercised on hardware; the Paper Pro Move uses the same
source fix but has not been validated.

The repository integration tests run with
`python3 -m unittest deployment.tests.test_webview_shared_memory`.
