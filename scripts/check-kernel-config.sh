#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

# Prove the built kernel configuration is the one that was asked for.
#
# `merge_config.sh -m` followed by `olddefconfig` does not guarantee that a
# requested symbol survives: an option whose dependency is unmet is dropped
# without a word. The fragment records two cases where that already happened -
# IP_MULTIPLE_TABLES vanishing unless IP_ADVANCED_ROUTER is set (Android came
# up with addresses and no routes), and MEMCG_V1 defaulting off (runc could not
# create the container cgroup) - so this check exists to turn a silent
# mis-build into a named failure.
#
# The required set is derived from kernel/ferrari-android.fragment rather than
# duplicated here. Adding a symbol to the fragment therefore makes it verified
# automatically, and the two lists cannot drift apart. Only two things are
# listed below by hand: symbols inherited from the base defconfig that this
# project depends on but does not set, and constraints no fragment can express.
#
#   check-kernel-config.sh PATH_TO_CONFIG [PATH_TO_FRAGMENT ...]

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
config="${1:?usage: check-kernel-config.sh PATH_TO_CONFIG [PATH_TO_FRAGMENT ...]}"
shift
if (( $# == 0 )); then
    fragments=("$workspace_root/kernel/ferrari-android.fragment")
else
    fragments=("$@")
fi

[[ -f "$config" ]] || { echo "No such kernel configuration: $config" >&2; exit 1; }
for fragment in "${fragments[@]}"; do
    [[ -f "$fragment" ]] || { echo "No such kernel fragment: $fragment" >&2; exit 1; }
done

# Inherited from ferrari_defconfig rather than requested by the fragment. A
# base-config change that dropped one of these would otherwise go unnoticed.
inherited_yes=(CONFIG_ARM64_4K_PAGES)
inherited_module=(CONFIG_INPUT_UINPUT)
if grep -qF 'CONFIG_DRM_ETNAVIV=m' "${fragments[@]}"; then
    inherited_module+=(CONFIG_DRM_SCHED)
fi

failure=0
report() { echo "$1" >&2; failure=1; }

# Every request the fragment makes, checked in the built configuration.
while IFS= read -r requirement; do
    kind="${requirement%% *}"
    symbol="${requirement#* }"
    case "$kind" in
    set)
        value="${symbol#* }"
        symbol="${symbol%% *}"
        grep -qxF "${symbol}=${value}" "$config" ||
            report "MISSING  ${symbol}=${value} (the fragment asks for it; the build dropped it)"
        ;;
    unset)
        if grep -qE "^${symbol}=(y|m)$" "$config"; then
            report "INVALID  ${symbol} is set, but the fragment requires it off"
        fi
        ;;
    esac
done < <(python3 - "${fragments[@]}" <<'PY'
import re
import sys

for path in sys.argv[1:]:
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        matched = re.match(r"^(CONFIG_[A-Z0-9_]+)=(.+)$", line)
        if matched:
            print(f"set {matched.group(1)} {matched.group(2)}")
            continue
        matched = re.match(r"^#\s*(CONFIG_[A-Z0-9_]+) is not set$", line)
        if matched:
            print(f"unset {matched.group(1)}")
PY
)

for option in "${inherited_yes[@]}"; do
    grep -qxF "${option}=y" "$config" ||
        report "MISSING  ${option}=y (inherited from the base defconfig)"
done
for option in "${inherited_module[@]}"; do
    grep -qxF "${option}=m" "$config" ||
        report "MISSING  ${option}=m (inherited from the base defconfig)"
done

# Constraints a fragment cannot state: a wrong value rather than a missing one.
if grep -qE '^CONFIG_ARM64_(64K|16K)_PAGES=y$' "$config"; then
    report "INVALID  reDroid requires the 4 KiB ARM64 page size"
fi

if (( failure != 0 )); then
    echo >&2
    echo "The built kernel configuration does not match the selected Android fragments." >&2
    echo "On a new kernel version this usually means a symbol was renamed or gained a" >&2
    echo "dependency; check the option's Kconfig before changing the fragment." >&2
    exit 1
fi
printf 'Kernel configuration satisfies'
for fragment in "${fragments[@]}"; do printf ' %s' "$(basename "$fragment")"; done
printf '.\n'
