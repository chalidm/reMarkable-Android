#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
fit=''
expected_hash=''
confirmation=''
execute=0
fastboot_bin=''
expected_fastboot_hash=''
serial=''
pcb_revision='f'
expected_bootloader='U-Boot 2025.04-gc153308bb32c'

usage() {
    cat >&2 <<'EOF'
usage: fastboot-boot-fit-once.sh --fit FITIMAGE --expect-sha256 HASH
       --fastboot PATH --expect-fastboot-sha256 HASH
       [--pcb-revision f] [--serial SERIAL]
       [--execute --confirm TOKEN]

Without --execute this performs host-only validation and prints the exact
confirmation token. With --execute it additionally requires exactly one
matching Ferrari bootloader and sends only the RAM-only fastboot boot command.
Both the FIT and the host fastboot executable are hash-pinned.
EOF
    exit 2
}

while (( $# )); do
    case "$1" in
        --fit) fit="${2:-}"; shift 2 ;;
        --expect-sha256) expected_hash="${2:-}"; shift 2 ;;
        --pcb-revision) pcb_revision="${2:-}"; shift 2 ;;
        --fastboot) fastboot_bin="${2:-}"; shift 2 ;;
        --expect-fastboot-sha256) expected_fastboot_hash="${2:-}"; shift 2 ;;
        --serial) serial="${2:-}"; shift 2 ;;
        --execute) execute=1; shift ;;
        --confirm) confirmation="${2:-}"; shift 2 ;;
        *) usage ;;
    esac
done

[[ -f "$fit" && "$expected_hash" =~ ^[0-9a-f]{64}$ && -x "$fastboot_bin" &&
   "$expected_fastboot_hash" =~ ^[0-9a-f]{64}$ ]] || usage
[[ "$pcb_revision" == f ]] || {
    echo 'Only the device-verified PCB revision f is allowed.' >&2
    exit 1
}
[[ -z "$serial" || "$serial" =~ ^[A-Za-z0-9._:-]+$ ]] || {
    echo 'Fastboot serial contains unsupported characters.' >&2
    exit 1
}

for command in awk cut date dd find grep head sed sha256sum stat timeout tr wc; do
    command -v "$command" >/dev/null 2>&1 || {
        echo "Missing FIT-test command: $command" >&2
        exit 1
    }
done

actual_hash="$(sha256sum "$fit" | cut -d' ' -f1)"
[[ "$actual_hash" == "$expected_hash" ]] || {
    echo "FIT hash mismatch: expected $expected_hash, got $actual_hash" >&2
    exit 1
}
actual_fastboot_hash="$(sha256sum "$fastboot_bin" | cut -d' ' -f1)"
[[ "$actual_fastboot_hash" == "$expected_fastboot_hash" ]] || {
    echo "Fastboot hash mismatch: expected $expected_fastboot_hash, got $actual_fastboot_hash" >&2
    exit 1
}
fastboot_version="$(timeout 10 "$fastboot_bin" --version 2>&1 | tr -d '\r')" || {
    echo 'Hash-pinned fastboot did not report its version.' >&2
    exit 1
}
fit_size="$(stat -c '%s' "$fit")"
[[ "$fit_size" -ge 10000000 && "$fit_size" -le 32000000 ]] || {
    echo "FIT size is outside the expected Paper Pro range: $fit_size" >&2
    exit 1
}

dumpimage="$workspace_root/tools/host-bin/dumpimage"
[[ -x "$dumpimage" ]] || {
    echo "Missing pinned dumpimage: $dumpimage" >&2
    exit 1
}
fdtget_bin="$(find "$workspace_root/toolchains/ferrari-sdk" -type f \
    -path '*/usr/bin/fdtget' -perm -u+x -print -quit 2>/dev/null || true)"
[[ -n "$fdtget_bin" ]] || {
    echo 'Missing fdtget from the pinned Ferrari SDK.' >&2
    exit 1
}

fit_listing="$("$dumpimage" -l "$fit")"
grep -q 'Architecture: AArch64' <<< "$fit_listing" || {
    echo 'FIT is not an AArch64 kernel image.' >&2
    exit 1
}
expected_config="conf-freescale_ferrari-rev-${pcb_revision}.dtb"
[[ "$("$fdtget_bin" -t s "$fit" /configurations default)" == "$expected_config" ]] || {
    echo "FIT default configuration is not $expected_config." >&2
    exit 1
}

