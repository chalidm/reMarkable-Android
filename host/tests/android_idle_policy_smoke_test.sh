#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

helper="${1:?usage: android_idle_policy_smoke_test.sh PATH_TO_HELPER}"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

state="$scratch/state"
run_root="$scratch/run"
stub="$scratch/runc"
mkdir -p "$state" "$run_root"
printf 'null\n' > "$state/inactive_to"
printf 'null\n' > "$state/idle_after_inactive_to"
printf '+30m0s0ms\n' > "$state/current_timeout"
printf 'true\n' > "$state/screen"
printf 'false\n' > "$state/charging"
printf 'false\n' > "$state/force"

cat > "$stub" <<'STUB'
#!/usr/bin/env bash
set -euo pipefail
[[ "$1" == exec && "$2" == rm-android ]]
shift 2

if [[ "$1" == /system/bin/device_config && "$2" == get && "$3" == device_idle ]]; then
    cat "$RM_IDLE_TEST_STATE/$4"
    exit 0
fi
if [[ "$1" == /system/bin/device_config && "$2" == put && "$3" == device_idle ]]; then
    printf '%s\n' "$5" > "$RM_IDLE_TEST_STATE/$4"
    printf 'put %s %s\n' "$4" "$5" >> "$RM_IDLE_TEST_STATE/calls"
    exit 0
fi
if [[ "$1" == /system/bin/dumpsys && "$2" == deviceidle && $# == 2 ]]; then
    printf '  mState=ACTIVE mLightState=ACTIVE\n'
    printf '  mInactiveTimeout=%s\n' "$(cat "$RM_IDLE_TEST_STATE/current_timeout")"
    exit 0
fi
if [[ "$1" == /system/bin/dumpsys && "$2" == deviceidle && "$3" == get ]]; then
    cat "$RM_IDLE_TEST_STATE/$4"
    exit 0
fi
if [[ "$1" == /system/bin/dumpsys && "$2" == deviceidle && "$3" == force-inactive ]]; then
    printf 'true\n' > "$RM_IDLE_TEST_STATE/force"
    printf 'force-inactive\n' >> "$RM_IDLE_TEST_STATE/calls"
    exit 0
fi
if [[ "$1" == /system/bin/dumpsys && "$2" == deviceidle && "$3" == unforce ]]; then
    printf 'false\n' > "$RM_IDLE_TEST_STATE/force"
    printf '+1m0s0ms\n' > "$RM_IDLE_TEST_STATE/current_timeout"
    printf 'unforce\n' >> "$RM_IDLE_TEST_STATE/calls"
    exit 0
fi
printf 'unexpected invocation: %q ' "$@" >&2
exit 1
STUB
chmod 0755 "$stub"

run_helper() {
    env RM_ANDROID_IDLE_RUNTIME="$stub" \
        RM_ANDROID_IDLE_RUN_ROOT="$run_root" \
        RM_IDLE_TEST_STATE="$state" \
        "$helper"
}

# First application persists both keys and safely cycles an awake controller
# so AOSP's cached mInactiveTimeout changes immediately.
run_helper
grep -Fxq 'put inactive_to 60000' "$state/calls"
grep -Fxq 'put idle_after_inactive_to 60000' "$state/calls"
grep -Fxq 'force-inactive' "$state/calls"
grep -Fxq 'unforce' "$state/calls"
grep -Fxq 'inactive_ms=60000' "$run_root/android-idle-policy"
grep -Fxq 'idle_after_inactive_ms=60000' "$run_root/android-idle-policy"
grep -Fxq 'changed=1' "$run_root/android-idle-policy"
grep -Fxq 'refresh=state-cycle' "$run_root/android-idle-policy"

# Re-running is idempotent: no DeviceConfig write and no state transition.
: > "$state/calls"
run_helper
[[ ! -s "$state/calls" ]]
grep -Fxq 'changed=0' "$run_root/android-idle-policy"
grep -Fxq 'refresh=not-needed' "$run_root/android-idle-policy"

# A screen-off but charging controller is still logically active. It can be
# refreshed without waking the panel.
printf '+30m0s0ms\n' > "$state/current_timeout"
printf 'false\n' > "$state/screen"
printf 'true\n' > "$state/charging"
: > "$state/calls"
run_helper
grep -Fxq 'force-inactive' "$state/calls"
grep -Fxq 'unforce' "$state/calls"
grep -Fxq 'refresh=state-cycle' "$run_root/android-idle-policy"

# A genuinely sleeping, battery-powered controller is left alone. The next
# ordinary wake refreshes mInactiveTimeout through becomeActiveLocked().
printf '+30m0s0ms\n' > "$state/current_timeout"
printf 'false\n' > "$state/charging"
: > "$state/calls"
run_helper
[[ ! -s "$state/calls" ]]
grep -Fxq 'refresh=deferred-until-wake' "$run_root/android-idle-policy"

echo 'android idle policy smoke test passed'
