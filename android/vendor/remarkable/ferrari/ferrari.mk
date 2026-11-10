# The outer build writes this tiny generated file before including this shared
# integration. This is deliberately a Make include, not inherit-product:
# Android's product inheritance exports PRODUCT_* state but does not propagate
# arbitrary selector variables back to the caller. A direct optional include
# makes the family visible before every target-dependent package/property
# decision while keeping the source tree usable before a target is selected.
-include vendor/remarkable/ferrari/selected-target.mk
RM_ANDROID_TARGET_FAMILY ?= ferrari
ifeq ($(RM_ANDROID_TARGET_FAMILY),chiappa)
RM_ANDROID_HWC_SUFFIX := chiappa
RM_ANDROID_PANEL_DENSITY := 264
PRODUCT_PACKAGES += \
    libremarkable_frame_client_chiappa \
    hwcomposer.chiappa
else
RM_ANDROID_HWC_SUFFIX := ferrari
RM_ANDROID_PANEL_DENSITY := 228
PRODUCT_PACKAGES += \
    libremarkable_frame_client \
    hwcomposer.ferrari \
    gralloc.ferrari_gbm \
    libEGL_mesa_rm_preserved \
    libgallium_dri_rm_preserved \
    libglapi_rm_preserved \
    libGLESv1_CM_mesa_rm_preserved \
    libGLESv2_mesa_rm_preserved
endif

PRODUCT_PACKAGES += RemarkableAndroidCompanion

# Two tiny, ordinary launcher aliases. Third-party APKs are never bundled.
PRODUCT_PACKAGES += AppStarters

# These are the Java apps copied into the integration overlay. Compile their
# dex completely at build time instead of shipping verify-only odex files and
# interpreting their hot paths after every container boot. The overlay build
# and module-scope build both request each oat output explicitly.
PRODUCT_DEXPREOPT_SPEED_APPS += \
    Settings \
    SystemUI \
    Launcher3QuickStep \
    RemarkableAndroidCompanion \
    EinkProvision \
    InkLauncher \
    EinkCenter \
    EinkMetricsHud \
    InkPad \
    MarginNotes

# E-ink-first UI (docs/EINK_UI.md): monochrome high-contrast
# overlays, motion-free defaults, and the paged black-on-white home screen.
# Launcher3QuickStep stays installed as the fallback home.
PRODUCT_PACKAGES += \
    EinkProvision \
    InkLauncher \
    EinkCenter \
    EinkMetricsHud \
    InkPad \
    MarginNotes \
    RemarkableEinkFrameworkOverlay \
    RemarkableEinkSettingsProviderOverlay \
    RemarkableEinkSystemUIOverlay \
    RemarkableEinkLauncher3Overlay

# Frontlight brightness HAL (docs/BRIGHTNESS.md): bridges android.hardware.light
# BACKLIGHT to the host control socket.
PRODUCT_PACKAGES += \
    android.hardware.lights-service.ferrari

# Replace reDroid's acknowledge-everything example with real, bounded host
# power hints. This preserves the complete Android power feature surface; only
# the no-op implementation is replaced.
PRODUCT_PACKAGES -= android.hardware.power-service.example
PRODUCT_PACKAGES += android.hardware.power-service.ferrari

# USB gadget HAL: forwards MTP switching to the host broker (docs/USB.md).
PRODUCT_PACKAGES += android.hardware.usb.gadget@1.0-service.ferrari

# Settings declares both WindowManager Jetpack libraries as optional shared
# libraries. The pinned reDroid layer omitted them, so its Settings odex never
# had the class-loader context it was compiled against and was rejected at
# boot. Ship the standard AOSP libraries (and their required permission XMLs)
# so the broker-aware Settings package can remain fully precompiled.
PRODUCT_PACKAGES += \
    androidx.window.extensions \
    androidx.window.sidecar

PRODUCT_COPY_FILES += \
    vendor/remarkable/ferrari/permissions/remarkable-host-control.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/permissions/remarkable-host-control.xml \
    vendor/remarkable/ferrari/companion/privapp-permissions-com.remarkable.android.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/permissions/privapp-permissions-com.remarkable.android.xml \
    vendor/remarkable/ferrari/einkcenter/privapp-permissions-com.remarkable.eink.center.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/permissions/privapp-permissions-com.remarkable.eink.center.xml \
    vendor/remarkable/ferrari/overlay/product-config/config.xml:$(TARGET_COPY_OUT_PRODUCT)/overlay/config/config.xml \
    vendor/remarkable/ferrari/input/Elan_marker_input.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Elan_marker_input.idc \
    vendor/remarkable/ferrari/input/Elan_touch_input.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Elan_touch_input.idc

# SurfaceFlinger client-target/composition format. 4 = RGB_565 (shipped).
# RGB_565 halves every full-screen composition buffer (the pinned GPU
# memory that bites on 2 GiB) and the bytes the host scans; the panel cannot
# show more than 16-bit anyway. The Ferrari HWC and framebridge key off this
# exact property so gralloc, the staging copy and the wire agree, and the host
# expands 565 to its 32-bit canonical. Set 5 only for an explicit RGBA_8888
# fallback build (docs/PERFORMANCE.md).
RM_ANDROID_COMPOSITION_PIXEL_FORMAT ?= 4

PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.hwcomposer=$(RM_ANDROID_HWC_SUFFIX) \
    ro.vendor.remarkable.usb_broker=true \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    ro.bluetooth.a2dp_offload.supported=false \
    persist.bluetooth.a2dp_offload.disabled=true \
    ro.sf.lcd_density=$(RM_ANDROID_PANEL_DENSITY) \
    ro.surface_flinger.default_composition_pixel_format=$(RM_ANDROID_COMPOSITION_PIXEL_FORMAT) \
    ro.surface_flinger.max_frame_buffer_acquired_buffers=2 \
    ro.surface_flinger.supports_background_blur=0 \
    ro.surface_flinger.set_touch_timer_ms=500 \
    ro.surface_flinger.set_idle_timer_ms=500 \
    persist.sys.autorotation=0

# Public, non-secret product switches consumed by framework and platform-app
# processes. Keep these on the system side: vendor-default properties are not
# readable from every app/HWUI SELinux domain on a Treble build.
RM_ANDROID_HWUI_TRIPLE_BUFFER_APPS := com.android.systemui,com.android.launcher3,com.android.inputmethod.latin,com.google.android.inputmethod.latin,com.remarkable.inklauncher,com.remarkable.eink.center,com.remarkable.marginnotes,com.remarkable.inkpad,com.remarkable.android
PRODUCT_SYSTEM_PROPERTIES += \
    ro.remarkable.device_family=$(RM_ANDROID_TARGET_FAMILY) \
    ro.remarkable.hwui_double_buffer_default=true \
    ro.remarkable.hwui_double_buffer_apps=com.amazon.kindle \
    ro.remarkable.hwui_triple_buffer_apps=$(RM_ANDROID_HWUI_TRIPLE_BUFFER_APPS) \
    ro.remarkable.hwui_gpu_cache_foreground_mb=64 \
    ro.remarkable.hwui_gpu_cache_background_mb=16 \
    ro.remarkable.task_snapshot_cache_entries=3 \
    ro.remarkable.minimal_wallpaper=true \
    ro.remarkable.launcher3_taskbar_only=true

# Performance profile for the 2 GiB tablets with Android capped to ~1.5 GiB
# (docs/PERFORMANCE.md). low_ram selects Android's small-memory device
# profile: no app-switch thumbnails to cache, aggressive process trimming,
# smaller graphics caches — all of which suit a motion-free e-ink device. The
# pinned reDroid base ships desktop-class dalvik heap values (256m growth,
# 512m cap, 0.5 utilization); these tighten them to the phone-class profile
# so a single app cannot balloon the capped cgroup into zram thrash.
PRODUCT_VENDOR_PROPERTIES += \
    ro.config.low_ram=true \
    dalvik.vm.heapstartsize=8m \
    dalvik.vm.heapgrowthlimit=192m \
    dalvik.vm.heapsize=512m \
    dalvik.vm.heaptargetutilization=0.75 \
    dalvik.vm.heapminfree=512k \
    dalvik.vm.heapmaxfree=8m

# Native Wi-Fi: nl80211 wpa_supplicant with the AIDL supplicant service (its
# init rc and vintf fragment install with the module). wificond and the Wi-Fi
# feature XML already ship in the base image; the host hands the radio's phy
# into the container's network namespace at container start. wpa_cli rides
# along for on-device debugging.
PRODUCT_PACKAGES += \
    wpa_supplicant \
    wpa_cli

PRODUCT_COPY_FILES += \
    vendor/remarkable/ferrari/wifi/init.ferrari.wifi.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.ferrari.wifi.rc

# Native Bluetooth. Each target's NXP BT side is driven by the host kernel's
# btnxpuart; a host bridge forwards its HCI user channel into the container,
# and this vendor library hands that descriptor to the stock Bluetooth HAL.
# The base image's rootcanal simulator HAL is shadowed out by the overlay.
#
# reDroid intentionally omits the Bluetooth media side: its AudioPolicy has no
# A2DP device ports and it installs neither the Bluetooth libhardware module
# nor the Android 13 provider.  Keep encoding in Fluoride (the controller
# transport has no codec-offload implementation) and ship the AIDL provider,
# its session libraries, and an AudioPolicy configuration that can route PCM
# to AUDIO_DEVICE_OUT_BLUETOOTH_A2DP.
PRODUCT_PACKAGES += \
    libbt-vendor \
    android.hardware.bluetooth@1.1-service \
    android.hardware.audio.service \
    audio.bluetooth.default \
    android.hardware.bluetooth.audio-impl \
    android.hardware.audio.common@5.0 \
    android.hardware.bluetooth.audio@2.0 \
    android.hardware.bluetooth.audio@2.1 \
    libbluetooth_audio_session \
    libbluetooth_audio_session_aidl

# The inherited reDroid product owns the installed root-policy target, so a
# second PRODUCT_COPY_FILES producer would collide in Kati.  The deployed
# system is always base + the mandatory target runtime overlay; the export
# step therefore stages our root policy from this source file and the overlay
# shadows reDroid's generic policy atomically with the Bluetooth media stack.
# The included Bluetooth policy is still a normal product output because it
# has no inherited producer and is built from the pinned AOSP tree.
PRODUCT_COPY_FILES += \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration_7_0.xml
