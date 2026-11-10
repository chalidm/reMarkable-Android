#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

usbd="${1:?usage: usbd_smoke_test.sh /path/to/rm-android-usbd}"
scratch="$(mktemp -d)"
daemon_pid=
prepare_pid=
rpc_pid=
cleanup() {
    [[ -z "$rpc_pid" ]] || kill -TERM "$rpc_pid" 2>/dev/null || true
    [[ -z "$rpc_pid" ]] || wait "$rpc_pid" 2>/dev/null || true
    [[ -z "$prepare_pid" ]] || kill -TERM "$prepare_pid" 2>/dev/null || true
    [[ -z "$prepare_pid" ]] || wait "$prepare_pid" 2>/dev/null || true
    [[ -z "$daemon_pid" ]] || kill -TERM "$daemon_pid" 2>/dev/null || true
    [[ -z "$daemon_pid" ]] || wait "$daemon_pid" 2>/dev/null || true
    rm -rf "$scratch"
}
trap cleanup EXIT INT TERM

# Device-state inputs are separate from the fake configfs tree: VBUS is the
# physical cable signal, while the UDC ladder distinguishes enumeration from a
# dumb charger or sleeping PC. The output is the guest-visible android_usb
# state file.
signals="$scratch/signals"
mkdir -p "$signals/android_usb/android0"
charger_online="$signals/charger-online"
udc_state="$signals/udc-state"
android_state="$signals/android_usb/android0/state"
printf '1\n' > "$charger_online"
printf 'configured\n' > "$udc_state"
printf 'DISCONNECTED\n' > "$android_state"
state_args=(
    --android-state-file "$android_state"
    --charger-online "$charger_online"
    --udc-state "$udc_state"
)

# Preparation waits for the exact stock gadget rather than treating the
# configfs parent as proof that g_ether already exists.
late="$scratch/late"
mkdir -p "$late/staged/functions"
printf 'ci_hdrc.0\n' > "$late/staged/UDC"
"$usbd" --prepare --skip-mount --gadget "$late/gadget" \
    --ffs-dir "$late/ffs" --ffs-uid "$(id -u)" --ffs-gid "$(id -g)" \
    --prepare-wait-ms 1000 "${state_args[@]}" &
prepare_pid=$!
sleep 0.1
mv "$late/staged" "$late/gadget"
wait "$prepare_pid"
prepare_pid=
[[ -d "$late/gadget/functions/ffs.mtp" && -d "$late/ffs" ]]

# A fake configfs gadget in the stock shape: two configs, network functions
# linked, a bound controller. --prepare must add only the inert ffs function.
gadget="$scratch/gadget"
mkdir -p "$gadget/functions/rndis.usb0" "$gadget/functions/ecm.usb1" \
    "$gadget/functions/rndis.usb0/os_desc/interface.rndis" \
    "$gadget/configs/c.1" "$gadget/configs/c.2/strings/0x409" "$gadget/os_desc"
ln -s "$gadget/functions/rndis.usb0" "$gadget/configs/c.1/rndis.usb0"
ln -s "$gadget/functions/ecm.usb1" "$gadget/configs/c.2/ecm.usb1"
printf '500\n' > "$gadget/configs/c.2/MaxPower"
printf '0x80\n' > "$gadget/configs/c.2/bmAttributes"
printf 'ECM\n' > "$gadget/configs/c.2/strings/0x409/configuration"
printf 'ci_hdrc.0\n' > "$gadget/UDC"
printf '0x4010\n' > "$gadget/idProduct"
printf '0x00\n' > "$gadget/bDeviceClass"
printf '0x00\n' > "$gadget/bDeviceSubClass"
printf '0x00\n' > "$gadget/bDeviceProtocol"
printf '0\n' > "$gadget/os_desc/use"
printf '0x00\n' > "$gadget/os_desc/b_vendor_code"
: > "$gadget/os_desc/qw_sign"
printf '02\n' > "$gadget/functions/rndis.usb0/class"
printf '06\n' > "$gadget/functions/rndis.usb0/subclass"
printf '00\n' > "$gadget/functions/rndis.usb0/protocol"
: > "$gadget/functions/rndis.usb0/os_desc/interface.rndis/compatible_id"
: > "$gadget/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id"
printf 'android\n' > "$scratch/session"
ffs="$scratch/usb-ffs/mtp"

