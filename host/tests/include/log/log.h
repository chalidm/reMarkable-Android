/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Chalid Raqami */
#pragma once

#include <stdio.h>

// Type-check log arguments and keep variables referenced when the Android
// vendor transport is compiled into a host regression test.
#define ALOGE(...)                 \
    do {                           \
        if (0) fprintf(stderr, __VA_ARGS__); \
    } while (0)
#define ALOGI(...) ALOGE(__VA_ARGS__)
