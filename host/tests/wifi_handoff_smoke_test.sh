#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="${1:?usage: wifi_handoff_smoke_test.sh PATH_TO_WIFI_HANDOFF}"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

sys_ieee="$scratch/sys/class/ieee80211"
sys_net="$scratch/sys/class/net"
sys_module="$scratch/sys/module"
stubs="$scratch/bin"
mkdir -p "$sys_ieee" "$sys_net" "$sys_module" "$stubs"

container_net="$scratch/container-net"
container_phy="$scratch/container-phy"
container_phy_index="$scratch/container-phy-index"
wifi_on_file="$scratch/wifi-on"
iw_log="$scratch/iw.log"
runc_log="$scratch/runc.log"
modprobe_log="$scratch/modprobe.log"
nmcli_log="$scratch/nmcli.log"
owner_file="$scratch/wifi-owner"
generation_file="$scratch/wifi-generation"
split_recovery_file="$scratch/wifi-split-recovery"
touch "$container_net" "$container_phy" "$container_phy_index"
printf '1\n' > "$wifi_on_file"

cat > "$stubs/runc" <<'STUB'
#!/usr/bin/env bash
case "${1:-}:$*" in
    state:*)
        printf '{"ociVersion":"1.0.2","id":"rm-android","pid": 4321,"status":"running"}\n'
        ;;
    exec:*"/system/bin/ls /sys/class/net"*)
        cat "$RM_TEST_CONTAINER_NET" 2>/dev/null || true
        ;;
    exec:*"/system/bin/ls /sys/class/ieee80211"*)
        cat "$RM_TEST_CONTAINER_PHY" 2>/dev/null || true
        ;;
    exec:*"/system/bin/cat /sys/class/ieee80211/mwiphy0/index"*)
        cat "$RM_TEST_CONTAINER_PHY_INDEX" 2>/dev/null || exit 1
        ;;
    exec:*"/system/bin/iw phy mwiphy0 interface add wlan0 type managed"*)
        printf '%s\n' "$*" >> "$RM_TEST_RUNC_LOG"
        if [[ "${RM_TEST_IW_ADD_SUCCESS:-0}" == 1 ]]; then
            grep -qx wlan0 "$RM_TEST_CONTAINER_NET" 2>/dev/null ||
                printf 'wlan0\n' >> "$RM_TEST_CONTAINER_NET"
            exit 0
        fi
        exit 1
        ;;
    exec:*"/system/bin/settings get global wifi_on"*)
        cat "$RM_TEST_WIFI_ON"
        ;;
    exec:*"/system/bin/stop wificond"*|exec:*"/system/bin/start wificond"*|exec:*"/system/bin/svc wifi disable"*|exec:*"/system/bin/svc wifi enable"*|exec:*"/system/bin/ip link set wlan0 up"*)
        printf '%s\n' "$*" >> "$RM_TEST_RUNC_LOG"
        ;;
esac
STUB

cat > "$stubs/iw" <<'STUB'
#!/usr/bin/env bash
if [[ "$*" == "phy mwiphy0 set netns "* ]]; then
    printf '%s\n' "$*" >> "$RM_TEST_IW_LOG"
    [[ "${RM_TEST_IW_FAIL:-0}" != 1 ]] || exit 1
    printf 'mwiphy0\n' > "$RM_TEST_CONTAINER_PHY"
    cat "$RM_TEST_HOST_PHY/index" > "$RM_TEST_CONTAINER_PHY_INDEX"
    printf 'wlan0\n' > "$RM_TEST_CONTAINER_NET"
    rm -rf "$RM_TEST_HOST_PHY" "$RM_TEST_HOST_NET/wlan0"
fi
exit 0
STUB

cat > "$stubs/modprobe" <<'STUB'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$RM_TEST_MODPROBE_LOG"
if [[ "$*" == "-r iw61x_sdw61x" ]]; then
    rm -rf "$RM_TEST_HOST_PHY" "$RM_TEST_HOST_NET/wlan0"
    : > "$RM_TEST_CONTAINER_PHY"
    : > "$RM_TEST_CONTAINER_PHY_INDEX"
    : > "$RM_TEST_CONTAINER_NET"