"$usbd" --prepare --skip-mount --gadget "$gadget" --ffs-dir "$ffs" \
    --ffs-uid "$(id -u)" --ffs-gid "$(id -g)" "${state_args[@]}"
[[ -d "$gadget/functions/ffs.mtp" && -d "$ffs" ]]
# Idempotent on a second boot.
"$usbd" --prepare --skip-mount --gadget "$gadget" --ffs-dir "$ffs" \
    --ffs-uid "$(id -u)" --ffs-gid "$(id -g)" "${state_args[@]}"

daemon_args=(
    --gadget "$gadget"
    --ffs-dir "$ffs"
    --socket "$scratch/control.sock"
    --status-file "$scratch/status.json"
    --restore-marker "$scratch/restore-mtp"
    --transaction-file "$scratch/transaction"
    --session-state "$scratch/session"
    --network-root "$scratch/net"
    "${state_args[@]}"
    --client-uid "$(id -u)"
    --ffs-wait-ms 300
    --settle-ms 100
    --disconnect-wait-ms 100
    --lifeline-wait-ms 400
)

start_daemon() {
    # SIGKILL leaves the old filesystem socket behind. Do not mistake that
    # stale path for readiness of the replacement daemon during the recovery
    # test below.
    rm -f "$scratch/control.sock"
    "$usbd" "${daemon_args[@]}" >"$scratch/stdout" 2>"$scratch/stderr" &
    daemon_pid=$!
    for _ in $(seq 1 100); do
        [[ -S "$scratch/control.sock" ]] && return 0
        kill -0 "$daemon_pid" 2>/dev/null || {
            cat "$scratch/stderr" >&2
            return 1
        }
        sleep 0.02
    done
    return 1
}

wait_for_file() {
    local path="$1"
    for _ in $(seq 1 100); do
        [[ -e "$path" ]] && return 0
        sleep 0.01
    done
    return 1
}

wait_for_text() {
    local path="$1"
    local marker="$2"
    # Session and carrier events are handled by the daemon's polling loop.
    # Leave enough scheduling margin when the full verification suite has
    # just exercised memory- and process-heavy daemon tests.
    for _ in $(seq 1 400); do
        [[ -f "$path" ]] && grep -Fq "$marker" "$path" && return 0
        sleep 0.01
    done
    return 1
}

wait_for_exact() {
    local path="$1"
    local expected="$2"
    for _ in $(seq 1 150); do
        [[ -f "$path" && "$(head -n 1 "$path")" == "$expected" ]] && return 0
        sleep 0.01
    done
    return 1
}

start_daemon

# SIGUSR1 is the udev wakeup for physical VBUS edges. The UDC ladder never
# overrides VBUS-off, and suspended is connected-but-not-configured.
wait_for_exact "$android_state" 'CONFIGURED'
printf '0\n' > "$charger_online"
kill -USR1 "$daemon_pid"
wait_for_exact "$android_state" 'DISCONNECTED'
wait_for_text "$scratch/status.json" '"androidState":"DISCONNECTED"'
printf '1\n' > "$charger_online"
printf 'suspended\n' > "$udc_state"
kill -USR1 "$daemon_pid"
wait_for_exact "$android_state" 'CONNECTED'
wait_for_text "$scratch/status.json" '"androidState":"CONNECTED"'
printf 'configured\n' > "$udc_state"
kill -USR1 "$daemon_pid"
wait_for_exact "$android_state" 'CONFIGURED'
wait_for_text "$scratch/status.json" '"androidState":"CONFIGURED"'

call() {
    python3 - "$scratch/control.sock" "$1" <<'PY'
import socket, sys
client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
client.settimeout(5)
client.connect(sys.argv[1])
client.sendall((sys.argv[2] + "\n").encode())
print(client.recv(4096).decode().strip())
PY
}

# Not armable yet: the guest has not written its descriptors (no ep files).
reply="$(call '{"jsonrpc":"2.0","id":1,"method":"usb.setFunctions","params":{"mtp":1}}')"
grep -Fq 'descriptors are not ready' <<< "$reply"
grep -Fq '"mtp":false' "$scratch/status.json"

