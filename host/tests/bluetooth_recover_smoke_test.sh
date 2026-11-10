#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="${1:?usage: bluetooth_recover_smoke_test.sh HELPER}"
test_root="$(mktemp -d /tmp/rm-bt-recover-test.XXXXXX)"
trap 'rm -rf "$test_root"' EXIT

fake_sys="$test_root/sys"
fake_bin="$test_root/bin"
command_log="$test_root/commands.log"
owner_file="$test_root/owner"
mkdir -p \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx" \
    "$fake_sys/bus/platform/devices/30b50000.mmc" \
    "$fake_sys/bus/sdio/devices/mmc1:0001:1" \
    "$fake_sys/class/ieee80211/mwiphy0" \
    "$fake_sys/class/net/wlan0" \
    "$fake_sys/class/regulator/regulator.27" \
    "$fake_sys/class/bluetooth/hci0" \
    "$fake_bin"
touch "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind" \
      "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/unbind" \
      "$owner_file"
ln -s "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx" \
    "$fake_sys/bus/platform/devices/30b50000.mmc/driver"
ln -s "$fake_sys/class/ieee80211/mwiphy0" \
    "$fake_sys/class/net/wlan0/phy80211"
printf '%s\n' WIFI_3V3 > "$fake_sys/class/regulator/regulator.27/name"
printf '%s\n' disabled > "$fake_sys/class/regulator/regulator.27/state"

cat > "$fake_bin/modprobe" <<'EOF'
#!/bin/sh
printf 'modprobe %s\n' "$*" >> "$RM_BT_TEST_COMMAND_LOG"
EOF
cat > "$fake_bin/systemctl" <<'EOF'
#!/bin/sh
printf 'systemctl %s\n' "$*" >> "$RM_BT_TEST_COMMAND_LOG"
EOF
cat > "$fake_bin/sleep" <<'EOF'
#!/bin/sh
printf 'sleep %s\n' "$*" >> "$RM_BT_TEST_COMMAND_LOG"
EOF
chmod 0755 "$fake_bin/modprobe" "$fake_bin/systemctl" "$fake_bin/sleep"

RM_BT_TEST_COMMAND_LOG="$command_log" \
RM_BT_RECOVERY_SYSFS_ROOT="$fake_sys" \
RM_BT_RECOVERY_OWNER_FILE="$owner_file" \
RM_BT_RECOVERY_MODPROBE="$fake_bin/modprobe" \
RM_BT_RECOVERY_SYSTEMCTL="$fake_bin/systemctl" \
RM_BT_RECOVERY_SLEEP="$fake_bin/sleep" \
    "$helper" > "$test_root/output"

grep -Fxq 'modprobe -r btnxpuart' "$command_log"
grep -Fxq 'modprobe btnxpuart' "$command_log"
grep -Fxq 'sleep 1' "$command_log"
grep -Fxq 'systemctl try-restart rm-android-wifi-handoff.service' "$command_log"
grep -Fxq '30b50000.mmc' \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/unbind"
grep -Fxq '30b50000.mmc' \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind"
grep -Fq 'combo radio power cycle completed' "$test_root/output"

# A supply that stays enabled must abort, rebind SDIO, and restore btnxpuart.
printf '%s\n' enabled > "$fake_sys/class/regulator/regulator.27/state"
: > "$command_log"
: > "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind"
if RM_BT_TEST_COMMAND_LOG="$command_log" \
   RM_BT_RECOVERY_SYSFS_ROOT="$fake_sys" \
   RM_BT_RECOVERY_OWNER_FILE="$owner_file" \
   RM_BT_RECOVERY_MODPROBE="$fake_bin/modprobe" \
   RM_BT_RECOVERY_SYSTEMCTL="$fake_bin/systemctl" \
   RM_BT_RECOVERY_SLEEP="$fake_bin/sleep" \
       "$helper" >/dev/null 2>&1; then
    echo 'recovery accepted a radio supply that never turned off' >&2
    exit 1