fit_nodes=(
    kernel-1
    fdt-freescale_ferrari-rev-c.dtb
    fdt-freescale_ferrari-rev-d.dtb
    fdt-freescale_ferrari-rev-e.dtb
    fdt-freescale_ferrari-rev-f.dtb
)
previous_position=0
for node in "${fit_nodes[@]}"; do
    position="$("$fdtget_bin" -t x "$fit" "/images/$node" data-position)" || {
        echo "FIT node lacks an absolute data-position: $node" >&2
        exit 1
    }
    [[ "$position" =~ ^[0-9a-f]+$ ]] || {
        echo "FIT node has an invalid data-position: $node" >&2
        exit 1
    }
    if "$fdtget_bin" -t x "$fit" "/images/$node" data-offset >/dev/null 2>&1; then
        echo "FIT node uses forbidden relative data-offset: $node" >&2
        exit 1
    fi
    position_decimal=$((16#$position))
    (( position_decimal >= previous_position )) || {
        echo "FIT payload positions are not monotonic at $node" >&2
        exit 1
    }
    previous_position=$position_decimal
done
[[ "$("$fdtget_bin" -t x "$fit" /images/kernel-1 data-position)" == 3000 ]] || {
    echo 'FIT kernel does not begin at the Ferrari vendor offset 0x3000.' >&2
    exit 1
}
reserved_nonzero="$(dd if="$fit" bs=1 skip=4096 count=8192 status=none | \
    tr -d '\000' | wc -c)"
[[ "$reserved_nonzero" == 0 ]] || {
    echo 'Unsigned developer FIT has non-zero data in the HAB-reserved window.' >&2
    exit 1
}

manifest="$(dirname "$fit")/SHA256SUMS"
[[ -f "$manifest" ]] || {
    echo "Missing artifact manifest beside FIT: $manifest" >&2
    exit 1
}
manifest_name="./$(basename "$fit")"
manifest_matches="$(awk -v hash="$expected_hash" -v name="$manifest_name" \
    '$1 == hash && $2 == name { count++ } END { print count + 0 }' "$manifest")"
[[ "$manifest_matches" == 1 ]] || {
    echo 'FIT is not present exactly once with this hash in its artifact manifest.' >&2
    exit 1
}

token="fastboot-ram-only:ferrari:rev-${pcb_revision}:${expected_hash:0:12}:client-${expected_fastboot_hash:0:12}"
echo "Validated RAM-only FIT: $(basename "$fit")"
echo "  sha256: $expected_hash"
echo "  bytes:  $fit_size"
echo "  config: $expected_config"
echo '  layout: absolute payloads, kernel at 0x3000, zero unsigned HAB window'
echo "  client: ${fastboot_version%%$'\n'*} ($expected_fastboot_hash)"
echo 'No partition command is present in this program.'
if (( ! execute )); then
    printf "To boot it from an already-connected fastboot device, add --execute --confirm %q\n" "$token"
    exit 0
fi
[[ "$confirmation" == "$token" ]] || {
    echo "Confirmation mismatch; expected: $token" >&2
    exit 1
}

mapfile -t device_lines < <("$fastboot_bin" devices 2>/dev/null | tr -d '\r' | awk 'NF { print }')
[[ "${#device_lines[@]}" == 1 ]] || {
    echo "Expected exactly one fastboot device, found ${#device_lines[@]}." >&2
    exit 1
}
connected_serial="${device_lines[0]%%[[:space:]]*}"
[[ "$connected_serial" =~ ^[A-Za-z0-9._:-]+$ ]] || {
    echo 'Connected fastboot serial is malformed.' >&2
    exit 1
}
if [[ -n "$serial" && "$connected_serial" != "$serial" ]]; then
    echo 'Connected fastboot device does not match --serial.' >&2
    exit 1
fi
fb=("$fastboot_bin" -s "$connected_serial")

getvar() {
    local name="$1" output
    output="$(timeout 15 "${fb[@]}" getvar "$name" 2>&1 | tr -d '\r')" || {
        echo "Fastboot getvar failed: $name" >&2
        echo "$output" >&2
        return 1
    }
    sed -n "s/^[[:space:]]*$name:[[:space:]]*//p" <<< "$output" | head -n 1
}

bootloader="$(getvar version-bootloader)"
[[ "$bootloader" == "$expected_bootloader" ]] || {
    echo "Unexpected bootloader: ${bootloader:-<empty>}" >&2
    exit 1
}
[[ "$(getvar is-userspace)" == no ]] || {
    echo 'Connected endpoint is fastbootd, not the Ferrari bootloader.' >&2
    exit 1
}
max_download="$(getvar max-download-size)"
[[ "$max_download" =~ ^0x[0-9A-Fa-f]+$ ]] || {
    echo "Invalid max-download-size: ${max_download:-<empty>}" >&2
    exit 1
}
(( 16#${max_download#0x} > fit_size + 4096 )) || {
    echo 'Fastboot download buffer is smaller than the wrapped FIT.' >&2
    exit 1
}

echo "Ferrari bootloader matched: $bootloader"
echo 'Issuing exactly one RAM download-and-boot command now.'
echo 'The selected eMMC slot remains stock B; no partition is written.'
fastboot_fit="$fit"
if [[ "${fastboot_bin,,}" == *.exe ]]; then
    [[ "$fit" =~ ^/mnt/[A-Za-z]/ ]] || {
        echo 'Windows fastboot requires the verified FIT to reside on a mounted Windows drive.' >&2
        exit 1
    }
    command -v wslpath >/dev/null 2>&1 || {
        echo 'Cannot translate the verified FIT path for native Windows fastboot.' >&2
        exit 1
    }
    fastboot_fit="$(wslpath -w "$fit")"
fi
echo 'Ferrari deliberately places its fastboot buffer 2048 bytes before loadaddr;'
echo 'the standard Android boot-image header is expected and skipped by U-Boot.'
started="$(date +%s)"
if ! timeout 90 "${fb[@]}" boot "$fastboot_fit"; then
    echo 'Fastboot boot did not complete. If the tablet remains in fastboot, use only fastboot reboot.' >&2
    exit 1
fi
echo "FASTBOOT_RAM_COMMAND_ACCEPTED_AT=$started"
echo 'The USB endpoint should disappear. Wait for stock B or force-restart once if it does not return.'