# The guest writes descriptors -> ep files appear -> arming succeeds and the
# controller is detached and reattached around the link.
touch "$ffs/ep0" "$ffs/ep1" "$ffs/ep2" "$ffs/ep3"
call '{"jsonrpc":"2.0","id":2,"method":"usb.setFunctions","params":{"mtp":1}}' \
    > "$scratch/arm.reply" &
rpc_pid=$!
wait_for_exact "$android_state" 'CONNECTED'
wait "$rpc_pid"
rpc_pid=
grep -Fq '"result"' "$scratch/arm.reply"
wait_for_exact "$android_state" 'CONFIGURED'
[[ -L "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2" ]]
[[ "$(cat "$gadget/UDC")" == ci_hdrc.0 ]]
[[ "$(cat "$gadget/idProduct")" == 0x4017 ]]
[[ "$(cat "$gadget/bDeviceClass")" == 0xEF ]]
[[ "$(cat "$gadget/bDeviceSubClass")" == 0x02 ]]
[[ "$(cat "$gadget/bDeviceProtocol")" == 0x01 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/class")" == e0 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/subclass")" == 01 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/protocol")" == 03 ]]
[[ "$(cat "$gadget/os_desc/use")" == 1 ]]
[[ "$(cat "$gadget/os_desc/b_vendor_code")" == 0xCD ]]
[[ "$(cat "$gadget/os_desc/qw_sign")" == MSFT100 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/os_desc/interface.rndis/compatible_id")" == RNDIS ]]
[[ "$(cat "$gadget/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id")" == 5162001 ]]
[[ "$(readlink -f "$gadget/os_desc/c.1")" == "$(readlink -f "$gadget/configs/c.1")" ]]
grep -Fq '"mtp":true' "$scratch/status.json"
grep -Fq '"profile":"mtp"' "$scratch/status.json"

# Losing the c.1 MTP link under the single-config descriptor profile is a
# partial transaction, not an armed state. Re-arming repairs it in place.
rm "$gadget/configs/c.1/ffs.mtp"
reply="$(call '{"jsonrpc":"2.0","id":3,"method":"usb.getFunctions"}')"
grep -Fq '"mtp":false' <<< "$reply"
grep -Fq '"partial":true' <<< "$reply"
reply="$(call '{"jsonrpc":"2.0","id":4,"method":"usb.setFunctions","params":{"mtp":1}}')"
grep -Fq '"result"' <<< "$reply"
[[ -L "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2" ]]

# Idempotent re-arm answers success without another transition.
reply="$(call '{"jsonrpc":"2.0","id":5,"method":"usb.setFunctions","params":{"mtp":1}}')"
grep -Fq '"result"' <<< "$reply"
reply="$(call '{"jsonrpc":"2.0","id":6,"method":"usb.getFunctions"}')"
grep -Fq '"mtp":true' <<< "$reply"

# Entering stock automatically disarms MTP even if sessiond's ordered request
# was lost. This closes both cold-stop and warm-freeze stale-interface paths.
printf 'stock\n' > "$scratch/session"
for _ in $(seq 1 100); do
    [[ ! -e "$gadget/configs/c.1/ffs.mtp" && \
       -L "$gadget/configs/c.2/ecm.usb1" ]] && break
    sleep 0.02
done
[[ ! -e "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2/ffs.mtp" ]]
[[ -L "$gadget/configs/c.2/ecm.usb1" ]]
[[ "$(cat "$gadget/configs/c.2/MaxPower")" == 500 ]]
[[ "$(cat "$gadget/configs/c.2/bmAttributes")" == 0x80 ]]
[[ "$(cat "$gadget/configs/c.2/strings/0x409/configuration")" == ECM ]]
[[ "$(cat "$gadget/idProduct")" == 0x4010 ]]
[[ "$(cat "$gadget/bDeviceClass")" == 0x00 ]]
[[ "$(cat "$gadget/bDeviceSubClass")" == 0x00 ]]
[[ "$(cat "$gadget/bDeviceProtocol")" == 0x00 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/class")" == 02 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/subclass")" == 06 ]]
[[ "$(cat "$gadget/functions/rndis.usb0/protocol")" == 00 ]]
[[ "$(cat "$gadget/os_desc/use")" == 0 ]]
[[ ! -e "$gadget/os_desc/c.1" ]]
# The session-file watcher restores configfs first and publishes its status
# snapshot afterward. Wait for that atomic snapshot instead of racing the
# asynchronous writer once the links already look correct.
wait_for_text "$scratch/status.json" '"restorePending":true'
grep -Fq '"mtp":false' "$scratch/status.json"
grep -Fq '"profile":"stock"' "$scratch/status.json"
[[ -e "$scratch/restore-mtp" ]]

