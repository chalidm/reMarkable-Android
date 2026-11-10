// SPDX-License-Identifier: GPL-3.0-or-later
//! Descriptions are compiled-in public text, NEVER redacted device strings.
//! Exact templates are checked against the 3.28 source and physical controls;
//! category-only matches explicitly do not claim to preserve the full cause.
pub const CATALOG: &str = include_str!("messages.tsv");
pub struct Message {
    pub id: &'static str,
    pub component: &'static str,
    pub coverage: &'static str,
    pub text: &'static str,
}
pub fn lookup(id: &str) -> Message {
    CATALOG.lines().find_map(|l| {
        let mut c = l.split('\t');
        let key = c.next()?;
        let component = c.next()?;
        let coverage = c.next()?;
        let text = c.next()?;
        (key == id).then_some(Message { id: key, component, coverage, text })
    }).expect("compiled message ID must exist")
}
pub fn identify(s: &str, kind: &str) -> Message {
    // All variable substitutions (including device names, paths, node IDs,
    // addresses and firmware filenames) are omitted, not copied or hashed.
    let id = if s == "class_find_device called for class 'block' before it was initialized" { "block_class_not_initialized" }
    else if s == "squashfs: SQUASHFS error: Xattrs in filesystem, these will be ignored" { "squashfs_xattrs_unsupported" }
    else if s == "unable to read xattr id index table" { "squashfs_xattr_index_unreadable" }
    else if s == "ITS: No ITS available, not enabling LPIs" { "gic_its_unavailable" }
    else if s.ends_with(": Static allocation of GPIO base is deprecated, use dynamic allocation.") { "gpio_static_base_deprecated" }
    else if s.contains(": dummy supplies not allowed for exclusive requests (id=") && s.ends_with(')') { "usb_dummy_supply_exclusive" }
    else if s.contains(": incomplete constraints, dummy supplies not allowed (id=") && s.ends_with(')') { "regulator_incomplete_constraints" }
    else if s.contains(": Failed to locate of_node [id: ") && s.ends_with(']') { "mfd_node_missing" }
    else if s.contains(": dma setup error ") && s.ends_with(", use pio") { "spi_dma_pio_fallback" }
    else if s.contains(": Direct firmware load for ") && s.contains(" failed with error ") { "firmware_direct_load_failed" }
    else if s == "EXT4-fs: Warning: mounting with data=journal disables delayed allocation, dioread_nolock, O_DIRECT and fast_commit support!" { "ext4_journal_options_limited" }
    else if s.starts_with("iw61x: LHX|hw_spec=") && s.contains(", user_2g_he_cap=") { "wifi_capability_notice" }
    else if s.ends_with(": loading out-of-tree module taints kernel.") { "out_of_tree_module" }
    else if s.starts_with("soft_limit_in_bytes is deprecated and will be removed. Please report your usecase to ") { "cgroup_soft_limit_deprecated" }
    else if s == "new mount options do not match the existing superblock, will be ignored" { "cgroup_mount_options_ignored" }
    else if s.starts_with("kauditd_printk_skb: ") && s.ends_with(" callbacks suppressed") { "audit_callbacks_suppressed" }
    else if s.contains(": ") && s.ends_with(" callbacks suppressed") { "printk_callbacks_suppressed" }
    else if s.starts_with("bcdVersion must be 0x0100, stored in Little Endian order. Userspace driver should be fixed, accepting ") && s.ends_with(" for compatibility.") { "usb_ffs_version_compatibility" }
    else if s.starts_with("binder: invalid inc weak node for ") { "binder_invalid_weak_reference" }
    else if s.strip_prefix("watchdog: watchdog").and_then(|s| s.strip_suffix(": watchdog did not stop!"))
        .is_some_and(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit())) { "watchdog_not_stopped" }
    else if s.starts_with("binder:") && s.contains("transaction failed") { "binder_transaction_failed" }
    else { match kind {
        "unclassified_error" => "unknown_error", "unclassified_warning" => "unknown_warning",
        "soft_lockup" => "soft_lock_up", "hard_lockup" => "hard_lock_up", "hung_task" => "task_hung",
        "deferred_probe" => "probe_deferred", other => other,
    }};
    lookup(id)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn watchdog_close_is_not_misreported_as_a_watchdog_reset() {
        let m = identify("watchdog: watchdog0: watchdog did not stop!", "unclassified_error");
        assert_eq!(m.id, "watchdog_not_stopped");
        assert_eq!(m.coverage, "exact_template");
        assert!(m.text.contains("not proof of a watchdog reset"));
        assert_eq!(identify("watchdog: watchdogPRIVATE: watchdog did not stop!", "unclassified_error").coverage, "unrecognized");
    }
}
