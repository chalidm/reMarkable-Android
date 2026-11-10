#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Diagnostic-only line checkpoints; no expanded arguments or environment.
set -ET
declare -A _rm_support_seen=()
_rm_support_second=-1
_rm_support_checkpoint() {
    local line=$1 kind=first
    # Instrumentation checkpoints, not a shell xtrace: never print expanded
    # commands/arguments. Bound repeated loops without suppressing service logs.
    if [[ ${_rm_support_seen[$line]:-0} == 1 ]]; then
        [[ $_rm_support_second != "$SECONDS" ]] || return 0
        kind=sample
    fi
    _rm_support_seen[$line]=1
    _rm_support_second=$SECONDS
    printf '<6>rm_support_runtime: line=%s kind=%s\n' "$line" "$kind" > /dev/kmsg
}
trap '_rm_support_checkpoint "$LINENO"' DEBUG
trap 'r=$?; printf "<3>rm_support_runtime_error: status=%s line=%s\n" "$r" "$LINENO" > /dev/kmsg' ERR
trap 'r=$?; printf "<6>rm_support_runtime_exit: status=%s line=%s\n" "$r" "$LINENO" > /dev/kmsg' EXIT
source /usr/lib/remarkable-android/runtime-prepare "$@"
