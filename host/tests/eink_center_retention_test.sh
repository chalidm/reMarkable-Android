#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="${1:?workspace root is required}"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

production="$workspace_root/android/vendor/remarkable/ferrari/einkcenter/src/com/remarkable/eink/center/ForegroundLaunchGrace.java"
test_source="$workspace_root/host/tests/ForegroundLaunchGraceTest.java"

javac -Xlint:all -Werror -d "$scratch" "$production" "$test_source"
java -cp "$scratch" com.remarkable.eink.center.ForegroundLaunchGraceTest
