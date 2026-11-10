# Android graphics paths

Paper Pro uses the GC600 through the patched Mesa/etnaviv stack. Paper Pro
Move has no 3D GPU and uses Android's explicit software graphics product. In
both cases the stock DRM primary node and e-paper panel remain outside the
container, and Quill is always the final display backend.

## Activation and fail-closed behavior

`RM_ANDROID_GPU_MODE=hardware` is mandatory for the Paper Pro release and
selects the patched Mesa/etnaviv stack. Runtime preparation verifies the render
node, driver identity, cache-maintenance ABI and required immutable files
before Android starts. Transient initialization may retry, but that release
does not silently fall back to software rendering.

`RM_ANDROID_GPU_MODE=software` is mandatory for the Paper Pro Move release.
Its product omits the Ferrari Mesa/GBM modules and render-node device entirely,
uses ANGLE's software backend plus `gralloc.redroid`, and sends the completed
RGB565 client target through staging memory. The signed device metadata keeps
these two policies from being interchanged.

On Paper Pro the OCI device allowlist contains the render node but no DRM card
node. On Move it contains neither. Android therefore cannot modeset the
physical display or take panel ownership on either target.

## Surface transport

SurfaceFlinger creates an RGB565 client target. Paper Pro HWC may export an
eligible linear buffer directly as DMA-BUF; Paper Pro Move HWC is compiled for
staging only. The present message includes pixel format, row stride, damage,
sequence and ownership metadata. Every direct-export rejection also falls back
to the negotiated staging buffer.

The etnaviv exporter waits on the producer fence and invalidates cached CPU
aliases before displayd reads the buffer. Displayd acknowledges only after the
accepted pixels are copied into host-owned canonical memory. The GPU buffer can
then return to Android while the e-paper update proceeds asynchronously.

The host normalizes RGB565, XRGB8888 and RGBA8888 into one canonical byte order.
Changing wire format does not reset tile history or cause an unchanged full
scene to be driven again. The Color-clean mode deliberately accepts complete
GPU scenes but still compares every RGB pixel before scheduling a panel clean.

## Buffer lifetime and memory

The product requests two framebuffer/client-target buffers rather than phone
style triple buffering. Opaque eligible app surfaces may also use the selected
double-buffer path. Transparent, protected, preserved and otherwise unsafe
surfaces retain Android's normal allocation behavior.

Mesa's buffer-object cache is bounded and releases old GEM allocations rather
than retaining an unbounded process history. The runtime memory guard observes
host available memory and PSI because older kernel GEM allocations are not
fully represented by the container memory cgroup. It trims or evicts cached
third-party apps before global host pressure can sacrifice SystemUI or the
taskbar.

RGB565 halves the client-target storage transmitted by Android. Displayd keeps
a 32-bit canonical buffer because the differ, colour transforms, ink
reconciliation and Quill submission all consume stable 8-bit channels; that
single host allocation avoids repeated conversions and is not multiplied per
Android surface.

## Preserved surfaces

Apps that explicitly request `EGL_BUFFER_PRESERVED` receive the patched Mesa
preserved-swap behavior. Damage is still propagated through SurfaceFlinger and
HWC. The product does not globally force transparency or preservation: doing
so would increase memory use and break valid application composition.

## Paper Pro GC600 SystemUI clock workaround

The status-bar clock can enter an offscreen hardware layer when its container
is drawn at partial alpha. On the GC600 path that layer may be sampled with a
vertically mirrored copy of the text. The symptom is already present in an
Android SurfaceFlinger capture, so the host display bridge cannot remove it.

The shared product keeps the SystemUI start-side group at 100% drawing alpha and uses
opaque status-bar surfaces. This prevents the clock from entering the faulty
alpha-layer path without disabling tile status or flushing every GPU primitive
process-wide. The workaround is scoped to SystemUI and does not alter app
rendering. It is harmless on the software-rendered Move target.

## Source components

- `android/patches/mesa-24.0.8/` — EGL damage/preservation, etnaviv submission,
  cache and GC600 behavior
- `android/vendor/remarkable/ferrari/cachegralloc/` — allocation metadata and
  cacheable wrapper
- `android/vendor/remarkable/ferrari/hwcomposer/` — HWC1 policy and transport
- `host/src/frame_transport.cpp` and `host/src/displayd.cpp` — validated host
  receive, canonicalization and panel scheduling

`scripts/prepare-mesa-preserved.sh`, `scripts/build-android-overlay.sh` and
`scripts/verify-build.sh` require the complete coherent patch set and reject a
partially staged driver.
