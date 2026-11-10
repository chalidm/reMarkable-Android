#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
tool="$workspace_root/tools/rm_recover"
output=''
confirmation=''
expected_hash=2e835990e57737b2c780be7660608cf1eed22a9d87a0014656a2ef0a20b14662

usage() {
    echo "usage: $0 --output ATTESTATION.json --confirm detect-only:$RM_DEVICE_FAMILY" >&2
    exit 2
}

while (( $# )); do
    case "$1" in
        --output) output="${2:-}"; shift 2 ;;
        --confirm) confirmation="${2:-}"; shift 2 ;;
        *) usage ;;
    esac
done

[[ -n "$output" && "$confirmation" == "detect-only:$RM_DEVICE_FAMILY" ]] || usage
[[ ! -e "$output" ]] || { echo "Refusing to replace existing attestation: $output" >&2; exit 1; }
for command in date sha256sum sudo timeout; do
    command -v "$command" >/dev/null 2>&1 || { echo "Missing recovery-check command: $command" >&2; exit 1; }
done
[[ -x "$tool" ]] || { echo "Missing recovery tool: $tool" >&2; exit 1; }
actual_hash="$(sha256sum "$tool" | cut -d' ' -f1)"
[[ "$actual_hash" == "$expected_hash" ]] || { echo 'Recovery tool hash mismatch' >&2; exit 1; }

temporary="$(mktemp)"
trap 'rm -f "$temporary"' EXIT
echo 'DETECT-ONLY: this invokes rm_recover discover-device; it does not run restore or reset.'
if ! timeout 90 sudo "$tool" discover-device >"$temporary" 2>&1; then
    cat "$temporary" >&2
    echo 'Recovery-mode detection failed; do not schedule an Android boot.' >&2
    exit 1
fi
match_count="$(grep -Fc 'Detected a device in recovery mode, status: OK' "$temporary" || true)"
[[ "$match_count" == 1 ]] || {
    cat "$temporary" >&2
    echo 'Recovery utility did not confirm exactly one recovery-mode device.' >&2
    exit 1
}

mkdir -p "$(dirname "$output")"
umask 077
captured_at="$(date +%s)"
{
    printf '{\n'
    printf '  "schema": 1,\n'
    printf '  "device_family": "%s",\n' "$RM_DEVICE_FAMILY"
    printf '  "check": "rm_recover-discover-device",\n'
    printf '  "result": "detected-recovery-mode",\n'
    printf '  "recovery_tool_sha256": "%s",\n' "$actual_hash"
    printf '  "captured_at": %s\n' "$captured_at"
    printf '}\n'
} > "$output"
echo "Recovery-mode detection attested at $output; no restore or reset command was run."
