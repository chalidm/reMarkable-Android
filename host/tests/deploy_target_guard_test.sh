#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

resolver="${1:?resolver path is required}"

[[ "$("$resolver" chiappa 'reMarkable,Chiappa fsl,imx93')" == chiappa ]]
[[ "$("$resolver" '' 'reMarkable,Ferrari fsl,imx8mm')" == ferrari ]]

if "$resolver" ferrari 'reMarkable,Chiappa fsl,imx93' >/dev/null 2>&1; then
    echo 'resolver accepted a Ferrari payload identity on Move hardware' >&2
    exit 1
fi
if "$resolver" chiappa 'vendor,unknown' >/dev/null 2>&1; then
    echo 'resolver accepted unsupported hardware' >&2
    exit 1
fi

echo 'deploy target guard tests passed'