# The to-Android state permits the return leg to restore exactly the mode that
# was armed before stock. A boot-time guest replay of its observed no-data
# state must not erase that intent before sessiond reaches the restore step.
printf 'to-android\n' > "$scratch/session"
no_data_reply="$(call '{"jsonrpc":"2.0","id":7,"method":"usb.setFunctions","params":{"mtp":0}}')"
grep -Fq '"result"' <<< "$no_data_reply"
[[ -e "$scratch/restore-mtp" ]]
reply="$(call '{"jsonrpc":"2.0","id":7,"method":"usb.setFunctions","params":{"mtp":1}}')"
grep -Fq '"result"' <<< "$reply"
[[ -L "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2" ]]
[[ ! -e "$scratch/restore-mtp" ]]
printf 'android\n' > "$scratch/session"

# A single-config profile missing its MTP link is healed back to the complete
# two-configuration stock topology by a disarm request.
rm "$gadget/configs/c.1/ffs.mtp"
reply="$(call '{"jsonrpc":"2.0","id":8,"method":"usb.setFunctions","params":{"mtp":0}}')"
grep -Fq '"result"' <<< "$reply"
[[ ! -e "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2/ffs.mtp" ]]
[[ -L "$gadget/configs/c.1/rndis.usb0" && -L "$gadget/configs/c.2/ecm.usb1" ]]
[[ "$(cat "$gadget/UDC")" == ci_hdrc.0 ]]
[[ "$(cat "$gadget/idProduct")" == 0x4010 ]]
[[ "$(cat "$gadget/os_desc/use")" == 0 ]]
[[ ! -e "$gadget/os_desc/c.1" ]]
grep -Fq '"mtp":false' "$scratch/status.json"

# EEXIST is never accepted blindly. A foreign entry at the broker-owned name
# is reported and left untouched rather than being deleted or treated as MTP.
mkdir -p "$gadget/functions/foreign.usb0"
ln -s "$gadget/functions/foreign.usb0" "$gadget/configs/c.1/ffs.mtp"
reply="$(call '{"jsonrpc":"2.0","id":9,"method":"usb.setFunctions","params":{"mtp":0}}')"
grep -Fq 'configuration-mismatch' <<< "$reply"
[[ "$(readlink -f "$gadget/configs/c.1/ffs.mtp")" == \
   "$(readlink -f "$gadget/functions/foreign.usb0")" ]]
rm "$gadget/configs/c.1/ffs.mtp"

# A gadget with a missing or misdirected lifeline is refused outright.
rm "$gadget/configs/c.1/rndis.usb0"
ln -s "$gadget/functions/foreign.usb0" "$gadget/configs/c.1/rndis.usb0"
reply="$(call '{"jsonrpc":"2.0","id":10,"method":"usb.setFunctions","params":{"mtp":1}}')"
grep -Fq 'lifeline-missing' <<< "$reply"
[[ "$(readlink -f "$gadget/configs/c.1/rndis.usb0")" == \
   "$(readlink -f "$gadget/functions/foreign.usb0")" ]]
rm "$gadget/configs/c.1/rndis.usb0"
ln -s "$gadget/functions/rndis.usb0" "$gadget/configs/c.1/rndis.usb0"

# A successful MTP arm is not committed merely because configfs accepted the
# links. If USB networking was live, the broker requires a real carrier
# down/up edge plus received packets proving that the PC accepted the new
# composite and actually brought the SSH-bearing RNDIS function back.
mkdir -p "$scratch/net/usb0/statistics" "$scratch/net/usb1/statistics"
printf '1\n' > "$scratch/net/usb0/carrier"
printf '0\n' > "$scratch/net/usb1/carrier"
printf '100\n' > "$scratch/net/usb0/statistics/rx_packets"
printf '0\n' > "$scratch/net/usb1/statistics/rx_packets"
call '{"jsonrpc":"2.0","id":11,"method":"usb.setFunctions","params":{"mtp":1}}' \
    > "$scratch/carrier-success.reply" &
