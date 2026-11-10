#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Summarises a launchlab-run capture: how many panel drives each guest step
caused, how many pixels they drove, and what kept driving after the scenario
finished. Reads the merged timeline produced by diag/launchlab-run.sh."""
import re
import sys

RECT = re.compile(r"\[(-?\d+),(-?\d+) (\d+)x(\d+)\]")
BAR_TOP = 52
BAR_BOTTOM = 2160 - 86


def rect_pixels(text):
    total = 0
    bar_pixels = 0
    for match in RECT.finditer(text):
        x, y, w, h = map(int, match.groups())
        total += w * h
        top_overlap = max(0, min(y + h, BAR_TOP) - max(y, 0))
        bottom_overlap = max(0, min(y + h, 2160) - max(y, BAR_BOTTOM))
        bar_pixels += (top_overlap + bottom_overlap) * w
    return total, bar_pixels


def main(path):
    events = []
    with open(path) as timeline:
        for line in timeline:
            match = re.match(r"\s*(\d+\.\d+) (HOST |GUEST) (.*)", line)
            if match:
                events.append((float(match.group(1)), match.group(2).strip(),
                               match.group(3)))
    current_step = "pre"
    last_step_time = 0.0
    per_step = {}
    order = []
    for stamp, source, text in events:
        if source == "GUEST":
            step = re.search(r"step=(\S+) state=posted", text)
            if step:
                current_step = step.group(1)
                last_step_time = stamp
                if current_step not in per_step:
                    order.append(current_step)
            continue
        if "swap:" not in text:
            continue
        # A drive more than 3s after the last guest step is unattributed churn.
        bucket = current_step if stamp - last_step_time <= 3.0 else "idle_churn"
        if bucket not in per_step:
            order.append(bucket) if bucket not in order else None
        entry = per_step.setdefault(bucket, {"swaps": 0, "pixels": 0,
                                             "bar_pixels": 0, "fulls": 0})
        pixels, bar_pixels = rect_pixels(text)
        entry["swaps"] += 1
        entry["pixels"] += pixels
        entry["bar_pixels"] += bar_pixels
        if "color-full" in text:
            entry["fulls"] += 1
    print(f"{'step':<20}{'swaps':>6}{'Mpix':>8}{'bar_kpix':>9}{'fulls':>6}")
    for step in order:
        entry = per_step.get(step)
        if not entry:
            continue
        print(f"{step:<20}{entry['swaps']:>6}{entry['pixels']/1e6:>8.2f}"
              f"{entry['bar_pixels']/1e3:>9.1f}{entry['fulls']:>6}")
    total_pixels = sum(entry["pixels"] for entry in per_step.values())
    total_swaps = sum(entry["swaps"] for entry in per_step.values())
    print(f"{'TOTAL':<20}{total_swaps:>6}{total_pixels/1e6:>8.2f}")


if __name__ == "__main__":
    main(sys.argv[1])
