// SPDX-License-Identifier: GPL-3.0-or-later
//! Optional early userspace producer. Only the independent kernel writes the
//! capsule. No SSH, /home, network or writable-root dependency.
mod redact;
#[allow(dead_code)] mod startup { include!(concat!(env!("OUT_DIR"), "/startup_model.rs")); }
use startup::{Dependency, LogEntry, Probe, State, UNITS};
use std::{collections::{BTreeMap, BTreeSet}, fs::OpenOptions, io::{Read, Write},
    process::{Command, Stdio}, sync::{atomic::{AtomicBool, AtomicU64, Ordering}, mpsc}, thread,
    time::{Duration, Instant}};
static STOP: AtomicBool = AtomicBool::new(false);
static SEQUENCE: AtomicU64 = AtomicU64::new(0);
extern "C" fn stopping(_: libc::c_int) { STOP.store(true, Ordering::Relaxed); }
fn uptime() -> u64 {
    std::fs::read_to_string("/proc/uptime").ok().and_then(|s| s.split_whitespace().next()?.parse::<f64>().ok())
        .filter(|v| v.is_finite() && *v >= 0.).map(|v| (v * 1000.) as u64).unwrap_or(0)
}
fn emit(kind: &str, value: &impl serde::Serialize) {
    if let Ok(json) = serde_json::to_string(value) { emit_raw(&format!("rm_support_{kind}: {json}")); }
}
fn emit_raw(s: &str) {
    // This kernel accepts only 1024 bytes per /dev/kmsg write. Fragment the
    // wire record, not the message: the offline reader reassembles it exactly.
    let mut chunks = Vec::new();
    let mut rest = s;
    while !rest.is_empty() {
        let mut end = rest.len().min(750);
        while !rest.is_char_boundary(end) { end -= 1; }
        chunks.push(&rest[..end]); rest = &rest[end..];
    }
    let first = SEQUENCE.fetch_add(chunks.len() as u64, Ordering::Relaxed);
    for (i, part) in chunks.iter().enumerate() {
        let seq = first + i as u64;
        let payload = if chunks.len() == 1 { (*part).to_owned() }
            else { format!("rm_support_fragment: {first} {i} {} {part}", chunks.len()) };
        if let Ok(mut f) = OpenOptions::new().write(true).open("/dev/kmsg") {
            let _ = f.write_all(format!("<6>rm_support_seq:{seq} {payload}\n").as_bytes());
        }
    }
}
fn run(program: &str, args: &[String], limit: usize) -> (String, &'static str) {
    let mut command = Command::new(program);
    command.args(args).env("LC_ALL", "C").env("SYSTEMD_COLORS", "0").env("SYSTEMD_PAGER", "cat")
        .stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null());
    let Ok(mut child) = command.spawn() else { return (String::new(), "failed") };
    let stdout = child.stdout.take().unwrap();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || { let mut bytes = Vec::new(); let _ = stdout.take(limit as u64 + 1).read_to_end(&mut bytes); let _ = tx.send(bytes); });
    let deadline = Instant::now() + Duration::from_secs(5);
    let mut received = None;
    loop {
        if let Ok(bytes) = rx.try_recv() {
            let too_big = bytes.len() > limit;
            if too_big { let _ = child.kill(); }
            received = Some(bytes);
        }
        if let Some(bytes) = &received {
            if let Ok(Some(status)) = child.try_wait() {
                return (String::from_utf8_lossy(&bytes[..bytes.len().min(limit)]).into_owned(),
                    if bytes.len() > limit { "truncated" } else if status.success() { "ok" } else { "failed" });
            }
        }
        if Instant::now() >= deadline {
            let _ = child.kill(); let _ = child.try_wait(); return (String::new(), "timeout");
        }
        if STOP.load(Ordering::Relaxed) && program == "/usr/bin/systemctl" {
            let _ = child.kill(); let _ = child.try_wait(); return (String::new(), "stopping");
        }
        thread::sleep(Duration::from_millis(10));
    }
}
fn bounded(value: &str, allowed: &[&str]) -> String {
    if allowed.contains(&value) { value.into() } else { "unknown".into() }
}
fn integer(value: Option<&&str>) -> i32 { value.and_then(|v| v.parse().ok()).filter(|v| (0..=255).contains(v)).unwrap_or(0) }
fn preparation_result(raw: &str) -> String {
    // ExecStartPre also contains argv/environment-like configuration. We
    // need the executable and its observed outcome, never the arguments.
    raw.split(';').filter_map(|field| {
        let field = field.trim().trim_start_matches("{ ").trim_start_matches("} { ");
        if let Some(path) = field.strip_prefix("path=") { return Some(format!("program={}", redact::redact(path, &[]).0)); }
        if let Some(code) = field.strip_prefix("code=") {
            return Some(format!("code={}", bounded(code.trim(), &["exited", "killed", "dumped", "(null)"])));
        }
        if let Some(status) = field.strip_prefix("status=").and_then(|s| s.trim().split(|c: char| !c.is_ascii_digit()).next()).and_then(|s| s.parse::<u32>().ok()) {
            return Some(format!("status={status}"));
        }
        None
    }).collect::<Vec<_>>().join(" ")
}
struct Observer { seen_states: BTreeMap<String, String>, seen_deps: BTreeSet<String>,
    seen_probes: BTreeMap<String, String>, cursor: Option<String>, secrets: Vec<String>, last_jobs: String }
