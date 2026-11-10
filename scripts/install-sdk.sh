#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
installer="$workspace_root/$RM_TARGET_SDK_INSTALLER"
destination="$workspace_root/$RM_TARGET_SDK_DIR"

if [[ ! -f "$installer" ]]; then
    echo "Missing official $RM_DEVICE_MARKETING_NAME SDK installer: $installer" >&2
    exit 1
fi
[[ "$(sha256sum "$installer" | cut -d' ' -f1)" == "$RM_TARGET_SDK_SHA256" ]] || {
    echo "$RM_DEVICE_MARKETING_NAME SDK installer checksum mismatch" >&2
    exit 1
}
if compgen -G "$destination/environment-setup-*" >/dev/null; then
    echo "$RM_DEVICE_MARKETING_NAME SDK already installed at $destination"
    exit 0
fi
mkdir -p "$destination"
bash "$installer" -y -d "$destination"
environment_file="$(find "$destination" -maxdepth 1 -type f -name 'environment-setup-*' -print -quit)"
if [[ -z "$environment_file" ]]; then
    echo "SDK installation completed without an environment setup file" >&2
    exit 1
fi
echo "Installed $RM_DEVICE_MARKETING_NAME SDK; source $environment_file for cross compilation."
