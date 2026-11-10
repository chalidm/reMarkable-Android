cmake_minimum_required(VERSION 3.16)

project(remarkable_android_host VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Every native program in the host payload processes input from either Android
# or the installer.  Make the release hardening policy a project property so a
# newly added target cannot silently omit it.  PIE support is checked by CMake
# instead of being assumed, which keeps host-side developer builds portable.
include(CheckPIESupported)
check_pie_supported()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" OR
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -fstack-protector-strong
        -fno-omit-frame-pointer
        -D_FORTIFY_SOURCE=3
    )
    add_link_options(
        -Wl,-z,relro
        -Wl,-z,now
        -Wl,-z,noexecstack
    )
endif()

option(RM_ANDROID_BUILD_TESTS "Build host-side tests" ON)
option(RM_ANDROID_ENABLE_QUILL "Enable the runtime-loaded Quill backend" ON)

include(GNUInstallDirs)
if(RM_ANDROID_BUILD_TESTS)
    enable_testing()
endif()
add_subdirectory(host)
