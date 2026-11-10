# Installing APKs copied over USB

## Cause

Files' Downloads/Recent view can delegate an APK to Downloads UI via
`ACTION_MANAGE_DOCUMENT`. Downloads UI builds an install intent using the
MediaStore entry's owner package as the originating UID.

MTP, DownloadProvider, and DownloadProviderUi share `android.media`. When an APK
has that shared UID as its owner, the old media-backed path falsely treats the
USB infrastructure as an app requesting installation. Package Installer rejects
that UID because it does not declare `REQUEST_INSTALL_PACKAGES`, then finishes
without a visible error: the installer window flashes and closes.

Browsing internal storage's physical `Download` directory uses an external
storage document URI instead. It does not pass through the same attribution
helper, which explains why opening the identical file there works.

The original [AOSP helper](https://android.googlesource.com/platform/packages/providers/DownloadProvider/+/android-13.0.0_r82/src/com/android/providers/downloads/OpenHelper.java)
already excludes its own UID for DownloadManager records, but not for
MediaStore-backed downloads. This patch makes those two paths consistent.

## Fix and security boundary

`android/patches/android-13.0.0_r82/download-provider-usb-apk-source.patch` changes
the MediaStore path to forward only positive owner UIDs different from
`Process.myUid()`. A USB-owned file then receives the existing unknown-source
warning and installation confirmation instead of an immediate rejection.

This does **not** bypass Package Installer checks, mark files as trusted, grant
installation permissions, inspect arbitrary app permissions to decide whether
to discard their identity, or change app-ops. Other apps' originating UIDs,
origin/referrer URIs, MIME type, and document URI grants are preserved. Partial
download handling and non-APK behavior are unchanged.

The patch is registered in the common Android source pipeline for both tablet
families. Focused artifact export/overlays include `DownloadProviderUi.apk`;
full signed runtime builds already include it. The media-backed method is used
in Downloads UI and is removed as unused from the provider APK by R8, so only
the UI component carries the change.

## Tests

`DownloadProviderOpenHelperTests` targets the real Downloads UI APK. Its six
instrumented tests cover the shared-media UID, an ordinary app UID, no owner, a
removed owner, a root owner and non-APK behaviour, including intent metadata
and grant preservation. On the unpatched UI five pass and the shared-media case
fails; on the patched UI all six pass. The tests target the UI APK because the
provider APK no longer contains the method.

Two negative checks matter for the security boundary: a file owned by an app
that lacks the installation permission is still rejected, and the physical
Download-folder route still reaches the installer prompt.

Repository integration checks:

```sh
python3 -m unittest deployment.tests.test_usb_apk_source
```

Only the Paper Pro was exercised on hardware; the Paper Pro Move builds the
same source fix but has not been validated.