fi
grep -Fxq 'modprobe -r btnxpuart' "$command_log"
grep -Fxq 'modprobe btnxpuart' "$command_log"
grep -Fxq '30b50000.mmc' \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind"

# The raw SDIO function is not a WLAN-readiness signal. Even with the wiphy
# registered, recovery must not re-kick the namespace handoff until wlan0 is
# attached to that wiphy; otherwise cfg80211 moves a bare phy and strands the
# later netdev on the host.
printf '%s\n' disabled > "$fake_sys/class/regulator/regulator.27/state"
rm -f "$fake_sys/class/net/wlan0/phy80211"
: > "$command_log"
if RM_BT_TEST_COMMAND_LOG="$command_log" \
   RM_BT_RECOVERY_SYSFS_ROOT="$fake_sys" \
   RM_BT_RECOVERY_OWNER_FILE="$owner_file" \
   RM_BT_RECOVERY_MODPROBE="$fake_bin/modprobe" \
   RM_BT_RECOVERY_SYSTEMCTL="$fake_bin/systemctl" \
   RM_BT_RECOVERY_SLEEP="$fake_bin/sleep" \
       "$helper" >"$test_root/incomplete-wifi.out" 2>&1; then
    echo 'recovery accepted a wiphy without its wlan0 interface' >&2
    exit 1
fi
grep -Fq 'Wi-Fi phy returned without its wlan0 interface' \
    "$test_root/incomplete-wifi.out"
if grep -Fq 'systemctl try-restart rm-android-wifi-handoff.service' "$command_log"; then
    echo 'recovery kicked Wi-Fi handoff before wlan0 was attached' >&2
    exit 1
fi
ln -s "$fake_sys/class/ieee80211/mwiphy0" \
    "$fake_sys/class/net/wlan0/phy80211"

# Chiappa uses the same combo-radio recovery sequence through its second SDIO
# host. Prove that the device-family selector changes both platform identifiers
# instead of silently cycling Ferrari's host.
mkdir -p \
    "$fake_sys/bus/platform/devices/428b0000.mmc" \
    "$fake_sys/bus/sdio/devices/mmc2:0001:1"
ln -s "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx" \
    "$fake_sys/bus/platform/devices/428b0000.mmc/driver"
: > "$command_log"
: > "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind"
: > "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/unbind"
RM_DEVICE_FAMILY=chiappa \
RM_BT_TEST_COMMAND_LOG="$command_log" \
RM_BT_RECOVERY_SYSFS_ROOT="$fake_sys" \
RM_BT_RECOVERY_OWNER_FILE="$owner_file" \
RM_BT_RECOVERY_MODPROBE="$fake_bin/modprobe" \
RM_BT_RECOVERY_SYSTEMCTL="$fake_bin/systemctl" \
RM_BT_RECOVERY_SLEEP="$fake_bin/sleep" \
    "$helper" > "$test_root/chiappa-output"
grep -Fxq '428b0000.mmc' \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/unbind"
grep -Fxq '428b0000.mmc' \
    "$fake_sys/bus/platform/drivers/sdhci-esdhc-imx/bind"
grep -Fq 'combo radio power cycle completed' "$test_root/chiappa-output"

# Never cycle the radio outside the Android ownership lifetime.
rm -f "$owner_file"
if RM_BT_TEST_COMMAND_LOG="$command_log" \
   RM_BT_RECOVERY_SYSFS_ROOT="$fake_sys" \
   RM_BT_RECOVERY_OWNER_FILE="$owner_file" \
   RM_BT_RECOVERY_MODPROBE="$fake_bin/modprobe" \
   RM_BT_RECOVERY_SYSTEMCTL="$fake_bin/systemctl" \
   RM_BT_RECOVERY_SLEEP="$fake_bin/sleep" \
       "$helper" >/dev/null 2>&1; then
    echo 'recovery ran without Android radio ownership' >&2
    exit 1
fi
