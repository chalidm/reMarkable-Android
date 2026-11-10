# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
TEMPLATE = lib
TARGET = rm-android-session-bridge
CONFIG += shared plugin no_plugin_name_prefix c++17
QT += core gui qml quick

SOURCES += \
    AndroidSessionBridge.cpp \
    extension.cpp \
    rm-android-session-bridge-xovi.cpp

HEADERS += AndroidSessionBridge.hpp

QMAKE_CXXFLAGS += -fPIC
LIBS += -ldl
