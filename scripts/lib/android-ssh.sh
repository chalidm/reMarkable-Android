#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
# Sourced by attended deployment tools. Never accept a changed tablet key.
# shellcheck disable=SC2034
host="${RM_ANDROID_HOST:-root@10.11.99.1}"
rm_android_validate_host() {
    [[ "$1" =~ ^[A-Za-z0-9_][A-Za-z0-9_.:@%+-]*$ ]] || {
        echo 'SSH host contains unsupported characters or starts with an option.' >&2
        return 2
    }
}
rm_android_validate_host "$host" || return 2
ssh_strict_host_key_checking="${RM_ANDROID_SSH_STRICT_HOST_KEY_CHECKING:-yes}"
case "$ssh_strict_host_key_checking" in
    yes|accept-new) ;;
    *) echo 'Deployment requires SSH host-key verification; supply the trusted device known-hosts file.' >&2
       return 2 ;;
esac
ssh_options=(-o "StrictHostKeyChecking=$ssh_strict_host_key_checking" -o ConnectTimeout=8)
if [[ -n "${RM_ANDROID_SSH_CONFIG:-}" ]]; then
    ssh_options+=(-F "$RM_ANDROID_SSH_CONFIG")
fi
if [[ -n "${RM_ANDROID_SSH_KNOWN_HOSTS:-}" ]]; then
    ssh_options+=(-o "UserKnownHostsFile=$RM_ANDROID_SSH_KNOWN_HOSTS")
fi
if [[ -n "${RM_ANDROID_SSH_CONTROL_PATH:-}" ]]; then
    ssh_options+=(-o "ControlPath=$RM_ANDROID_SSH_CONTROL_PATH")
fi
if [[ -n "${RM_ANDROID_SSH_IDENTITY:-}" ]]; then
    ssh_options+=(-i "$RM_ANDROID_SSH_IDENTITY" -o IdentitiesOnly=yes)
fi
