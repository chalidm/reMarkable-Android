#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The SDK CC includes its verified target/sysroot flags; preserve them.
set -eu
exec ${RM_SUPPORT_RUST_CC:?SDK compiler must be specified} "$@"
