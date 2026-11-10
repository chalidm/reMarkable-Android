#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mapfile -d '' candidates < <(find "$workspace_root/scripts" "$workspace_root/packaging" \
    "$workspace_root/deployment/device-tests" "$workspace_root/diag" -type f \
    \( -name '*.sh' -o -perm -u+x \) -print0 2>/dev/null | sort -z)

shell_scripts=()
for script in "${candidates[@]}"; do
    first_line="$(head -n 1 "$script")"
    case "$first_line" in
        *bash|*'/sh') bash -n "$script"; shell_scripts+=("$script") ;;
    esac
done

if command -v shellcheck >/dev/null 2>&1 && (( ${#shell_scripts[@]} )); then
    shellcheck -x "${shell_scripts[@]}"
else
    echo "shellcheck not installed; bash syntax checks completed" >&2
fi

python3 -m json.tool "$workspace_root/runtime/oci/config.json" >/dev/null
python3 -m json.tool "$workspace_root/manifests/sources.lock.json" >/dev/null
echo "Shell and JSON checks passed"
