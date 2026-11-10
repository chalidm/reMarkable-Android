#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

root="${1:?usage: audit-stock-boot-writers.sh MOUNTED_STOCK_ROOT REPORT}"
report="${2:?usage: audit-stock-boot-writers.sh MOUNTED_STOCK_ROOT REPORT}"
[[ -d "$root/usr/lib/systemd/system" ]] || {
    echo "Mounted stock root has no systemd unit directory" >&2
    exit 1
}
for command in find strings sha256sum; do
    command -v "$command" >/dev/null 2>&1 || { echo "Missing audit command: $command" >&2; exit 1; }
done

temporary="$(mktemp)"
trap 'rm -f "$temporary"' EXIT
pattern='roota_errcnt|rootb_errcnt|root_part|boot_part|boot_flow|swu_applied|mmc[[:space:]].*(bootpart|partconf)|MMC_IOC_CMD|EXT_CSD_PARTITION_CONFIG'
while IFS= read -r -d '' candidate; do
    if strings -a "$candidate" 2>/dev/null | grep -Ei "$pattern" >/dev/null; then
        relative="${candidate#"$root"/}"
        digest="$(sha256sum "$candidate" | cut -d' ' -f1)"
        printf '%s  %s\n' "$digest" "$relative" >> "$temporary"
    fi
done < <(find "$root/etc/systemd" "$root/usr/lib/systemd" "$root/usr/bin" \
                 "$root/usr/sbin" "$root/bin" "$root/sbin" \
                 -xdev -type f -print0 2>/dev/null)

mkdir -p "$(dirname "$report")"
{
    echo '# Root-image files that can manipulate the A/B selector or boot counters.'
    echo '# This report is intentionally fail-closed: identify every path and its callers,'
    echo '# then neutralize only the exact reviewed set before permitting a device boot.'
    sort -u "$temporary"
} > "$report"

if [[ -s "$temporary" ]]; then
    echo "DEVICE GATE: boot-state writers require review; see $report" >&2
    exit 42
fi
echo "No boot-state writer strings were found; report: $report"
