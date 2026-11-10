// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

public final class ForegroundLaunchGraceTest {
    private static void expect(long expected, long actual, String detail) {
        if (expected != actual) {
            throw new AssertionError(detail + ": expected " + expected + ", got " + actual);
        }
    }

    public static void main(String[] args) {
        final ForegroundLaunchGrace grace = new ForegroundLaunchGrace(20);

        expect(0, grace.remainingNs("missing", 100), "unknown package is unprotected");
        grace.noteMovedToFront("incoming", 100);
        expect(20, grace.remainingNs("incoming", 100), "task edge starts grace");
        expect(7, grace.remainingNs("incoming", 113), "grace counts down");

        // The core regression: once Android confirms the incoming app as top,
        // it is no longer protected just because it was foreground recently.
        grace.resolveTop("incoming");
        expect(0, grace.remainingNs("incoming", 114), "confirmed top clears grace");

        // Rapid A -> B -> C callbacks can all arrive before the coalesced
        // top-task query runs. Only the newest incoming edge may keep grace;
        // A and B are already background and must be reclaimable immediately.
        grace.noteMovedToFront("a", 200);
        grace.noteMovedToFront("b", 201);
        grace.noteMovedToFront("c", 202);
        expect(0, grace.remainingNs("a", 203), "resolved A is reclaimable");
        expect(0, grace.remainingNs("b", 203), "resolved B is reclaimable");
        expect(19, grace.remainingNs("c", 203), "unresolved C stays protected");

        // A failed launch expires and is removed without needing another task
        // edge; the service schedules enforcement for this exact boundary.
        expect(0, grace.remainingNs("c", 222), "failed launch expires");
        expect(0, grace.remainingNs("c", 223), "expired launch stays cleared");

        // Duplicate callbacks cannot shorten a newer deadline.
        grace.noteMovedToFront("d", 300);
        grace.noteMovedToFront("d", 295);
        expect(20, grace.remainingNs("d", 300), "old callback cannot shorten grace");

        System.out.println("E-Ink Center foreground-grace tests passed");
    }
}
