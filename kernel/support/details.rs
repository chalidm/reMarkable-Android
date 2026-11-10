// SPDX-License-Identifier: GPL-3.0-or-later
//! Bounded, privacy-safe interpretation of already retained printk records.
//! No message text, addresses, paths, task names or unknown symbols escape.
use std::collections::{BTreeSet, VecDeque};

const STACK_SYMBOLS: &str = include_str!(env!("RM_SUPPORT_STACK_SYMBOLS"));
const MAX_INITCALLS: usize = 768;
const MAX_FAULTS: usize = 128;
const MAX_STACK: usize = 16;

#[derive(Default)]
struct Initcall<'a> {
    function: &'a str,
    start_us: Option<u64>,
    end_us: Option<u64>,
    duration_us: Option<u64>,
    return_code: Option<i32>,
}
struct Fault<'a> {
    elapsed_ms: u64,
    severity: u8,
    kind: &'static str,
    reason: &'static str,
    component: &'static str,
    errno: Option<i32>,
    pc: Option<&'a str>,
    lr: Option<&'a str>,
    stack: Vec<&'a str>,
    message: super::messages::Message,
    active_initcall: Option<&'a str>,
}
// Preserve fatal/structured faults before ordinary errors and warning floods.
fn priority(f: &Fault<'_>) -> u8 {
    if matches!(f.kind, "kernel_panic" | "kernel_oops" | "null_pointer" | "kernel_fault"
        | "hard_lockup" | "soft_lockup" | "root_mount_failed" | "init_exec_failed") { 0 }
    else if f.severity <= 3 { 1 } else { 2 }
}
fn dump_metadata(s: &str) -> bool {
    let s = s.trim();
    if s.is_empty() || s == "------------[ cut here ]------------" || s.starts_with("---[ end trace ") { return true; }
    if ["Modules linked in:", "CPU: ", "Hardware name: ", "Tainted: ", "pstate: ", "sp : ",
        "Code: ", "Mem abort info:", "EC = ", "SET = ", "EA = ", "FSC = ", "Data abort info:",
        "ISV = ", "CM = ", "ESR = ", "user pgtable:"].iter().any(|p| s.starts_with(p)) {
        return true;
    }
    // ARM64 register dumps may wrap at arbitrary registers. No catch-all
    // suppression of neighbouring errors: only register/value tokens qualify.
    let words: Vec<_> = s.split_whitespace().collect();
    !words.is_empty() && words.iter().all(|w| {
        let name = w.trim_end_matches(':');
        *w == ":" || (name.strip_prefix('x').is_some_and(|n| n.parse::<u8>().is_ok_and(|n| n <= 30)))
            || (w.len() == 16 && w.bytes().all(|b| b.is_ascii_hexdigit()))
    })
}
fn number<T: ToString>(value: Option<T>) -> String {
    value.map(|v| v.to_string()).unwrap_or_else(|| "null".into())
}
fn quoted(value: Option<&str>) -> String {
    value.map(|v| format!("\"{v}\"")).unwrap_or_else(|| "null".into())
}
pub fn timestamp(line: &str) -> Option<(u64, u8, &str)> {
    let (priority, rest) = line.strip_prefix('<')?.split_once('>')?;
    if priority.is_empty() || priority.len() > 3 || !priority.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let priority: u8 = priority.parse().ok()?;
    if priority > 191 { return None; }
    let (time, text) = rest.strip_prefix('[')?.split_once("] ")?;
    let (seconds, fraction) = time.trim().split_once('.')?;
    if seconds.is_empty() || fraction.len() != 6 ||
        !seconds.bytes().chain(fraction.bytes()).all(|b| b.is_ascii_digit()) { return None; }
    let us = seconds.parse::<u64>().ok()?.checked_mul(1_000_000)?
        .checked_add(fraction.parse().ok()?)?;
    Some((us, priority & 7, text))
}
fn component(s: &str) -> &'static str {
    if s.contains("mmc") || s.contains("sdhci") || s.starts_with("blk_") || s.contains("I/O error") { "storage" }
    else if s.contains("EXT4-fs") || s.starts_with("VFS:") || s.contains("JBD2") { "filesystem" }
    else if s.contains("regulator") || s.contains("voltage") || s.contains("thermal") { "power" }
    else if s.contains("clk") || s.contains("clock") { "clock" }
    else if s.contains("usb") || s.contains("dwc3") || s.contains("ci_hdrc") { "usb" }
    else if s.contains("galcore") || s.contains("gpu") || s.contains("GPU") { "gpu" }
    else if s.contains("drm") || s.contains("lcdif") || s.contains("display") { "display" }
    else if s.starts_with("OF:") || s.contains("pinctrl") { "device_tree" }
    else if s.starts_with("binder") { "binder" }
    else if s.starts_with("systemd[1]:") { "userspace" }
    else { "kernel" }
}
fn classify(s: &str, severity: u8) -> Option<&'static str> {
    let lower = s.to_ascii_lowercase();
    Some(if s.starts_with("Kernel panic - not syncing:") { "kernel_panic" }
    else if s.starts_with("Internal error:") || s.starts_with("Oops:") { "kernel_oops" }
    else if s.contains("Unable to handle kernel NULL pointer dereference") { "null_pointer" }
    else if s.contains("Unable to handle kernel") || s.starts_with("BUG:") { "kernel_fault" }
    else if s.starts_with("WARNING:") { "kernel_warning" }
    else if lower.contains("soft lockup") { "soft_lockup" }
    else if lower.contains("hard lockup") || lower.contains("hardlockup") { "hard_lockup" }
    else if lower.contains("blocked for more than") { "hung_task" }
    else if lower.contains("rcu") && (lower.contains("stall") || lower.contains("starved")) { "rcu_stall" }
    else if lower.contains("out of memory:") || lower.contains("oom-kill:") { "out_of_memory" }
    else if (lower.contains("mmc") || lower.contains("sdhci")) &&
        (lower.contains("timeout") || lower.contains("timed out")) { "emmc_timeout" }
    else if lower.contains("i/o error") || lower.contains("critical medium error") { "block_io_error" }
    else if lower.contains("ext4-fs error") || lower.contains("aborting journal") { "filesystem_error" }
    else if lower.contains("remounting filesystem read-only") { "read_only_filesystem" }
    else if lower.contains("unable to mount root") || lower.contains("cannot open root device") { "root_mount_failed" }
    else if lower.contains("no working init found") || lower.contains("failed to execute /") ||
        lower.contains("requested init") && lower.contains("failed") { "init_exec_failed" }
    else if lower.contains("deferred probe pending") || lower.contains("deferred probe timeout") { "deferred_probe" }
    else if lower.contains("probe") && (lower.contains("failed") || lower.contains("error")) { "probe_failed" }
    else if lower.contains("thermal") && lower.contains("critical") { "thermal_shutdown" }
    else if s.starts_with("reboot: Restarting system") { "restart_requested" }
    else if s.starts_with("reboot: Power down") { "poweroff_requested" }
    else if s.starts_with("systemd[1]:") && (s.contains("Failed to ") || s.contains("Failed with result") ||
        s.contains("Dependency failed") || s.contains("start operation timed out")) { "service_failed" }
    else if severity <= 3 { "unclassified_error" }
    else if severity == 4 { "unclassified_warning" }
    else { return None })
}
fn reason(s: &str) -> &'static str {
    if s.contains("Unable to mount root") || s.contains("Cannot open root device") { "root_mount_failed" }
    else if s.contains("No working init found") || s.contains("Requested init") { "init_exec_failed" }
    else if s.contains("Attempted to kill init") { "init_died" }
    else if s.contains("Asynchronous SError") { "asynchronous_serror" }
    else if s.contains("rm_support: controlled failure") { "controlled_test" }
    else { "not_classified" }
}
// Only an explicitly labelled negative Linux errno, never a PID/address/size.
fn errno(s: &str) -> Option<i32> {
    for prefix in ["error ", "error: ", "error=", "err=", "errno=", "failed: ", "failed with "] {
        for (_, rest) in s.match_indices(prefix).map(|(i, p)| (i, &s[i + p.len()..])) {
            let word = rest.split(|c: char| !c.is_ascii_digit() && c != '-').next()?;
            if let Ok(n) = word.parse::<i32>() {
                if (-4095..=-1).contains(&n) { return Some(n); }
            }
            // %pe commonly prints symbolic error names, not decimal values.
            let symbolic = rest.split(|c: char| !(c.is_ascii_uppercase() || c == '_')).next().unwrap_or("");
            let symbolic = if rest.starts_with('-') { rest[1..].split(|c: char| !(c.is_ascii_uppercase() || c == '_')).next().unwrap_or("") } else { symbolic };
            let known = match symbolic {
                "EPERM" => 1, "ENOENT" => 2, "EIO" => 5, "ENXIO" => 6, "ENOMEM" => 12,
                "EACCES" => 13, "EBUSY" => 16, "ENODEV" => 19, "EINVAL" => 22,
                "ENOSPC" => 28, "ENOSYS" => 38, "EOPNOTSUPP" => 95, "ETIMEDOUT" => 110,
                "EPROBE_DEFER" => 517, "ENOTSUPP" => 524, _ => 0,
            };
            if known != 0 { return Some(-known); }
        }
    }
    None
}
fn public_frame<'a>(s: &str, allow: &BTreeSet<&'a str>) -> Option<&'a str> {
    let candidate = s.trim().split_once('+')?.0;
    allow.get(candidate).copied()
}

