#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
target="${1:-ferrari}"
case "$target" in ferrari|chiappa) ;; *) echo 'target must be ferrari or chiappa' >&2; exit 2;; esac
export RM_TARGET="$target"
# shellcheck disable=SC1091
source "$workspace_root/config/target.env"
support_root="$workspace_root/build/stock-$RM_STOCK_BASE_OS/$target/support-kernel"
artifact_root="$support_root/artifacts"
test -f "$support_root/kernel/System.map"
python3 "$workspace_root/scripts/derive-support-module-symbols.py" \
    "$workspace_root/$RM_KERNEL_ARTIFACT_DIR/modules" "$artifact_root" "$RM_ANDROID_KERNEL_RELEASE"
# Build-time public symbol allowlist, never populated from tablet messages.
perl -ne 'if (/ \w __initcall__.*?__\d+_\d+_(.+?)(early|rootfs|[0-7]s?)$/) { print "$1\n" }' \
    "$support_root/kernel/System.map" | LC_ALL=C sort -u - "$artifact_root/module-initcall-symbols.txt" > "$artifact_root/initcall-symbols.txt"
test "$(wc -l < "$artifact_root/initcall-symbols.txt")" -ge 100
export RM_SUPPORT_INITCALL_SYMBOLS="$artifact_root/initcall-symbols.txt"
awk '$2 ~ /^[TtWw]$/ && $3 ~ /^[A-Za-z_][A-Za-z_0-9.]*$/ && length($3)<=128 {print $3}' \
    "$support_root/kernel/System.map" | LC_ALL=C sort -u - "$artifact_root/module-stack-symbols.txt" > "$artifact_root/stack-symbols.txt"
test "$(wc -l < "$artifact_root/stack-symbols.txt")" -ge 1000
export RM_SUPPORT_STACK_SYMBOLS="$artifact_root/stack-symbols.txt"
export CARGO_NET_OFFLINE=true
cargo test --offline --locked --manifest-path "$workspace_root/kernel/support/Cargo.toml"
cargo build --offline --locked --release --manifest-path "$workspace_root/kernel/support/Cargo.toml"
install -m 0755 "$workspace_root/kernel/support/target/release/rm-support-kernel-report" "$artifact_root/rm-support-kernel-report"
# The device-side reader emits only normalized JSON over SSH. Raw block
# records travel through a local pipe on the tablet, never to the uploader.
mapfile -t environments < <(compgen -G "$workspace_root/$RM_TARGET_SDK_DIR/$RM_TARGET_SDK_PATTERN")
test "${#environments[@]}" = 1
# shellcheck disable=SC1090
source "${environments[0]}"
export RM_SUPPORT_RUST_CC="$CC"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER="$workspace_root/scripts/support-rust-linker.sh"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_RUSTFLAGS='-C target-feature=+crt-static -C panic=abort -C strip=symbols'
cargo build --offline --locked --release --target aarch64-unknown-linux-gnu \
    --manifest-path "$workspace_root/kernel/support/Cargo.toml"
install -m 0755 "$workspace_root/kernel/support/target/aarch64-unknown-linux-gnu/release/rm-support-kernel-report" "$artifact_root/rm-support-kernel-report-device"
install -m 0755 "$workspace_root/kernel/support/target/aarch64-unknown-linux-gnu/release/rm-support-startup-observer" "$artifact_root/rm-support-startup-observer"
