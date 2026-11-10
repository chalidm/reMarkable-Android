#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="${1:?usage: bluetooth_quiesce_smoke_test.sh HELPER}"
test_root="$(mktemp -d /tmp/rm-bt-quiesce-test.XXXXXX)"
trap 'rm -rf "$test_root"' EXIT
fake_runc="$test_root/runc"
command_log="$test_root/commands.log"

cat > "$fake_runc" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "$RM_BT_QUIESCE_TEST_LOG"
case "$*" in
    *'[ "$(settings get global bluetooth_on)" = 1 ]'*)
        [ "${RM_BT_QUIESCE_TEST_ENABLED:-0}" = 1 ]
        ;;
    *) exit 0 ;;
esac
EOF
chmod 0755 "$fake_runc"

RM_BT_QUIESCE_TEST_LOG="$command_log" \
RM_BT_QUIESCE_TEST_ENABLED=1 \
RM_BT_QUIESCE_RUNC="$fake_runc" \
    "$helper"
grep -Fq 'svc bluetooth disable' "$command_log"
grep -Fq 'wait-for-state:STATE_OFF' "$command_log"
grep -Fq 'settings put global bluetooth_on 1' "$command_log"

: > "$command_log"
RM_BT_QUIESCE_TEST_LOG="$command_log" \
RM_BT_QUIESCE_TEST_ENABLED=0 \
RM_BT_QUIESCE_RUNC="$fake_runc" \
    "$helper"
if grep -Fq 'svc bluetooth disable' "$command_log"; then
    echo 'quiesce changed a user-disabled adapter' >&2
    exit 1
fi
