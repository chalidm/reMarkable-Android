find_package(JPEG REQUIRED)

add_library(rm_android_core STATIC
    src/color_adjustment.cpp
    src/control_auth.cpp
    src/cpu_boost.cpp
    src/deferred_activity.cpp
    src/display_policy.cpp
    src/display_snapshot.cpp
    src/frame_transport.cpp
    src/hall_policy.cpp
    src/input_transform.cpp
    src/ink_state.cpp
    src/json_rpc.cpp
    src/motion_mode.cpp
    src/performance_metrics.cpp
    src/session_logic.cpp
    src/settled_refresh.cpp
    src/sleep_protocol.cpp
    src/standby_image.cpp
    src/tile_diff.cpp
    src/usb_protocol.cpp
    src/touch_gesture.cpp
    src/xovi_session.cpp
)
set_target_properties(rm_android_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(rm_android_core PUBLIC include)
set(RM_ANDROID_DISPLAY_WIDTH "1620" CACHE STRING "Logical panel width")
set(RM_ANDROID_DISPLAY_HEIGHT "2160" CACHE STRING "Logical panel height")
set(RM_ANDROID_DISPLAY_DPI "228" CACHE STRING "Logical panel density")
set(RM_ANDROID_PANEL_BUFFER_WIDTH "${RM_ANDROID_DISPLAY_WIDTH}" CACHE STRING
    "Vendor Quill backing-buffer width")
set(RM_ANDROID_DEFAULT_SCAN_LANES "3" CACHE STRING "Default CPU scan lanes")
set(RM_ANDROID_DEVICE_FAMILY "ferrari" CACHE STRING "Exact target device family")
if(NOT RM_ANDROID_DEVICE_FAMILY MATCHES "^(ferrari|chiappa)$")
    message(FATAL_ERROR "RM_ANDROID_DEVICE_FAMILY must be ferrari or chiappa")
endif()
if(RM_ANDROID_DEVICE_FAMILY STREQUAL "chiappa")
    set(RM_ANDROID_CHARGER_NAME "max77818-charger")
    set(RM_ANDROID_PANEL_I2C_DEVICE "0-0048")
    # The Move's CPU/staging display path can publish its black screen-off
    # target before the host paints standby. Keep a panel-authoritative shadow
    # only on that target; Ferrari's proven live-buffer standby path remains
    # byte-for-byte unchanged and pays no extra memory/copy cost.
    set(RM_ANDROID_FREEZE_STANDBY_BASE 1)
else()
    set(RM_ANDROID_CHARGER_NAME "max77963-charger")
    set(RM_ANDROID_PANEL_I2C_DEVICE "1-0048")
    set(RM_ANDROID_FREEZE_STANDBY_BASE 0)
endif()
set(RM_ANDROID_CHARGER_MODE_PATH
    "/sys/class/power_supply/${RM_ANDROID_CHARGER_NAME}/charger_mode")
set(RM_ANDROID_USB_ONLINE_PATH
    "/sys/class/power_supply/${RM_ANDROID_CHARGER_NAME}/online")
set(RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH
    "/sys/bus/i2c/devices/${RM_ANDROID_PANEL_I2C_DEVICE}/vpdd_timeout_ms")
target_compile_definitions(rm_android_core PUBLIC
    RM_ANDROID_DISPLAY_WIDTH=${RM_ANDROID_DISPLAY_WIDTH}
    RM_ANDROID_DISPLAY_HEIGHT=${RM_ANDROID_DISPLAY_HEIGHT}
    RM_ANDROID_DISPLAY_DPI=${RM_ANDROID_DISPLAY_DPI}
    RM_ANDROID_PANEL_BUFFER_WIDTH=${RM_ANDROID_PANEL_BUFFER_WIDTH}
    RM_ANDROID_DEFAULT_SCAN_LANES=${RM_ANDROID_DEFAULT_SCAN_LANES}
    RM_ANDROID_FREEZE_STANDBY_BASE=${RM_ANDROID_FREEZE_STANDBY_BASE}
)
target_compile_options(rm_android_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm_android_core PUBLIC pthread)

add_library(rm_frame_client SHARED src/frame_client_c.cpp)
target_include_directories(rm_frame_client PUBLIC include)
target_compile_options(rm_frame_client PRIVATE -Wall -Wextra -Wpedantic -Werror)
# The public frame headers include target geometry constants. Propagate the
# selected target definitions to small client tools as well as the library.
target_link_libraries(rm_frame_client PUBLIC rm_android_core)
set_target_properties(rm_frame_client PROPERTIES OUTPUT_NAME rmframeclient)

add_executable(rm-android-displayd
    src/display_backend.cpp
    src/displayd.cpp
    src/splash_image.cpp
)
target_compile_options(rm-android-displayd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-android-displayd PRIVATE rm_android_core dl JPEG::JPEG)

add_executable(rm-frame-demo src/frame_demo.cpp)
target_compile_options(rm-frame-demo PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-frame-demo PRIVATE rm_frame_client)

add_executable(rm-androidd src/androidd.cpp)
target_compile_options(rm-androidd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-androidd PRIVATE rm_android_core)

add_executable(rm-android-startup-gate src/startup_gate.cpp)
target_compile_options(rm-android-startup-gate PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_executable(rm-android-home-unlock src/home_unlock.cpp)
target_include_directories(rm-android-home-unlock PRIVATE include)
target_compile_options(rm-android-home-unlock PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_executable(rm-inkd src/inkd.cpp)
target_compile_options(rm-inkd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-inkd PRIVATE rm_android_core)

add_executable(rm-android-btd src/btd.cpp)
target_include_directories(rm-android-btd PRIVATE include)
target_compile_options(rm-android-btd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-android-btd PRIVATE rm_android_core pthread)

add_executable(rm-android-powerd src/powerd.cpp)
target_compile_options(rm-android-powerd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-android-powerd PRIVATE rm_android_core)

add_executable(rm-android-sessiond src/sessiond.cpp)
target_compile_options(rm-android-sessiond PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-android-sessiond PRIVATE rm_android_core)

add_executable(rm-android-sleepd src/sleepd.cpp)
target_compile_options(rm-android-sleepd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_compile_definitions(rm-android-sleepd PRIVATE
    RM_ANDROID_CHARGER_MODE_PATH="${RM_ANDROID_CHARGER_MODE_PATH}"
    RM_ANDROID_USB_ONLINE_PATH="${RM_ANDROID_USB_ONLINE_PATH}"
    RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH="${RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH}"
    RM_ANDROID_PANEL_WAKEUP_NAME="${RM_ANDROID_PANEL_I2C_DEVICE}"
)
target_link_libraries(rm-android-sleepd PRIVATE rm_android_core)

add_executable(rm-android-usbd src/usbd.cpp)
target_compile_options(rm-android-usbd PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_compile_definitions(rm-android-usbd PRIVATE
    RM_ANDROID_USB_ONLINE_PATH="${RM_ANDROID_USB_ONLINE_PATH}"
)
target_link_libraries(rm-android-usbd PRIVATE rm_android_core)

add_executable(rm-session-splash src/session_splash.cpp src/splash_image.cpp)
target_include_directories(rm-session-splash PRIVATE include)
target_compile_options(rm-session-splash PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(rm-session-splash PRIVATE dl JPEG::JPEG)

add_executable(rm-slotctl tools/rm_slotctl.c)
target_compile_options(rm-slotctl PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_compile_definitions(rm-slotctl PRIVATE
    RM_ANDROID_DEVICE_FAMILY="${RM_ANDROID_DEVICE_FAMILY}"
)

add_executable(rm-sync-fence-test tools/rm_sync_fence_test.c)
target_include_directories(rm-sync-fence-test PRIVATE
    ../android/vendor/remarkable/ferrari/framebridge/include
)
target_compile_options(rm-sync-fence-test PRIVATE -Wall -Wextra -Wpedantic -Werror)

install(TARGETS rm-android-displayd rm-androidd rm-android-startup-gate rm-android-home-unlock rm-inkd rm-frame-demo rm-android-powerd rm-android-sessiond rm-android-sleepd rm-android-usbd rm-session-splash rm-android-btd rm-slotctl rm-sync-fence-test rm_frame_client
    RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../assets/splashes/remarkable-android-switching.jpg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/remarkable-android
        RENAME session-switching.jpg)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../assets/splashes/remarkable-android-boot.jpg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/remarkable-android
        RENAME android-starting.jpg)

if(RM_ANDROID_BUILD_TESTS)
    enable_testing()
    # Smoke clients run as the developer/CI account, not Android's system UID.
    # Keep this identity override in a separate, never-installed executable;
    # the production display broker retains its fixed UID-1000 policy.
    add_executable(rm-displayd-test
        src/display_backend.cpp src/displayd.cpp src/splash_image.cpp)
    target_compile_definitions(rm-displayd-test PRIVATE RM_DISPLAYD_HOST_TEST=1)
    target_compile_options(rm-displayd-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-displayd-test PRIVATE rm_android_core dl JPEG::JPEG)
    add_executable(rm-guest-session-notice-tests tests/guest_session_notice_tests.cpp)
    target_include_directories(rm-guest-session-notice-tests PRIVATE include)
    target_compile_options(rm-guest-session-notice-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-guest-session-notice-tests COMMAND rm-guest-session-notice-tests)
    add_test(NAME rm-navigation-guide-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/navigation_guide_test.sh)
    add_executable(rm-home-unlock-tests tests/home_unlock_tests.cpp)
    target_include_directories(rm-home-unlock-tests PRIVATE include)
    target_compile_options(rm-home-unlock-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-home-unlock-tests COMMAND rm-home-unlock-tests)
    add_executable(rm-core-tests tests/core_tests.cpp)
    target_compile_options(rm-core-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-core-tests PRIVATE rm_android_core)
    add_test(NAME rm-core-tests COMMAND rm-core-tests)

    add_executable(rm-frame-integration-tests tests/frame_integration_tests.cpp)
    target_compile_options(rm-frame-integration-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-frame-integration-tests PRIVATE rm_android_core)
    add_test(NAME rm-frame-integration-tests COMMAND rm-frame-integration-tests)

    add_executable(rm-panel-queue-tests
        tests/panel_queue_tests.cpp
        src/display_backend.cpp
    )
    target_compile_options(rm-panel-queue-tests PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-panel-queue-tests PRIVATE rm_android_core dl JPEG::JPEG)
    add_test(NAME rm-panel-queue-tests COMMAND rm-panel-queue-tests)

    add_library(rm-startup-fake-quill SHARED tests/startup_fake_quill.cpp)
    target_link_libraries(rm-startup-fake-quill PRIVATE rm_android_core)
    target_compile_options(rm-startup-fake-quill PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-startup-release-tests
             COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/startup_release_test.py
                     $<TARGET_FILE:rm-displayd-test> $<TARGET_FILE:rm-startup-fake-quill>
                     ${CMAKE_CURRENT_SOURCE_DIR}/../assets/splashes/remarkable-android-boot.jpg
                     ${RM_ANDROID_DISPLAY_WIDTH} ${RM_ANDROID_DISPLAY_HEIGHT})
    set_tests_properties(rm-startup-release-tests PROPERTIES TIMEOUT 60)
    add_test(NAME rm-displayd-panel-failure-tests
             COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/displayd_panel_failure_test.py
                     $<TARGET_FILE:rm-displayd-test> $<TARGET_FILE:rm-startup-fake-quill>
                     ${RM_ANDROID_DISPLAY_WIDTH} ${RM_ANDROID_DISPLAY_HEIGHT})
    set_tests_properties(rm-displayd-panel-failure-tests PROPERTIES TIMEOUT 45)

    add_executable(rm-launch-frame-test
        tests/launch_frame_client.cpp
        ../android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c
    )
    target_include_directories(rm-launch-frame-test PRIVATE
        include
        ../android/vendor/remarkable/ferrari/framebridge/include
    )
    target_compile_options(rm-launch-frame-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-launch-frame-test PRIVATE rm_android_core)

    add_executable(rm-color-scroll-frame-test
        tests/color_scroll_frame_client.cpp
        ../android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c
    )
    target_include_directories(rm-color-scroll-frame-test PRIVATE
        include
        ../android/vendor/remarkable/ferrari/framebridge/include
    )
    target_compile_options(rm-color-scroll-frame-test PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-color-scroll-frame-test PRIVATE rm_android_core)

    add_executable(rm-btd-integration-tests tests/btd_integration_tests.cpp)
    target_compile_options(rm-btd-integration-tests PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-btd-integration-tests
             COMMAND rm-btd-integration-tests $<TARGET_FILE:rm-android-btd>)

    add_executable(rm-bluetooth-recovery-tests tests/bluetooth_recovery_tests.cpp)
    target_include_directories(rm-bluetooth-recovery-tests PRIVATE include)
    target_compile_options(rm-bluetooth-recovery-tests PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-bluetooth-recovery-tests COMMAND rm-bluetooth-recovery-tests)

    add_executable(rm-bt-vendor-ferrari-tests tests/bt_vendor_ferrari_tests.c)
    target_include_directories(rm-bt-vendor-ferrari-tests PRIVATE
        tests/include
        ../android/vendor/remarkable/ferrari/bluetooth/include
    )
    target_compile_definitions(rm-bt-vendor-ferrari-tests PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(rm-bt-vendor-ferrari-tests PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-bt-vendor-ferrari-tests COMMAND rm-bt-vendor-ferrari-tests)
    set_tests_properties(rm-bt-vendor-ferrari-tests PROPERTIES RUN_SERIAL TRUE)

    add_executable(rm-android-frame-client-tests
        tests/android_frame_client_tests.cpp
        ../android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c
    )
    target_include_directories(rm-android-frame-client-tests PRIVATE
        ../android/vendor/remarkable/ferrari/framebridge/include
    )
    target_compile_options(rm-android-frame-client-tests PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(rm-android-frame-client-tests PRIVATE rm_android_core)
    add_test(NAME rm-android-frame-client-tests COMMAND rm-android-frame-client-tests)

    # Injected exporter: drives every DMA-BUF START/END, deadline, quarantine
    # and recovery path without needing the device's GPU.
    add_executable(rm-direct-sync-tests
        tests/direct_sync_tests.cpp
        ../android/vendor/remarkable/ferrari/framebridge/rm_frame_client.c
    )
    target_include_directories(rm-direct-sync-tests PRIVATE
        ../android/vendor/remarkable/ferrari/framebridge/include
    )
    target_compile_options(rm-direct-sync-tests PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(rm-direct-sync-tests PRIVATE rm_android_core)
    add_test(NAME rm-direct-sync-tests COMMAND rm-direct-sync-tests)
    set_tests_properties(rm-direct-sync-tests PROPERTIES RUN_SERIAL TRUE)

    # Retained-bar and settled-overlay eligibility. These rules decide whether
    # Android may skip client composition without putting motion on the slower
    # host compositor path. Exercised without a composer.
    add_executable(rm-retain-policy-tests tests/retain_policy_tests.cpp)
    target_include_directories(rm-retain-policy-tests PRIVATE
        ../android/vendor/remarkable/ferrari/hwcomposer/include
    )
    target_compile_options(rm-retain-policy-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-retain-policy-tests COMMAND rm-retain-policy-tests)

    add_executable(rm-sessiond-tests tests/sessiond_tests.cpp)
    target_compile_options(rm-sessiond-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-sessiond-tests PRIVATE rm_android_core)
    add_test(NAME rm-sessiond-tests COMMAND rm-sessiond-tests)

    add_test(NAME rm-sleepd-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/sleepd_smoke_test.sh
                     $<TARGET_FILE:rm-android-sleepd>)

    add_test(NAME rm-usbd-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/usbd_smoke_test.sh
                     $<TARGET_FILE:rm-android-usbd>)

    add_test(NAME rm-gpu-prepare-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu_prepare_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/gpu-prepare)

    add_test(NAME rm-oci-device-policy-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/oci_device_policy_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/oci-device-policy
                     ${CMAKE_CURRENT_SOURCE_DIR}/../runtime/oci/config.json)

    add_test(NAME rm-deploy-target-guard-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/deploy_target_guard_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/resolve-device-target.sh)

    add_test(NAME rm-wifi-handoff-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/wifi_handoff_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/wifi-handoff)

    add_test(NAME rm-android-idle-policy-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/android_idle_policy_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/android-idle-policy)

    # The app-retention race is a small pure-Java state machine shared with the
    # Android APK. Compile that exact production source on the host so rapid
    # task transitions and failed-launch expiry stay covered without a device.
    add_test(NAME rm-eink-center-retention-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/eink_center_retention_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/..)

    add_test(NAME rm-bluetooth-recover-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/bluetooth_recover_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/bluetooth-recover)

    add_test(NAME rm-bluetooth-quiesce-smoke-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/bluetooth_quiesce_smoke_test.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/../packaging/rootfs/usr/lib/remarkable-android/bluetooth-quiesce)

    add_library(rm-session-splash-fake-quill SHARED tests/session_splash_fake_quill.cpp)
    target_include_directories(rm-session-splash-fake-quill PRIVATE include)
    target_compile_options(rm-session-splash-fake-quill PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME rm-session-splash-tests
             COMMAND rm-session-splash
                     --quill-library $<TARGET_FILE:rm-session-splash-fake-quill>
                     --image ${CMAKE_CURRENT_SOURCE_DIR}/../assets/splashes/remarkable-android-switching.jpg)

    add_executable(rm-splash-image-tests
                   tests/splash_image_tests.cpp src/splash_image.cpp)
    target_include_directories(rm-splash-image-tests PRIVATE include)
    target_compile_options(rm-splash-image-tests PRIVATE
                           -Wall -Wextra -Wpedantic -Werror)
    target_link_libraries(rm-splash-image-tests PRIVATE JPEG::JPEG)
    add_test(NAME rm-splash-image-tests
             COMMAND rm-splash-image-tests
                     ${CMAKE_CURRENT_SOURCE_DIR}/../assets/splashes/remarkable-android-boot.jpg)

    add_test(NAME rm-slotctl-tests
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/slotctl_test.sh
                     $<TARGET_FILE:rm-slotctl> ${RM_ANDROID_DEVICE_FAMILY})
    if(RM_ANDROID_DISPLAY_WIDTH STREQUAL "1620" AND
       RM_ANDROID_DISPLAY_HEIGHT STREQUAL "2160")
        add_test(NAME rm-displayd-smoke-tests
                 COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/displayd_smoke_test.sh
                         $<TARGET_FILE:rm-displayd-test>
                         $<TARGET_FILE:rm-frame-demo>
                         $<TARGET_FILE:rm-launch-frame-test>
                         $<TARGET_FILE:rm-color-scroll-frame-test>)
    else()
        # The exhaustive Ferrari smoke fixture models recorded 1620x2160 app
        # traffic. For another geometry, validate the real target protocol,
        # allocation, update, and PPM output without replaying Ferrari pixels.
        add_test(NAME rm-displayd-target-geometry-smoke-tests
                 COMMAND bash
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/displayd_target_geometry_smoke_test.sh
                         $<TARGET_FILE:rm-displayd-test>
                         $<TARGET_FILE:rm-frame-demo>
                         ${RM_ANDROID_DISPLAY_WIDTH}
                         ${RM_ANDROID_DISPLAY_HEIGHT})
    endif()
endif()
