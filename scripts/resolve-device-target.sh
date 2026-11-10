#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Resolve an attached reMarkable target from kernel-owned compatibility data,
# then cross-check the optional installed-payload family.
set -eu

if [ "$#" -ne 2 ]; then
    echo 'usage: resolve-device-target.sh INSTALLED_FAMILY DEVICE_COMPATIBLE' >&2
    exit 2
fi

installed_family="$1"
device_compatible="$2"
case "$device_compatible" in
    *imx93*) detected_target=chiappa ;;
    *imx8mm*) detected_target=ferrari ;;
    *)
        echo "unsupported connected tablet compatibility: $device_compatible" >&2
        exit 1
        ;;
esac

case "$installed_family" in
    ''|"$detected_target") ;;
    *)
        echo "connected tablet identity is inconsistent: device tree is $detected_target but installed payload says $installed_family" >&2
        exit 1
        ;;
esac

printf '%s\n' "$detected_target"
