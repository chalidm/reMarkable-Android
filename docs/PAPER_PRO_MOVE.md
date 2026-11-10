# Paper Pro Move target

The Paper Pro Move target is selected with `RM_TARGET=chiappa`. It lives beside
the original Paper Pro (`ferrari`) target and does not replace or weaken that
build. Both targets share the Android UI, host protocol, Quill adapter and
installer safety model; hardware-specific values come from
`config/targets/chiappa.env`.

## Supported hardware boundary

The supported baselines are stock 3.28.0.172 and 3.29.1.0
(`config/stock/chiappa-<release>.env`) with:

- model `reMarkable Chiappa`, compatible `fsl,imx93`;
- kernel `6.12.49+git-imx93-chiappa-g2418a6dae57b` (3.28.0.172) or
  `6.12.49+git-imx93-chiappa-geadc2c7b4701` (3.29.1.0);
- 954 x 1696 logical panel geometry at 264 dpi;
- a 960-pixel-wide Quill RGB32 backing image (3840-byte aligned row) whose
  rightmost six allocation columns are not exposed to Android or damage;
- two Cortex-A55 CPU cores and approximately 2 GiB RAM;
- no 3D GPU and no DRM render node (only the stock display card);
- AHAB-container `boot/fitImage.ahab` boot artifact;
- Quill library SHA-256
  `e96036b72d8cac18a6d237630ad7575ddeb0a4d528f7eb99d7ee4b46a0a4babf`
  (3.28.0.172) or
  `7009fa998546baf7597772f8109f251237f6873f9c526530806cb6fc05b86371`
  (3.29.1.0).

The 3.29.1.0 baseline is built and verified offline; it has not yet been run on
a Move.

The installer also binds the exact stock-kernel string, Quill digest, equal
4 GiB A/B root geometry and live boot-writer manifest. A Paper Pro payload
cannot be selected for a Move, or vice versa.

## Official build inputs

The kernel is built from reMarkable's published source archive for the selected
stock release in
[`reMarkable/linux-imx-rm`](https://github.com/reMarkable/linux-imx-rm) using
`chiappa_defconfig` and `chiappa.its`. This archive includes the USB IPL OCOTP
cell and the read-only LPGPR attribute the port relies on, so no local patch is
needed for them. The build requires every generated DTB to match the
pinned stock FIT. The regular FIT is then wrapped with the official
NXP IMX9 AHAB flow supplied by reMarkable's Cortex-A55 Chiappa 5.7.119 SDK.
U-Boot and both eMMC boot areas remain untouched; their reference
implementation is in
[`reMarkable/uboot-imx-rm`](https://github.com/reMarkable/uboot-imx-rm).

## Graphics and display

The i.MX93 has no 3D GPU, so the Move product does not install the Ferrari
etnaviv Mesa or GBM gralloc modules. Android uses its software graphics path,
SurfaceFlinger produces one RGB565 client target, and `hwcomposer.chiappa`
copies that target into the bounded frame protocol. Direct layer/FD delivery
is compile-time disabled.

On the host, displayd uses the same exact canonical comparison and Quill
waveform policies as Paper Pro, but with the Move geometry and three row-scan
lanes. It copies each 954-pixel Android row into Quill's independently aligned
960-pixel backing row and never submits the six padding columns as panel
damage. The lane count is explicit release metadata and can be benchmarked
without changing Android mode semantics.

## Build

```bash
RM_TARGET=chiappa ./scripts/install-sdk.sh
RM_TARGET=chiappa ./scripts/build-kernel.sh
RM_TARGET=chiappa ./scripts/build-target.sh
RM_TARGET=chiappa RM_ANDROID_SIGNING_CONFIG=/external/keys/android-signing.json \
  ./scripts/build-android.sh
RM_TARGET=chiappa ./scripts/prepare-runtime.sh
RM_TARGET=chiappa ./scripts/build-host-payload.sh
RM_TARGET=chiappa make verify-build
```

The build reuses an already complete pinned Android source checkout. It does
not fetch AOSP again unless a required pinned project is missing.