pub fn summarize(text: &[u8], last_ms: u64, stop_reason: &str, init_allow: &BTreeSet<&str>) -> String {
    let stack_allow: BTreeSet<_> = STACK_SYMBOLS.lines().filter(|s| !s.is_empty() && s.len() <= 128 &&
        s.bytes().all(|b| b.is_ascii_alphanumeric() || b"_.".contains(&b))).collect();
    let mut calls: Vec<Initcall<'_>> = Vec::new();
    let mut faults: VecDeque<Fault<'_>> = VecDeque::new();
    let (mut unknown_calls, mut omitted_calls, mut omitted_faults, mut omitted_frames) = (0u64, 0u64, 0u64, 0u64);
    let (mut unknown_frames, mut warnings, mut rejected) = (0u64, 0u64, 0u64);
    let (mut message_total, mut warning_records, mut error_records, mut matched, mut category, mut unknown, mut context_records) = (0u64, 0u64, 0u64, 0u64, 0u64, 0u64, 0u64);
    let mut context_lines = 0;
    let mut in_trace = false;
    let mut trace_index: Option<usize> = None;
    for bytes in text.split(|b| *b == b'\n').filter(|b| !b.is_empty()) {
        let parsed = if bytes.len() <= 2048 { std::str::from_utf8(bytes).ok().and_then(timestamp) } else { None };
        let Some((us, severity, s)) = parsed else { rejected += 1; continue };
        let ms = us / 1000;
        if ms > last_ms { rejected += 1; continue; }
        if let Some(raw) = s.strip_prefix("calling  ") {
            if let Some(function) = super::symbol(raw, init_allow) {
                if calls.len() < MAX_INITCALLS {
                    calls.push(Initcall { function, start_us: Some(us), ..Default::default() });
                } else { omitted_calls += 1; }
            } else { unknown_calls += 1; }
        }
        if let Some(raw) = s.strip_prefix("initcall ") {
            let parsed = super::symbol(raw, init_allow).and_then(|function| {
                let (status, duration) = raw.split_once(" returned ")?.1.split_once(" after ")?;
                Some((function, status.parse::<i32>().ok()?, duration.strip_suffix(" usecs")?.parse::<u64>().ok()?))
            });
            if let Some((function, status, duration)) = parsed {
                // A lost start line is represented as null, never fabricated.
                let index = calls.iter().rposition(|c| c.function == function && c.end_us.is_none());
                let index = index.or_else(|| {
                    if calls.len() == MAX_INITCALLS { omitted_calls += 1; None }
                    else { calls.push(Initcall { function, ..Default::default() }); Some(calls.len() - 1) }
                });
                if let Some(index) = index {
                    let call = &mut calls[index];
                    if call.start_us.is_none_or(|start| start <= us) && duration <= us {
                        call.end_us = Some(us); call.duration_us = Some(duration); call.return_code = Some(status);
                    } else { rejected += 1; }
                }
            } else { unknown_calls += 1; }
        }
        // Trace lines often have KERN_EMERG severity too: consume them before
        // classifying generic errors, or each frame would erase its context.
        if let Some(fault) = trace_index.and_then(|i| faults.get_mut(i)).filter(|f| context_lines > 0 && ms.saturating_sub(f.elapsed_ms) <= 5000) {
            context_lines -= 1;
            if s.trim() == "Call trace:" { in_trace = true; context_records += 1; continue; }
            if s.starts_with("WARNING:") && fault.message.id == "block_class_not_initialized"
                && ms.saturating_sub(fault.elapsed_ms) <= 10 && s.contains(" class_find_device+") {
                context_records += 1; continue;
            }
            let frame = if let Some(raw) = s.strip_prefix("pc : ") { Some((0, raw)) }
                else if let Some(raw) = s.strip_prefix("lr : ") { Some((1, raw)) }
                else if in_trace && s.starts_with(' ') && s.contains('+') { Some((2, s)) }
                else { None };
            if let Some((slot, raw)) = frame {
                if let Some(name) = public_frame(raw, &stack_allow) {
                    match slot {
                        0 => fault.pc = Some(name), 1 => fault.lr = Some(name),
                        _ if fault.stack.len() < MAX_STACK => fault.stack.push(name),
                        _ => omitted_frames += 1,
                    }
                } else { unknown_frames += 1; }
                context_records += 1;
                continue;
            }
            if dump_metadata(s) {
                if s.starts_with("---[ end trace ") { context_lines = 0; in_trace = false; }
                context_records += 1; continue;
            }
        }
        if s.trim().is_empty() || s == "------------[ cut here ]------------" { context_records += 1; continue; }
        if let Some(kind) = classify(s, severity) {
            let message = super::messages::identify(s, kind);
            message_total += 1;
            warning_records += u64::from(severity == 4);
            error_records += u64::from(severity <= 3);
            match message.coverage { "exact_template" => matched += 1, "category_only" => category += 1,
                _ => { unknown += 1; warnings += u64::from(severity == 4); } }
            let kind = match (kind, message.coverage) {
                ("unclassified_error", "exact_template") => "reported_error",
                ("unclassified_warning", "exact_template") => "reported_warning", _ => kind,
            };
            let trace = matches!(kind, "kernel_panic" | "kernel_oops" | "kernel_fault" | "kernel_warning"
                | "null_pointer" | "soft_lockup" | "hard_lockup" | "hung_task" | "rcu_stall")
                || message.id == "block_class_not_initialized";
            let f = Fault { elapsed_ms: ms, severity, kind, reason: reason(s),
                component: if message.coverage == "unrecognized" { component(s) } else { message.component },
                errno: errno(s), pc: None, lr: None, stack: Vec::new(), message,
                active_initcall: calls.iter().rfind(|c| c.end_us.is_none()).map(|c| c.function) };
            if faults.len() == MAX_FAULTS {
                // Keep the earliest fault at each importance level. Later
                // warnings cannot erase a fatal error at the point of failure.
                let worst = faults.iter().map(priority).max().unwrap();
                omitted_faults += 1;
                if priority(&f) >= worst { continue; }
                let i = faults.iter().rposition(|f| priority(f) == worst).unwrap();
                faults.remove(i);
                trace_index = trace_index.and_then(|t| if t == i { None } else { Some(t - usize::from(t > i)) });
            }
            faults.push_back(f);
            if trace { trace_index = Some(faults.len() - 1); context_lines = 96; in_trace = false; }
        }
    }
    let calls = calls.iter().map(|c| format!(
        "{{\"function\":\"{}\",\"start_us\":{},\"end_us\":{},\"duration_us\":{},\"return_code\":{}}}",
        c.function, number(c.start_us), number(c.end_us), number(c.duration_us), number(c.return_code)))
        .collect::<Vec<_>>().join(",");
    let faults = faults.iter().map(|f| format!(
        "{{\"elapsed_ms\":{},\"severity\":{},\"kind\":\"{}\",\"reason\":\"{}\",\"component\":\"{}\",\"errno\":{},\"pc\":{},\"lr\":{},\"stack\":[{}],\"message\":{{\"id\":\"{}\",\"text\":\"{}\",\"match\":\"{}\",\"origin\":\"{}\"}},\"active_initcall\":{}}}",
        f.elapsed_ms, f.severity, f.kind, f.reason, f.component, number(f.errno), quoted(f.pc), quoted(f.lr),
        f.stack.iter().map(|s| quoted(Some(s))).collect::<Vec<_>>().join(","),
        f.message.id, f.message.text, f.message.coverage,
        if f.message.id == "block_class_not_initialized" && f.pc == Some("class_find_device") && f.stack.contains(&"recorder") { "diagnostic_recorder" } else { "not_attributed" },
        quoted(f.active_initcall)))
        .collect::<Vec<_>>().join(",");
    format!("{{\"schema\":2,\"source\":\"retained_kernel\",\"userspace_coverage\":\"kernel_messages_only\",\"stop_reason\":\"{stop_reason}\",\"initcalls\":[{calls}],\"faults\":[{faults}],\"unknown_initcall_records\":{unknown_calls},\"omitted_initcall_records\":{omitted_calls},\"omitted_faults\":{omitted_faults},\"omitted_stack_frames\":{omitted_frames},\"unknown_stack_frames\":{unknown_frames},\"unclassified_warnings\":{warnings},\"rejected_records\":{rejected},\"message_summary\":{{\"total_records\":{message_total},\"warning_records\":{warning_records},\"error_records\":{error_records},\"matched_records\":{matched},\"category_only_records\":{category},\"unrecognized_records\":{unknown},\"context_records\":{context_records}}}}}")
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn timing_results_and_lost_starts_are_explicit() {
        let allow = BTreeSet::from(["known_init"]);
        let d = summarize(b"<6>[    0.200001] calling  known_init+0x0/0x4 @ 1\n<6>[    0.202033] initcall known_init+0x0/0x4 returned -19 after 2010 usecs\n<6>[    0.203001] initcall known_init+0x0/0x4 returned 0 after 4 usecs\n", 204, "unknown", &allow);
        assert!(d.contains("\"start_us\":200001,\"end_us\":202033,\"duration_us\":2010,\"return_code\":-19"));
        assert!(d.contains("\"start_us\":null,\"end_us\":203001"));
    }
    #[test] fn error_context_has_no_arbitrary_strings_or_addresses() {
        let d = summarize(b"<3>[    0.200000] mmc0: timeout error -110 PRIVATE_SERIAL\n<0>[    0.201000] Internal error: Oops: 96000004 PRIVATE_PROCESS\n<0>[    0.201010] pc : panic+0x50/0x200\n<0>[    0.201020] lr : PRIVATE_PATH+0x4/0x44\n<0>[    0.201030] Call trace:\n<0>[    0.201040]  panic+0x50/0x200\n<0>[    0.201050]  /home/PRIVATE_NOTEBOOK+0x4/0x44\n", 202, "unknown", &BTreeSet::new());
        assert!(d.contains("\"errno\":-110"));
        assert!(d.contains("\"pc\":\"panic\""));
        assert!(d.contains("\"stack\":[\"panic\"]"));
        for secret in ["PRIVATE", "0x", "/home", "96000004"] { assert!(!d.contains(secret)); }
    }
    #[test] fn collection_is_bounded_and_reports_loss() {
        let line = "<3>[    0.100000] mmc0: timeout error -110\n";
        let d = summarize(line.repeat(164).as_bytes(), 200, "unknown", &BTreeSet::new());
        assert_eq!(d.matches("\"kind\":").count(), MAX_FAULTS);
        assert!(d.contains("\"omitted_faults\":36"));
        assert_eq!(errno("error PRIVATE_TOKEN failed: -19"), Some(-19));
        assert_eq!(errno("error 123 error -99999"), None);
        assert_eq!(errno("probe error -EPROBE_DEFER: PRIVATE"), Some(-517));
    }
    #[test] fn unrelated_error_during_trace_is_not_discarded_or_attached_to_trace() {
        let d = summarize(b"<0>[    0.100000] Internal error: Oops: PRIVATE\n<0>[    0.100010] pc : panic+0x4/0x8\n<3>[    0.100020] PRIVATE_ERROR error -5\n<0>[    0.100030] Call trace:\n<0>[    0.100040]  panic+0x4/0x8\n<4>[    0.100050] PRIVATE_WARNING\n", 200, "unknown", &BTreeSet::new());
        assert_eq!(d.matches("\"kind\":").count(), 3);
        assert!(d.contains("\"errno\":-5"));
        assert!(d.contains("\"stack\":[\"panic\"]"));
        assert!(d.contains("\"unrecognized_records\":2"));
        assert!(!d.contains("PRIVATE"));
    }
    #[test] fn known_warning_keeps_cause_and_recorder_origin_requires_stack_evidence() {
        let preamble="<4>[    0.011000] class_find_device called for class 'block' before it was initialized\n<4>[    0.011010] WARNING: CPU: 1 PID: 29 at PRIVATE_PATH class_find_device+0x4/0x8\n";
        let stack="<4>[    0.011020] pc : class_find_device+0x4/0x8\n<4>[    0.011030] Call trace:\n<4>[    0.011040]  recorder+0x4/0x8\n<4>[    0.011050] x0 : 123456789abcdef0\n";
        let d=summarize(format!("{preamble}{stack}").as_bytes(), 100, "unknown", &BTreeSet::new());
        assert_eq!(d.matches("\"kind\":").count(), 1);
        assert!(d.contains("\"origin\":\"diagnostic_recorder\""));
        assert!(!d.contains("PRIVATE")); assert!(!d.contains("123456789abcdef0"));
        let d=summarize(preamble.as_bytes(), 100, "unknown", &BTreeSet::new());
        assert!(!d.contains("\"origin\":\"diagnostic_recorder\""));
    }
    #[test] fn firmware_variables_are_not_copied_and_open_initcall_is_context_not_blame() {
        let d=summarize(b"<6>[    0.100000] calling  known_init+0x4/0x8 @ 1\n<4>[    0.101000] PRIVATE_DEVICE: Direct firmware load for /home/PRIVATE_FILE failed with error -2\n", 200, "unknown", &BTreeSet::from(["known_init"]));
        assert!(d.contains("\"active_initcall\":\"known_init\""));
        assert!(d.contains("\"id\":\"firmware_direct_load_failed\""));
        assert!(d.contains("\"errno\":-2")); assert!(!d.contains("PRIVATE")); assert!(!d.contains("/home"));
    }
    #[test] fn warning_flood_cannot_erase_first_panic() {
        let panic="<0>[    0.100000] Kernel panic - not syncing: No working init found PRIVATE\n";
        let warnings="<4>[    0.101000] PRIVATE_WARNING\n".repeat(200);
        for text in [format!("{panic}{warnings}"), format!("{warnings}{panic}")] {
            let d=summarize(text.as_bytes(), 200, "unknown", &BTreeSet::new());
            assert_eq!(d.matches("\"kind\":").count(), MAX_FAULTS);
            assert!(d.contains("\"kind\":\"kernel_panic\""));
            assert!(d.contains("\"omitted_faults\":73"));
        }
    }
}