impl Observer {
    fn probe(&mut self, probe: &str, status: &str) {
        if self.seen_probes.get(probe).is_some_and(|old| old == status) { return; }
        self.seen_probes.insert(probe.into(), status.into());
        emit("probe", &Probe { elapsed_ms: uptime(), probe: probe.into(), status: status.into() });
    }
    fn log(&self, ms: u64, component: &str, source: &str, severity: u8, message: &str) {
        let (message, redactions, truncated) = redact::redact(message, &self.secrets);
        let mut entry = LogEntry { elapsed_ms: ms, source: source.into(), component: component.into(),
            severity, message, redactions, truncated };
        while serde_json::to_string(&entry).unwrap().len() > 1850 {
            entry.message.pop(); entry.truncated = true;
        }
        emit("journal", &entry);
    }
    fn units(&mut self) {
        let mut args = vec!["show".into(), "--no-pager".into(),
            "--property=Id,LoadState,ActiveState,SubState,Result,ExecMainCode,ExecMainStatus,Job,NRestarts,After,Requires,Wants,ExecStartPre,ConditionResult,AssertResult,MainPID,ControlPID".into()];
        args.extend(UNITS.iter().map(|(_, u)| u.to_string()));
        let (out, status) = run("/usr/bin/systemctl", &args, 131072);
        self.probe("units", status);
        if status == "stopping" { return; }
        for block in out.split("\n\n") {
            let fields: BTreeMap<_, _> = block.lines().filter_map(|l| l.split_once('=')).collect();
            let Some(id) = fields.get("Id") else { continue };
            let component = startup::alias(id);
            if component == "other" { continue; }
            let get = |key| fields.get(key).copied().unwrap_or("");
            let mut state = State { elapsed_ms: 0, component: component.into(),
                load: bounded(get("LoadState"), &["loaded", "not-found", "masked", "error", "bad-setting"]),
                active: bounded(get("ActiveState"), &["active", "inactive", "failed", "activating", "deactivating", "reloading", "maintenance"]),
                sub: bounded(get("SubState"), &["running", "exited", "dead", "failed", "start", "start-pre", "start-post", "stop", "stop-sigterm", "stop-sigkill", "auto-restart", "listening", "mounted", "mounting", "waiting", "plugged"]),
                result: bounded(get("Result"), &["success", "exit-code", "signal", "core-dump", "watchdog", "timeout", "resources", "protocol", "start-limit-hit", "dependency", "oom-kill"]),
                exit_code: integer(fields.get("ExecMainCode")), exit_status: integer(fields.get("ExecMainStatus")),
                pending_job: !["", "0"].contains(&get("Job")),
                restarts: get("NRestarts").parse::<u32>().unwrap_or(0).min(65536) };
            let signature = serde_json::to_string(&state).unwrap();
            if self.seen_states.get(component) != Some(&signature) {
                self.seen_states.insert(component.into(), signature);
                state.elapsed_ms = uptime(); emit("state", &state);
                self.log(uptime(), component, "checkpoint", 6, &format!(
                    "ConditionResult={} AssertResult={} ExecStartPre outcomes: {} (arguments excluded)",
                    bounded(get("ConditionResult"), &["yes", "no"]), bounded(get("AssertResult"), &["yes", "no"]),
                    preparation_result(&block.lines().filter_map(|l| l.strip_prefix("ExecStartPre=")).collect::<Vec<_>>().join(" ; "))));
            }
            for role in ["MainPID", "ControlPID"] {
                if let Ok(pid) = get(role).parse::<u32>() {
                    if pid > 0 {
                        if let Ok(wait) = std::fs::read_to_string(format!("/proc/{pid}/wchan")) {
                            let wait = wait.trim();
                            if wait.len() <= 128 && wait.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') {
                                let signature = format!("{role} wait={wait}");
                                let key = format!("{component}-{role}");
                                if self.seen_states.get(&key) != Some(&signature) {
                                    self.log(uptime(), component, "checkpoint", 6, &signature);
                                    self.seen_states.insert(key, signature);
                                }
                            }
                        }
                    }
                }
            }
            for (key, relation) in [("After", "after"), ("Requires", "requires"), ("Wants", "wants")] {
                let signature = format!("{component} {relation} {}", get(key));
                if self.seen_deps.insert(signature.clone()) {
                    self.log(uptime(), component, "checkpoint", 6, &signature);
                    for unit in get(key).split_whitespace() {
                        emit("dep", &Dependency { component: component.into(), relation: relation.into(), dependency: startup::alias(unit).into() });
                    }
                }
            }
        }
        let (jobs, status) = run("/usr/bin/systemctl", &["list-jobs".into(), "--no-pager".into(), "--no-legend".into(), "--plain".into(), "--full".into()], 65536);
        self.probe("jobs", status);
        if self.last_jobs != jobs {
            for line in jobs.lines() { self.log(uptime(), "init", "checkpoint", 6, &format!("pending job: {line}")); }
            if jobs.is_empty() { self.log(uptime(), "init", "checkpoint", 6, "No pending systemd jobs"); }
            self.last_jobs = jobs;
        }
    }
    fn mounts(&mut self) {
        let Ok(mounts) = std::fs::read_to_string("/proc/self/mountinfo") else {
            for name in ["mount_root", "mount_home", "mount_runtime", "mount_userdata"] { self.probe(name, "failed"); } return;
        };
        for (probe, path) in [("mount_root", "/"), ("mount_home", "/home"),
            ("mount_runtime", "/var/lib/remarkable-android/rootfs"),
            ("mount_userdata", "/var/lib/remarkable-android/data")] {
            let mut state = "absent";
            let path = std::fs::canonicalize(path).ok().and_then(|p| p.into_os_string().into_string().ok()).unwrap_or(path.into());
            for line in mounts.lines() {
                let fields: Vec<_> = line.split_whitespace().collect();
                if fields.get(4) == Some(&path.as_str()) { state = if fields.get(5).is_some_and(|s| s.split(',').any(|o| o == "rw")) { "read_write" } else { "read_only" }; }
            }
            self.probe(probe, state);
        }
    }
    fn journal(&mut self) {
        let mut args = vec!["-b".into(), "--no-pager".into(), "-o".into(), "json".into(),
            "--output-fields=__CURSOR,__MONOTONIC_TIMESTAMP,PRIORITY,_SYSTEMD_UNIT,UNIT,MESSAGE".into()];
        if let Some(cursor) = &self.cursor { args.push(format!("--after-cursor={cursor}")); }
        // Host startup only. No notebook application or Android app logcat.
        args.push("_PID=1".into());
        for (_, unit) in UNITS.iter().filter(|(a, u)| *a != "observer" && u.ends_with(".service")) {
            args.push("+".into()); args.push(format!("_SYSTEMD_UNIT={unit}"));
        }
        let (out, status) = run("/usr/bin/journalctl", &args, 262144);
        self.probe("journal", status);
        for line in out.lines() {
            let Ok(row) = serde_json::from_str::<serde_json::Value>(line) else { self.probe("journal", "truncated"); continue };
            if let Some(cursor) = row["__CURSOR"].as_str().filter(|s| s.len() < 512) { self.cursor = Some(cursor.into()); }
            let message = row["MESSAGE"].as_str().unwrap_or("[binary or non-text journal message]");
            let component = row["UNIT"].as_str().or(row["_SYSTEMD_UNIT"].as_str()).map(startup::alias).unwrap_or("other");
            let Some(us) = row["__MONOTONIC_TIMESTAMP"].as_str().and_then(|s| s.parse::<u64>().ok()) else { self.probe("journal", "failed"); continue };
            self.log(us / 1000, component, "journal",
                row["PRIORITY"].as_str().and_then(|v| v.parse().ok()).filter(|n| *n <= 7).unwrap_or(6), message);
        }
    }
}
fn main() {
    if !std::path::Path::new("/etc/remarkable-android/device.env").is_file() { return; }
    unsafe { libc::signal(libc::SIGTERM, stopping as *const () as usize); libc::signal(libc::SIGINT, stopping as *const () as usize); }
    emit_raw("rm_support_observer: running");
    let mut observer = Observer { seen_states: BTreeMap::new(), seen_deps: BTreeSet::new(),
        seen_probes: BTreeMap::new(), cursor: None, secrets: redact::device_values(), last_jobs: "unobserved".into() };
    let pipe_ok = std::fs::write("/proc/sys/kernel/printk_devkmsg", b"on\n").is_ok()
        && std::fs::read_to_string("/proc/sys/kernel/printk_devkmsg").is_ok_and(|s| s.trim() == "on");
    observer.probe("kernel_pipe", if pipe_ok { "ok" } else { "failed" });
    while uptime() < 590000 && !STOP.load(Ordering::Relaxed) {
        observer.mounts(); observer.units(); observer.journal();
        emit_raw("rm_support_observer: running");
        let until = Instant::now() + Duration::from_secs(2);
        while Instant::now() < until && !STOP.load(Ordering::Relaxed) { thread::sleep(Duration::from_millis(100)); }
    }
    observer.journal();
    emit_raw(if STOP.load(Ordering::Relaxed) { "rm_support_observer: stopping" } else { "rm_support_observer: window_elapsed" });
}

#[cfg(test)] mod tests {
    #[test] fn preparation_outcome_never_copies_arguments_or_timestamps() {
        let s = super::preparation_result("{ path=/usr/lib/remarkable-android/runtime-prepare ; argv[]=/usr/bin/tool SECRET_POSITIONAL_ARGUMENT ; start_time=[PRIVATE_TIME] ; pid=123 ; code=exited ; status=42/FAILURE ; }");
        assert!(s.contains("program=/usr/lib/remarkable-android/runtime-prepare") && s.contains("code=exited status=42"));
        for value in ["SECRET", "PRIVATE", "argv", "123"] { assert!(!s.contains(value)); }
        assert_eq!(super::preparation_result("{ path=/bin/bash ; code=exited ; status=42 }"), "program=/bin/bash code=exited status=42");
    }
}