rpc_pid=$!
wait_for_file "$scratch/transaction"
printf '0\n' > "$scratch/net/usb0/carrier"
wait "$rpc_pid"
rpc_pid=
grep -Fq '"result"' "$scratch/carrier-success.reply"
wait_for_text "$scratch/status.json" '"networkValidationPending":true'
printf '1\n' > "$scratch/net/usb0/carrier"
printf '101\n' > "$scratch/net/usb0/statistics/rx_packets"
for _ in $(seq 1 100); do
    [[ ! -e "$scratch/transaction" ]] && break
    sleep 0.02
done
[[ ! -e "$scratch/transaction" ]]
[[ -L "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2" ]]
# Transaction removal and status publication are consecutive atomic writes.
# Wait for the latter instead of racing the small interval between them.
wait_for_text "$scratch/status.json" '"networkValidationPending":false'

# Return to the network-only baseline before testing a rejected composite.
reply="$(call '{"jsonrpc":"2.0","id":12,"method":"usb.setFunctions","params":{"mtp":0}}')"
grep -Fq '"result"' <<< "$reply"
[[ ! -e "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2/ffs.mtp" ]]

# If the PC never raises either USB-network carrier after MTP is added, the
# transition is automatically rolled back. This is the failure that formerly
# left both PC access and USB SSH unavailable indefinitely.
call '{"jsonrpc":"2.0","id":13,"method":"usb.setFunctions","params":{"mtp":1}}' \
    > "$scratch/carrier-failure.reply" &
rpc_pid=$!
wait_for_file "$scratch/transaction"
printf '0\n' > "$scratch/net/usb0/carrier"
wait "$rpc_pid"
rpc_pid=
grep -Fq '"result"' "$scratch/carrier-failure.reply"
wait_for_text "$scratch/status.json" \
    'USB network traffic did not recover after enabling MTP; previous USB state restored'
[[ ! -e "$scratch/transaction" ]]
[[ ! -e "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2/ffs.mtp" ]]
[[ "$(head -n 1 "$gadget/UDC")" == ci_hdrc.0 ]]
[[ "$(cat "$gadget/idProduct")" == 0x4010 ]]
[[ "$(cat "$gadget/os_desc/use")" == 0 ]]
[[ -L "$gadget/configs/c.2/ecm.usb1" ]]

# The pre-transition topology is journaled before detach. A hard daemon crash
# while the gadget is detached is therefore recoverable on service restart;
# the network-only configuration is rebound without operator intervention.
printf '1\n' > "$scratch/net/usb0/carrier"
call '{"jsonrpc":"2.0","id":14,"method":"usb.setFunctions","params":{"mtp":1}}' \
    > "$scratch/crash.reply" 2>/dev/null &
rpc_pid=$!
wait_for_file "$scratch/transaction"
for _ in $(seq 1 100); do
    [[ -z "$(head -n 1 "$gadget/UDC")" ]] && break
    sleep 0.01
done
[[ -z "$(head -n 1 "$gadget/UDC")" ]]
kill -KILL "$daemon_pid"
wait "$daemon_pid" 2>/dev/null || true
daemon_pid=
wait "$rpc_pid" 2>/dev/null || true
rpc_pid=
start_daemon
for _ in $(seq 1 100); do
    [[ ! -e "$scratch/transaction" ]] && break
    sleep 0.02
done
[[ ! -e "$scratch/transaction" ]]
[[ ! -e "$gadget/configs/c.1/ffs.mtp" && ! -e "$gadget/configs/c.2/ffs.mtp" ]]
[[ "$(head -n 1 "$gadget/UDC")" == ci_hdrc.0 ]]
[[ "$(cat "$gadget/idProduct")" == 0x4010 ]]
[[ "$(cat "$gadget/os_desc/use")" == 0 ]]
[[ ! -e "$gadget/os_desc/c.1" ]]
grep -Fq '"transactionPending":false' "$scratch/status.json"

kill -TERM "$daemon_pid"
wait "$daemon_pid"
daemon_pid=
[[ ! -e "$scratch/control.sock" ]]
echo 'usbd smoke test passed'
