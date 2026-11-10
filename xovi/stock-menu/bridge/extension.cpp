// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "AndroidSessionBridge.hpp"

#include <QQmlEngine>

#include <cstdio>
#include <dlfcn.h>

extern "C" void _xovi_construct() {
    qmlRegisterType<AndroidSessionBridge>(
        "io.github.chalidm.RemarkableAndroid", 1, 0, "AndroidSessionBridge");
}

extern "C" char _xovi_shouldLoad() {
    // XOVI may be inherited by child processes. Register the QML type only in
    // a Qt GUI process, following XOVI's own extension-loading convention.
    if (dlsym(RTLD_DEFAULT, "_Z21qRegisterResourceDataiPKhS0_S0_") == nullptr) {
        std::fprintf(stderr,
                     "[rm-android-session-bridge]: not a Qt GUI process; skipped\n");
        return 0;
    }
    return 1;
}
