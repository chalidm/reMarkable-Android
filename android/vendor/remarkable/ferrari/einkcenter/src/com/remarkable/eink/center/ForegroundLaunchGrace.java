// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

/**
 * Protects only task-front edges that ActivityTaskManager has announced but
 * getRunningTasks() has not confirmed yet.
 *
 * The binder callback and the E-Ink Center worker use different threads, so
 * access is synchronized. Only the newest task edge can still be incoming;
 * replacing the previous edge prevents a rapid A -> B -> C sequence from
 * granting grace to already-background A and B. A confirmed authoritative top
 * task removes its entry immediately: an app must not remain protected merely
 * because it was foreground recently.
 */
final class ForegroundLaunchGrace {
    static final long DEFAULT_GRACE_NS = 20_000_000_000L;

    private final long graceNs;
    private String unresolvedPackage = "";
    private long unresolvedUntilNs;

    ForegroundLaunchGrace() {
        this(DEFAULT_GRACE_NS);
    }

    ForegroundLaunchGrace(long graceNs) {
        if (graceNs <= 0) throw new IllegalArgumentException("grace must be positive");
        this.graceNs = graceNs;
    }

    synchronized void noteMovedToFront(String packageName, long nowNs) {
        if (packageName == null || packageName.isEmpty()) return;
        final long deadline = nowNs > Long.MAX_VALUE - graceNs
                ? Long.MAX_VALUE : nowNs + graceNs;
        if (packageName.equals(unresolvedPackage)) {
            // A duplicate or delayed callback for the same task cannot shorten
            // protection established by a newer callback.
            unresolvedUntilNs = Math.max(unresolvedUntilNs, deadline);
            return;
        }
        unresolvedPackage = packageName;
        unresolvedUntilNs = deadline;
    }

    synchronized void resolveTop(String packageName) {
        if (packageName != null && packageName.equals(unresolvedPackage)) {
            unresolvedPackage = "";
            unresolvedUntilNs = 0;
        }
    }

    /** The package whose task-front edge is still unconfirmed, or "" when
     * none is pending or the grace has expired. */
    synchronized String pendingPackage(long nowNs) {
        if (unresolvedPackage.isEmpty()) return "";
        if (unresolvedUntilNs <= nowNs) {
            unresolvedPackage = "";
            unresolvedUntilNs = 0;
            return "";
        }
        return unresolvedPackage;
    }

    /** Remaining protection, or zero when resolved/expired. Expired entries
     * are removed opportunistically so a failed launch cannot stay immortal. */
    synchronized long remainingNs(String packageName, long nowNs) {
        if (packageName == null || !packageName.equals(unresolvedPackage)) return 0;
        if (unresolvedUntilNs <= nowNs) {
            unresolvedPackage = "";
            unresolvedUntilNs = 0;
            return 0;
        }
        return unresolvedUntilNs - nowNs;
    }
}