elif [[ "$*" == "iw61x_sdw61x" ]]; then
    mkdir -p "$RM_TEST_HOST_PHY" "$RM_TEST_HOST_NET/wlan0"
    printf '%s\n' "${RM_TEST_RELOAD_INDEX:-99}" > "$RM_TEST_HOST_PHY/index"
    ln -s "$RM_TEST_HOST_PHY" "$RM_TEST_HOST_NET/wlan0/phy80211"
fi
STUB

cat > "$stubs/systemctl" <<'STUB'
#!/usr/bin/env bash
[[ "$*" == "is-active --quiet NetworkManager.service" ]]
STUB

cat > "$stubs/nmcli" <<'STUB'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$RM_TEST_NMCLI_LOG"
[[ "$*" == "device set wlan0 managed no" ]]
STUB

for command in ip rfkill sleep; do
    printf '#!/usr/bin/env bash\nexit 0\n' > "$stubs/$command"
done
chmod 0755 "$stubs"/*

reset_radio() {
    rm -rf "$sys_ieee/mwiphy0" "$sys_net/wlan0"
    : > "$container_net"
    : > "$container_phy"
    : > "$container_phy_index"
}

host_ready() {
    local index="$1"
    reset_radio
    mkdir -p "$sys_ieee/mwiphy0" "$sys_net/wlan0"
    printf '%s\n' "$index" > "$sys_ieee/mwiphy0/index"
    ln -s "$sys_ieee/mwiphy0" "$sys_net/wlan0/phy80211"
}

guest_ready() {
    local index="$1"
    reset_radio
    printf 'mwiphy0\n' > "$container_phy"
    printf 'wlan0\n' > "$container_net"
    printf '%s\n' "$index" > "$container_phy_index"
}

run_helper() {
    : > "$iw_log"
    : > "$runc_log"
    : > "$modprobe_log"
    : > "$nmcli_log"
    env PATH="$stubs:$PATH" \
        RM_WIFI_SYS_IEEE80211="$sys_ieee" \
        RM_WIFI_SYS_NET="$sys_net" \
        RM_WIFI_SYS_MODULE="$sys_module" \
        RM_WIFI_ATTEMPTS=3 \
        RM_WIFI_OWNER_FILE="$owner_file" \
        RM_WIFI_GENERATION_FILE="$generation_file" \
        RM_WIFI_SPLIT_RECOVERY_FILE="$split_recovery_file" \
        RM_WIFI_MODPROBE="$stubs/modprobe" \
        RM_WIFI_RUNC="$stubs/runc" \
        RM_WIFI_IW="$stubs/iw" \
        RM_WIFI_SLEEP="$stubs/sleep" \
        RM_TEST_CONTAINER_NET="$container_net" \
        RM_TEST_CONTAINER_PHY="$container_phy" \
        RM_TEST_CONTAINER_PHY_INDEX="$container_phy_index" \
        RM_TEST_WIFI_ON="$wifi_on_file" \
        RM_TEST_HOST_PHY="$sys_ieee/mwiphy0" \
        RM_TEST_HOST_NET="$sys_net" \
        RM_TEST_IW_LOG="$iw_log" \
        RM_TEST_RUNC_LOG="$runc_log" \
        RM_TEST_MODPROBE_LOG="$modprobe_log" \
        RM_TEST_NMCLI_LOG="$nmcli_log" \
        RM_TEST_IW_FAIL="${RM_TEST_IW_FAIL:-0}" \
        RM_TEST_IW_ADD_SUCCESS="${RM_TEST_IW_ADD_SUCCESS:-0}" \
        RM_TEST_RELOAD_INDEX="${RM_TEST_RELOAD_INDEX:-99}" \
        "$helper" "$1"
}

run_helper_expect_retry() {
    local status
    if run_helper "$1"; then
        echo 'transient handoff unexpectedly exited successfully' >&2
        return 1
    else
        status=$?
    fi
    [[ "$status" -eq 75 ]] || {
        echo "transient handoff returned $status instead of EX_TEMPFAIL" >&2
        return 1
    }
}

# 1. Idempotent: an intact radio already inside Android is accepted and seeds
#    the generation without touching the host or restarting wificond.
guest_ready 7
rm -f "$generation_file"
run_helper start
[[ "$(< "$owner_file")" == guest ]]
[[ "$(< "$generation_file")" == 7 ]]
[[ ! -s "$iw_log" && ! -s "$nmcli_log" && ! -s "$runc_log" ]]

# 2. The NXP probe's bare-wiphy window is not movable. A host wiphy without a
#    wlan0 -> phy80211 link must time out without a single namespace move.
reset_radio
mkdir -p "$sys_ieee/mwiphy0"
printf '8\n' > "$sys_ieee/mwiphy0/index"
run_helper_expect_retry start
[[ "$(< "$owner_file")" == unknown ]]
[[ ! -s "$iw_log" ]] || { echo 'moved the phy before wlan0 was attached' >&2; exit 1; }

# 3. Normal handoff moves only a complete phy+netdev pair. Because Android was
#    already running without an interface, every real host->guest transition
#    rebuilds wificond/ClientModeManager even at the same wiphy generation.
host_ready 9
rm -f "$generation_file"
run_helper start
[[ "$(< "$owner_file")" == guest ]]
[[ "$(< "$generation_file")" == 9 ]]
grep -Fxq 'device set wlan0 managed no' "$nmcli_log"
grep -q 'phy mwiphy0 set netns 4321' "$iw_log"
[[ "$(wc -l < "$iw_log")" -eq 1 ]]
grep -q '/system/bin/svc wifi disable' "$runc_log"
grep -q '/system/bin/stop wificond' "$runc_log"
grep -q '/system/bin/start wificond' "$runc_log"
grep -q '/system/bin/svc wifi enable' "$runc_log"

# 4. A move failure retains the bounded inline retry, asks systemd for a later
#    retry with EX_TEMPFAIL, and never claims guest ownership.
host_ready 10
RM_TEST_IW_FAIL=1 run_helper_expect_retry start
[[ "$(< "$owner_file")" == unknown ]]
[[ "$(wc -l < "$iw_log")" -ge 2 ]]

# 5. A split wiphy is named and repaired in-place when the driver supports
#    interface creation. The forced refresh discards wificond's stale index.
reset_radio
printf 'mwiphy0\n' > "$container_phy"
printf '11\n' > "$container_phy_index"
RM_TEST_IW_ADD_SUCCESS=1 run_helper start
[[ "$(< "$owner_file")" == guest ]]
[[ "$(< "$generation_file")" == 11 ]]
grep -q '/system/bin/iw phy mwiphy0 interface add wlan0 type managed' "$runc_log"
grep -q '/system/bin/stop wificond' "$runc_log"
grep -q '/system/bin/start wificond' "$runc_log"
grep -q '/system/bin/svc wifi disable' "$runc_log"
grep -q '/system/bin/svc wifi enable' "$runc_log"

# 6. If NXP rejects interface creation, reload its WLAN interface module once,
#    wait for the complete host pair, and resume the ordinary guarded move.
reset_radio
printf 'mwiphy0\n' > "$container_phy"
printf '12\n' > "$container_phy_index"
RM_TEST_RELOAD_INDEX=13 run_helper start
[[ "$(< "$owner_file")" == guest ]]
[[ "$(< "$generation_file")" == 13 ]]
grep -Fxq -- '-r iw61x_sdw61x' "$modprobe_log"
grep -Fxq 'iw61x_sdw61x' "$modprobe_log"
grep -q 'phy mwiphy0 set netns 4321' "$iw_log"
grep -q '/system/bin/stop wificond' "$runc_log"

# 7. An idempotent rerun at the same generation does not churn Android Wi-Fi.
run_helper start
[[ "$(< "$owner_file")" == guest ]]
! grep -q '/system/bin/stop wificond' "$runc_log"

# 8. A later cfg80211 re-registration is detected by its monotonically new
#    wiphy index and restarts wificond before re-enabling an enabled Wi-Fi UI.
host_ready 14
run_helper start
[[ "$(< "$generation_file")" == 14 ]]
grep -q '/system/bin/stop wificond' "$runc_log"
grep -q '/system/bin/svc wifi enable' "$runc_log"

# 9. No radio at all remains a quiet, non-fatal unknown state.
reset_radio
run_helper start
[[ "$(< "$owner_file")" == unknown ]]

# 10. stop is always clean and does not invent host ownership without a phy.
run_helper stop
[[ "$(< "$owner_file")" == transition ]]

echo 'wifi handoff smoke test passed'
