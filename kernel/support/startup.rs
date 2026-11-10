// SPDX-License-Identifier: GPL-3.0-or-later
//! Shared bounded wire model. Units use public aliases; text is redacted, not
//! restricted to templates. Missing observations are never inferred as success.
use serde::{Deserialize, Serialize};

pub const UNITS: &[(&str, &str)] = &[
    ("init", "init.scope"), ("sysinit", "sysinit.target"), ("basic", "basic.target"),
    ("local_fs", "local-fs.target"), ("multi_user", "multi-user.target"),
    ("home_unlock", "homecryptor.service"), ("home_mount", "home.mount"),
    ("data_mount", "data.mount"), ("remount", "systemd-remount-fs.service"),
    ("udev", "systemd-udevd.service"), ("journal", "systemd-journald.service"),
    ("network", "systemd-networkd.service"), ("network_wait", "systemd-networkd-wait-online.service"),
    ("network_online", "network-online.target"), ("sockets", "sockets.target"),
    ("ssh_usb0", "dropbear-usb0.socket"), ("ssh_usb1", "dropbear-usb1.socket"),
    ("container", "rm-android-container.service"), ("runtime_stage", "rm-android-runtime-stage.service"),
    ("startup_gate", "rm-android-startup-gate.service"), ("display", "rm-android-displayd.service"),
    ("bridge", "rm-androidd.service"), ("ink", "rm-inkd.service"),
    ("usb", "rm-android-usbd.service"), ("usb_ffs", "rm-android-usb-ffs.service"),
    ("bluetooth", "rm-android-btd.service"), ("sleep", "rm-android-sleepd.service"),
    ("framework", "rm-android-boot-success.service"), ("home_ready", "rm-android-ui-ready.service"),
    ("session", "rm-android-sessiond.service"), ("observer", "rm-support-startup-r13.service"),
    // Absent during ordinary tests. A transient lab unit exercises the exact
    // service-error path without disrupting any real Android service.
    ("capture_test", "rm-support-capture-test.service"),
];
#[allow(dead_code)]
pub fn alias(unit: &str) -> &'static str {
    UNITS.iter().find(|(_, u)| *u == unit).map(|(a, _)| *a).unwrap_or("other")
}
pub fn allowed_alias(s: &str) -> bool { s == "other" || s == "kernel" || UNITS.iter().any(|(a, _)| *a == s) }

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LogEntry {
    pub elapsed_ms: u64,
    pub source: String,
    pub component: String,
    pub severity: u8,
    pub message: String,
    pub redactions: u32,
    pub truncated: bool,
}
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct State {
    pub elapsed_ms: u64,
    pub component: String,
    pub load: String,
    pub active: String,
    pub sub: String,
    pub result: String,
    pub exit_code: i32,
    pub exit_status: i32,
    pub pending_job: bool,
    pub restarts: u32,
}
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Dependency {
    pub component: String,
    pub relation: String,
    pub dependency: String,
}
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Probe {
    pub elapsed_ms: u64,
    pub probe: String,
    pub status: String,
}
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct StartupDiagnostics {
    pub schema: u32,
    pub redaction_profile: String,
    pub observer: String,
    pub last_observer_ms: Option<u64>,
    pub observer_records: u64,
    pub observer_sequence_gaps: u64,
    pub logs: Vec<LogEntry>,
    pub states: Vec<State>,
    pub dependencies: Vec<Dependency>,
    pub probes: Vec<Probe>,
    pub omitted_logs: u64,
    pub omitted_states: u64,
    pub omitted_dependencies: u64,
    pub omitted_probes: u64,
    pub rejected_records: u64,
}
impl Default for StartupDiagnostics {
    fn default() -> Self { Self { schema: 1, redaction_profile: crate::redact::PROFILE.into(),
        observer: "not_observed".into(), last_observer_ms: None, observer_records: 0, observer_sequence_gaps: 0, logs: vec![], states: vec![],
        dependencies: vec![], probes: vec![], omitted_logs: 0, omitted_states: 0,
        omitted_dependencies: 0, omitted_probes: 0, rejected_records: 0 } }
}
impl StartupDiagnostics {
    pub fn validate(&self, last: u64) -> bool {
        self.schema == 1 && self.redaction_profile == crate::redact::PROFILE
            && ["not_observed", "running", "stopping", "window_elapsed"].contains(&self.observer.as_str())
            && self.last_observer_ms.is_none_or(|t| t <= last)
            && (self.observer == "not_observed") == self.last_observer_ms.is_none()
            && self.logs.len() <= 8192 && self.states.len() <= 512
            && self.dependencies.len() <= 512 && self.probes.len() <= 256
            && [self.omitted_logs, self.omitted_states, self.omitted_dependencies, self.omitted_probes, self.rejected_records, self.observer_records, self.observer_sequence_gaps].iter().all(|n| *n <= 4_194_304)
            && self.logs.iter().all(|r| r.elapsed_ms <= last && r.severity <= 7
                && ["kernel", "journal", "checkpoint"].contains(&r.source.as_str()) && allowed_alias(&r.component)
                && r.redactions <= 65536 && !r.message.is_empty() && r.message.len() <= crate::redact::MAX_MESSAGE
                && crate::redact::redact(&r.message, &[]).0 == r.message && !r.message.chars().any(char::is_control))
            && self.states.iter().all(|s| s.elapsed_ms <= last && allowed_alias(&s.component)
                && ["loaded", "not-found", "masked", "error", "bad-setting", "unknown"].contains(&s.load.as_str())
                && ["active", "inactive", "failed", "activating", "deactivating", "reloading", "maintenance", "unknown"].contains(&s.active.as_str())
                && ["running", "exited", "dead", "failed", "start", "start-pre", "start-post", "stop", "stop-sigterm", "stop-sigkill", "auto-restart", "listening", "mounted", "mounting", "waiting", "plugged", "unknown"].contains(&s.sub.as_str())
                && ["success", "exit-code", "signal", "core-dump", "watchdog", "timeout", "resources", "protocol", "start-limit-hit", "dependency", "oom-kill", "unknown"].contains(&s.result.as_str())
                && (0..=255).contains(&s.exit_code) && (0..=255).contains(&s.exit_status) && s.restarts <= 65536)
            && self.dependencies.iter().all(|d| allowed_alias(&d.component) && allowed_alias(&d.dependency)
                && ["after", "requires", "wants"].contains(&d.relation.as_str()))
            && self.probes.iter().all(|p| p.elapsed_ms <= last
                && ["units", "jobs", "journal", "kernel_pipe", "mount_root", "mount_home", "mount_runtime", "mount_userdata"].contains(&p.probe.as_str())
                && ["ok", "failed", "timeout", "truncated", "stopping", "absent", "read_only", "read_write"].contains(&p.status.as_str()))
    }
}

