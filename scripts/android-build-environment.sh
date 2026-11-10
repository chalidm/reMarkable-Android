#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Source after config/target.env, before entering the AOSP build environment.

# Generated protobuf/AIDL diagnostics embed OUT_DIR in release binaries.
# Keep it relative to the AOSP root, where both build entry points run m.
if [[ ! "$RM_ANDROID_OUT_DIR" =~ ^[A-Za-z0-9_-]+(/[A-Za-z0-9_.-]+)*$ ||
      "/$RM_ANDROID_OUT_DIR/" == *"/../"* ||
      "/$RM_ANDROID_OUT_DIR/" == *"/./"* ]]; then
    echo 'Android output directory must be a safe, non-traversing relative path.' >&2
    exit 1
fi
export OUT_DIR="$RM_ANDROID_OUT_DIR"
export BUILD_USERNAME="${BUILD_USERNAME:-remarkable-android}"
export BUILD_HOSTNAME="${BUILD_HOSTNAME:-public-build}"
