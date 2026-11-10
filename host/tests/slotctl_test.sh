#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

slotctl="${1:?path to rm-slotctl is required}"
family="${2:-ferrari}"
case "$family" in
    ferrari) other_family=chiappa ;;
    chiappa) other_family=ferrari ;;
    *) echo "unsupported test family: $family" >&2; exit 2 ;;
esac
test_root="$(mktemp -d)"
trap 'rm -rf "$test_root"' EXIT

extcsd="$test_root/extcsd.bin"
root_state="$test_root/root_part"
dd if=/dev/zero of="$extcsd" bs=512 count=1 status=none
printf '\x08' | dd of="$extcsd" bs=1 seek=179 conv=notrunc status=none
printf 'a\n' > "$root_state"

status="$($slotctl status --extcsd-file "$extcsd" --root-state "$root_state")"
grep -q '^selected_slot=a$' <<< "$status"

if "$slotctl" select --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-current a --target b --execute --confirm wrong >/dev/null 2>&1; then
    echo "slotctl accepted an invalid confirmation" >&2
    exit 1
fi

if RM_SLOTCTL_TEST_READBACK_FAILURE=1 "$slotctl" select --extcsd-file "$extcsd" \
    --root-state "$root_state" --expected-current a --target b --execute \
    --confirm "$family:a->b" >/dev/null 2>&1; then
    echo "slotctl accepted a simulated read-back failure" >&2
    exit 1
fi
status="$($slotctl status --extcsd-file "$extcsd" --root-state "$root_state")"
grep -q '^partition_config=0x08$' <<< "$status"
grep -q '^selected_slot=a$' <<< "$status"

"$slotctl" select --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-current a --target b --execute --confirm "$family:a->b" >/dev/null

status="$($slotctl status --extcsd-file "$extcsd" --root-state "$root_state")"
grep -q '^partition_config=0x10$' <<< "$status"
grep -q '^selected_slot=b$' <<< "$status"

if "$slotctl" select --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-current a --target b --execute --confirm "$family:a->b" >/dev/null 2>&1; then
    echo "slotctl accepted inconsistent running and selected slots" >&2
    exit 1
fi


if "$slotctl" restore-running --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-selected b --execute --confirm wrong >/dev/null 2>&1; then
    echo "slotctl accepted an invalid restore-running confirmation" >&2
    exit 1
fi

if RM_SLOTCTL_TEST_RESTORE_READBACK_FAILURE=1 "$slotctl" restore-running \
    --extcsd-file "$extcsd" --root-state "$root_state" --expected-selected b \
    --execute --confirm "$family:restore-running:b->a" >/dev/null 2>&1; then
    echo "slotctl accepted an unverifiable restore-running operation" >&2
    exit 1
fi
status="$($slotctl status --extcsd-file "$extcsd" --root-state "$root_state")"
grep -q '^partition_config=0x08$' <<< "$status"
grep -q '^selected_slot=a$' <<< "$status"

"$slotctl" select --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-current a --target b --execute --confirm "$family:a->b" >/dev/null
"$slotctl" restore-running --extcsd-file "$extcsd" --root-state "$root_state" \
    --expected-selected b --execute --confirm "$family:restore-running:b->a" >/dev/null
status="$($slotctl status --extcsd-file "$extcsd" --root-state "$root_state")"
grep -q '^partition_config=0x08$' <<< "$status"
grep -q '^selected_slot=a$' <<< "$status"

# A payload from the other target family must fail before it touches EXT_CSD.
if "$slotctl" select --extcsd-file "$extcsd" --root-state "$root_state" \
        --expected-current a --target b --execute \
        --confirm "$other_family:a->b" >/dev/null 2>&1; then
    echo "rm-slotctl accepted the other device family's confirmation" >&2
    exit 1
fi

echo "rm-slotctl fail-closed tests passed"