pub fn decode(text: &[u8], last: u64, secrets: &[String]) -> StartupDiagnostics {
    const LOG_BUDGET: usize = 2_500_000;
    // Include JSON escaping, field names and final report indentation, not
    // just message bytes. Leave room for facts and every other bounded array.
    fn cost(row: &LogEntry) -> usize { serde_json::to_string_pretty(row).unwrap().len() + 64 }
    let mut d = StartupDiagnostics::default();
    let mut expected_sequence = 0;
    let mut log_bytes = 0;
    let mut fragment: Option<(u64, usize, usize, String)> = None;
    for bytes in text.split(|b| *b == b'\n').filter(|b| !b.is_empty()) {
        let Some((us, severity, s)) = std::str::from_utf8(bytes).ok().and_then(crate::details::timestamp) else { d.rejected_records += 1; continue };
        let ms = us / 1000;
        if ms > last { d.rejected_records += 1; continue; }
        let s = if let Some(raw) = s.strip_prefix("rm_support_seq:") {
            let Some((seq, rest)) = raw.split_once(' ').and_then(|(n, s)| Some((n.parse::<u64>().ok()?, s))) else { d.rejected_records += 1; continue };
            if seq < expected_sequence || seq > 4_194_304 { d.rejected_records += 1; continue; }
            d.observer_sequence_gaps += seq - expected_sequence;
            expected_sequence = seq + 1; d.observer_records += 1;
            rest
        } else { s };
        let assembled;
        let s = if let Some(raw) = s.strip_prefix("rm_support_fragment: ") {
            let mut fields = raw.splitn(4, ' ');
            let header = fields.next().and_then(|s| s.parse::<u64>().ok())
                .zip(fields.next().and_then(|s| s.parse::<usize>().ok()))
                .zip(fields.next().and_then(|s| s.parse::<usize>().ok()))
                .zip(fields.next());
            let Some((((id, index), total), part)) = header else { d.rejected_records += 1; continue };
            if total < 2 || total > 8 || index >= total || part.len() > 750 {
                d.rejected_records += 1; continue;
            }
            if index == 0 {
                if fragment.is_some() { d.rejected_records += 1; }
                fragment = Some((id, 0, total, String::new()));
            }
            let Some((group, next, count, text)) = fragment.as_mut() else { d.rejected_records += 1; continue };
            if *group != id || *next != index || *count != total {
                fragment = None; d.rejected_records += 1; continue;
            }
            text.push_str(part); *next += 1;
            if *next < total { continue; }
            assembled = fragment.take().unwrap().3;
            assembled.as_str()
        } else { s };
        if let Some(marker) = s.strip_prefix("rm_support_observer: ") {
            if ["running", "stopping", "window_elapsed"].contains(&marker) { d.observer = marker.into(); d.last_observer_ms = Some(ms); }
            else { d.rejected_records += 1; }
            continue;
        }
        macro_rules! ingest {
            ($prefix:literal, $ty:ty, $field:ident, $limit:expr, $omitted:ident) => {
                if let Some(raw) = s.strip_prefix($prefix) {
                    if let Ok(row) = serde_json::from_str::<$ty>(raw) {
                        let mut one = StartupDiagnostics::default(); one.$field.push(row.clone());
                        if !one.validate(last) { d.rejected_records += 1; }
                        else if !d.$field.contains(&row) {
                            if d.$field.len() < $limit { d.$field.push(row); } else { d.$omitted += 1; }
                        }
                    } else { d.rejected_records += 1; }
                    continue;
                }
            }
        }
        ingest!("rm_support_state: ", State, states, 512, omitted_states);
        ingest!("rm_support_dep: ", Dependency, dependencies, 512, omitted_dependencies);
        ingest!("rm_support_probe: ", Probe, probes, 256, omitted_probes);
        let row = if let Some(raw) = s.strip_prefix("rm_support_journal: ") {
            let Ok(mut row) = serde_json::from_str::<LogEntry>(raw) else { d.rejected_records += 1; continue };
            let (redacted, n, cut) = crate::redact::redact(&row.message, secrets);
            row.message = redacted; row.redactions = row.redactions.saturating_add(n); row.truncated |= cut;
            row
        } else {
            // Keep actual text, including unknown warnings. Public initcall
            // records remain in the detailed array as well, without hiding logs.
            let (message, redactions, truncated) = crate::redact::redact(s, secrets);
            LogEntry { elapsed_ms: ms, source: "kernel".into(), component: "kernel".into(), severity,
                message, redactions, truncated }
        };
        let mut one = StartupDiagnostics::default(); one.logs.push(row.clone());
        if !one.validate(last) { d.rejected_records += 1; continue; }
        if d.logs.len() < 8192 && log_bytes + cost(&row) <= LOG_BUDGET { log_bytes += cost(&row); d.logs.push(row); }
        else {
            // Preserve severe late failures over earlier routine boot chatter.
            if row.severity <= 4 {
                while (d.logs.len() >= 8192 || log_bytes + cost(&row) > LOG_BUDGET) && d.logs.iter().any(|r| r.severity > 4) {
                    let i = d.logs.iter().position(|r| r.severity > 4).unwrap();
                    log_bytes -= cost(&d.logs.remove(i));
                    d.omitted_logs += 1;
                }
                if d.logs.len() < 8192 && log_bytes + cost(&row) <= LOG_BUDGET { log_bytes += cost(&row); d.logs.push(row); }
                else { d.omitted_logs += 1; }
            } else { d.omitted_logs += 1; }
        }
    }
    if fragment.is_some() { d.rejected_records += 1; }
    d.logs.sort_by_key(|r| r.elapsed_ms);
    d
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn unknown_failure_text_is_retained_and_only_values_are_redacted() {
        let text = b"<3>[    5.123000] Uncatalogued failure opening /home/alice/private/state: Permission denied password=abc123\n";
        let d = decode(text, 6000, &[]);
        assert_eq!(d.logs.len(), 1);
        assert!(d.logs[0].message.contains("Uncatalogued failure opening [private-path]: Permission denied"));
        assert!(!d.logs[0].message.contains("alice"));
        assert!(!d.logs[0].message.contains("abc123"));
        assert_eq!(d.observer, "not_observed");
        assert!(d.validate(6000));
    }
    #[test] fn producer_loss_and_failed_probes_remain_explicit() {
        let probe = Probe { elapsed_ms: 1000, probe: "journal".into(), status: "timeout".into() };
        let text = format!("<6>[    0.900000] rm_support_seq:0 rm_support_observer: running\n<6>[    1.000000] rm_support_seq:3 rm_support_probe: {}\n<6>[    2.000000] rm_support_seq:4 rm_support_observer: stopping\n", serde_json::to_string(&probe).unwrap());
        let d = decode(text.as_bytes(), 2100, &[]);
        assert_eq!(d.observer_sequence_gaps, 2);
        assert_eq!(d.observer_records, 3);
        assert_eq!(d.probes[0].status, "timeout");
        assert_eq!(d.observer, "stopping");
        assert!(d.validate(2100));
    }
    #[test] fn messages_are_bounded_without_silent_truncation() {
        let text = format!("<3>[    1.000000] Failure: {}\n", "x".repeat(2000));
        let d = decode(text.as_bytes(), 1100, &[]);
        assert_eq!(d.logs.len(), 1);
        assert!(d.logs[0].truncated);
        assert!(d.validate(1100));
    }
    #[test] fn invalid_state_and_future_timestamps_cannot_claim_evidence() {
        let d = decode(b"<6>[    1.000000] rm_support_seq:0 rm_support_state: {\"command\":\"private\"}\n<3>[    9.000000] error\n", 2000, &[]);
        assert_eq!(d.rejected_records, 2);
        assert!(d.logs.is_empty() && d.states.is_empty());
    }
    #[test] fn fragmented_messages_reassemble_or_report_incomplete_evidence() {
        let row = LogEntry { elapsed_ms: 500, source: "journal".into(), component: "container".into(),
            severity: 3, message: format!("Uncatalogued failure: {}", "x".repeat(1100)), redactions: 0, truncated: false };
        let wire = format!("rm_support_journal: {}", serde_json::to_string(&row).unwrap());
        let text = format!("<6>[    1.000000] rm_support_seq:0 rm_support_fragment: 0 0 2 {}\n<6>[    1.001000] rm_support_seq:1 rm_support_fragment: 0 1 2 {}\n", &wire[..750], &wire[750..]);
        let d = decode(text.as_bytes(), 2000, &[]);
        assert_eq!(d.logs, vec![row]); assert_eq!(d.rejected_records, 0);
        let d = decode(text.lines().next().unwrap().as_bytes(), 2000, &[]);
        assert_eq!(d.rejected_records, 1); assert!(d.logs.is_empty());
    }
    #[test] fn json_escaping_and_evicted_rows_are_accounted_for() {
        let mut text = String::new();
        for i in 0..5000 { text.push_str(&format!("<6>[    1.000000] {i} {}\n", "\\\"".repeat(120))); }
        for _ in 0..5 { text.push_str(&format!("<3>[    2.000000] Failure {}\n", "y".repeat(1200))); }
        let d = decode(text.as_bytes(), 3000, &[]);
        assert_eq!(d.logs.len() as u64 + d.omitted_logs, 5005);
        assert_eq!(d.logs.iter().filter(|r| r.severity==3).count(),5);
        assert!(serde_json::to_string_pretty(&d).unwrap().len() < 2_510_000);
    }
}
