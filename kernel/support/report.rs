// SPDX-License-Identifier: GPL-3.0-or-later
//! Offline lab reader. No raw kernel messages, paths, command lines, device
//! UUIDs or attempt tokens are serialized. Symbol names come ONLY from the
//! compile-time allowlist of the matching diagnostic kernel's initcalls.
use std::collections::{BTreeMap, BTreeSet};
use std::io::{Read, Write};
mod details;
mod messages;
mod redact;
mod startup;

const PAGE: usize = 4096;
const SIZE: usize = 4 * 1024 * 1024;
const SYMBOLS: &str = include_str!(env!("RM_SUPPORT_INITCALL_SYMBOLS"));
fn u32le(p: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(p[at..at + 4].try_into().unwrap())
}
fn u64le(p: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(p[at..at + 8].try_into().unwrap())
}
fn crc(p: &[u8]) -> u32 {
    let mut c = !0u32;
    for b in p {
        c ^= u32::from(*b);
        for _ in 0..8 { c = (c >> 1) ^ (0xedb88320 & 0u32.wrapping_sub(c & 1)); }
    }
    !c
}
fn sealed(p: &[u8]) -> bool { crc(&p[..PAGE - 4]) == u32le(p, PAGE - 4) }
fn millis(s: &str) -> Option<u64> {
    let (seconds, fraction) = s.trim().split_once('.')?;
    if seconds.is_empty() || fraction.len() != 6 ||
        !seconds.bytes().chain(fraction.bytes()).all(|b| b.is_ascii_digit()) { return None; }
    seconds.parse::<u64>().ok()?.checked_mul(1000)?.checked_add(fraction[..3].parse().ok()?)
}
fn timed(line: &str) -> Option<(u64, &str)> {
    let line = line.strip_prefix('<')?;
    let (priority, rest) = line.split_once('>')?;
    if priority.is_empty() || priority.len() > 3 || !priority.bytes().all(|b| b.is_ascii_digit()) ||
        priority.parse::<u8>().ok()? > 191 { return None; }
    let (time, text) = rest.strip_prefix('[')?.split_once("] ")?;
    Some((millis(time)?, text))
}
fn symbol<'a>(s: &str, allow: &'a BTreeSet<&'a str>) -> Option<&'a str> {
    let candidate = s.split_once('+')?.0;
    allow.get(candidate).copied()
}

fn summarize(bytes: &[u8], token: &str) -> Result<String, &'static str> {
    if bytes.len() != SIZE || token.len() != 32 ||
        !token.bytes().all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b)) {
        return Err("invalid capsule size or attempt token");
    }
    let h = &bytes[..PAGE];
    let nonce: Vec<u8> = (0..32).step_by(2)
        .map(|i| u8::from_str_radix(&token[i..i + 2], 16).unwrap()).collect();
    if &h[..8] != b"RMKRARM1" || !sealed(h) || u32le(h, 8) != 1 ||
        u32le(h, 12) & !1 != 0 || !matches!(u32le(h, 16), 2 | 3) ||
        h[56..72] != nonce || nonce.iter().all(|b| *b == 0) ||
        h[20..24].iter().chain(h[72..PAGE - 4].iter()).any(|b| *b != 0) {
        return Err("capsule identity or header integrity check failed");
    }
    let mut frames = 0;
    let mut complete = false;
    let mut torn = false;
    let mut lost = false;
    let mut last_ms = 0;
    let mut text = Vec::new();
    for (index, p) in bytes.chunks_exact(PAGE).enumerate().skip(1) {
        if p.iter().all(|b| *b == 0) { break; }
        let flags = u32le(p, 12);
        let len = u32le(p, 40) as usize;
        if &p[..8] != b"RMKRLOG1" || !sealed(p) || u32le(p, 8) as usize != index ||
            flags & !7 != 0 || p[24..40] != nonce || len > PAGE - 68 ||
            p[44..64].iter().any(|b| *b != 0) ||
            (index == 1 && (flags != 1 || len != 0)) ||
            (index > 1 && flags & 1 != 0) || u64le(p, 16) < last_ms {
            torn = true; break;
        }
        frames += 1;
        lost |= flags & 4 != 0;
        last_ms = u64le(p, 16);
        text.extend_from_slice(&p[64..64 + len]);
        if flags & 2 != 0 { complete = true; break; }
    }
    let allow: BTreeSet<_> = SYMBOLS.lines().filter(|name| !name.is_empty() &&
        name.len() <= 128 && name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')).collect();
    let mut events = BTreeMap::<&str, u64>::new();
    let mut pending = BTreeSet::new();
    let mut last_started = None;
    let mut last_finished = None;
    let mut started = 0;
    let mut finished = 0;
    let mut nonzero = 0;
    let mut fit = "not_observed";
    let mut reboot_requested = false;
    let mut revision = "r10";
    for line in text.split(|b| *b == b'\n') {
        if line.len() > 2048 { continue; }
        let Ok(line) = std::str::from_utf8(line) else { continue };
        let Some((ms, line)) = timed(line) else { continue };
        if ms > last_ms { continue; }
        reboot_requested |= line == "rm_support: reboot_requested";
        if line == "rm_support: recorder_revision=r13; window_seconds=600" { revision = "r13"; }
        let event = if line.starts_with("Booting Linux on physical CPU") { Some("kernel_entry") }
            else if line.starts_with("Linux version ") { Some("kernel_started") }
            else if line.starts_with("OF: fdt: Machine model:") || line.starts_with("Machine model:") { Some("device_tree_ready") }
            else if line.starts_with("Memory:") { Some("memory_ready") }
            else if line.starts_with("mmcblk0:") { Some("emmc_ready") }
            else if line.starts_with("VFS: Mounted root ") { Some("root_filesystem_mounted") }
            else if line == "rm_support: storage_ready; pre_storage_retention=unavailable" { Some("retained_storage_ready") }
            else if line == "rm_support: before_userspace" { Some("before_userspace") }
            else if line == "rm_support: controlled_failure_before_userspace" { Some("controlled_failure_before_userspace") }
            else if line.starts_with("Run /sbin/init as init process") { Some("init_exec_requested") }
            else if line.starts_with("systemd[1]: systemd ") { Some("systemd_started") }
            else if line.starts_with("Kernel panic - not syncing:") { Some("kernel_panic") }
            else { None };
        if let Some(event) = event { events.entry(event).or_insert(ms); }
        if let Some(value) = line.strip_prefix("rm_support: actual_fit=") {
            fit = match value {
                "ferrari_rev_c" => "ferrari_rev_c", "ferrari_rev_d" => "ferrari_rev_d",
                "ferrari_rev_e" => "ferrari_rev_e", "ferrari_rev_f" => "ferrari_rev_f",
                "chiappa_rev_f" => "chiappa_rev_f", "chiappa_rev_g" => "chiappa_rev_g",
                "chiappa_rev_h" => "chiappa_rev_h", "chiappa_rev_i" => "chiappa_rev_i",
                "chiappa_rev_j" => "chiappa_rev_j", "chiappa_rev_k" => "chiappa_rev_k",
                _ => fit,
            };
        }
        if let Some(name) = line.strip_prefix("calling  ").and_then(|s| symbol(s, &allow)) {
            started += 1; last_started = Some(name); pending.insert(name);
        }
        if let Some(s) = line.strip_prefix("initcall ") {
            if let (Some(name), Some((_, result))) = (symbol(s, &allow), s.split_once(" returned ")) {
                if let Some((status, _)) = result.split_once(" after ") {
                    if let Ok(status) = status.parse::<i32>() {
                        finished += 1; nonzero += usize::from(status != 0);
                        last_finished = Some(name); pending.remove(name);
                    }
                }
            }
        }
    }
    let status = if complete { "complete" } else if frames > 0 { "partial" }
        else if torn { "torn_claim" } else { "armed_no_capture" };
    let stop_reason = if complete && u32le(h, 12) & 1 != 0 { "controlled_test" }
        else if complete && reboot_requested { "reboot_flush_completed" }
        else if complete { "recording_window_elapsed" }
        else if frames == 1023 { "capacity_limit" }
        else if torn { "invalid_tail" }
        else if frames == 0 { "not_claimed" } else { "unknown" };
    let details = details::summarize(&text, last_ms, stop_reason, &allow);
    let startup = serde_json::to_string(&startup::decode(&text, last_ms, &redact::device_values()))
        .map_err(|_| "startup evidence encoding failed")?;
    // Every string interpolated below is a literal or a compile-time public
    // symbol validated as an identifier. No tablet-provided text is escaped
    // into JSON as a fallback, including error messages.
    let quoted = |value: Option<&str>| value.map(|s| format!("\"{s}\"")).unwrap_or("null".into());
    let pending_json = pending.iter().take(16).map(|s| format!("\"{s}\"")).collect::<Vec<_>>().join(", ");
    let mut timeline: Vec<_> = events.iter().collect();
    timeline.sort_by_key(|(event, ms)| (**ms, **event));
    let timeline = timeline.iter().map(|(event, ms)|
        format!("    {{\"elapsed_ms\": {ms}, \"event\": \"{event}\"}}"))
        .collect::<Vec<_>>().join(",\n");
    Ok(format!("{{\n  \"schema\": \"rm-kernel-lab-1\",\n  \"capture_status\": \"{status}\",\n  \"frames\": {frames},\n  \"trailing_invalid\": {torn},\n  \"printk_records_lost\": {lost},\n  \"last_durable_ms\": {last_ms},\n  \"pre_emmc_retention\": \"unavailable\",\n  \"fit_config\": \"{fit}\",\n  \"initcalls_started\": {started},\n  \"initcalls_finished\": {finished},\n  \"initcalls_nonzero\": {nonzero},\n  \"last_initcall_started\": {},\n  \"last_initcall_finished\": {},\n  \"pending_initcall_count\": {},\n  \"pending_initcalls\": [{pending_json}],\n  \"boot_log\": [\n{timeline}\n  ]\n}}\n",
        quoted(last_started), quoted(last_finished), pending.len())
        .replacen("\n  \"schema\":", &format!("\n  \"recorder_revision\": \"{revision}\",\n  \"startup_diagnostics\": {startup},\n  \"kernel_diagnostics\": {details},\n  \"schema\":"), 1))
}

fn main() -> Result<(), &'static str> {
    let args: Vec<_> = std::env::args().collect();
    if args.len() != 4 { return Err("usage: report CAPSULE EXPECTED_TOKEN NEW_REPORT_JSON"); }
    let mut bytes = Vec::new();
    let input: Box<dyn Read> = if args[1] == "-" { Box::new(std::io::stdin()) }
        else { Box::new(std::fs::File::open(&args[1]).map_err(|_| "cannot open capsule")?) };
    input.take(SIZE as u64 + 1).read_to_end(&mut bytes).map_err(|_| "cannot read capsule")?;
    let report = summarize(&bytes, &args[2])?;
    if args[3] == "-" {
        std::io::stdout().write_all(report.as_bytes()).map_err(|_| "cannot emit report")?;
        return Ok(());
    }
    let mut options = std::fs::OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)] {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut output = options.open(&args[3]).map_err(|_| "report already exists or cannot be created")?;
    output.write_all(report.as_bytes()).and_then(|_| output.sync_all()).map_err(|_| "cannot save report")?;
    println!("{report}");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn timestamps_are_strict() {
        assert_eq!(millis("    0.209226"), Some(209));
        assert_eq!(millis("-1.000000"), None);
        assert_eq!(millis("1.2"), None);
        assert_eq!(timed("private content"), None);
    }
    #[test] fn arbitrary_symbols_never_pass() {
        let allow = BTreeSet::from(["known_init"]);
        assert_eq!(symbol("known_init+0x0/0x4 @ 1", &allow), Some("known_init"));
        assert_eq!(symbol("PRIVATE_USER+0x0/0x4", &allow), None);
        assert_eq!(symbol("/home/private+0x0", &allow), None);
    }
    #[test] fn invalid_capsules_are_rejected() {
        assert!(summarize(&[0; 10], &"ab".repeat(16)).is_err());
        assert!(summarize(&vec![0; SIZE], &"ab".repeat(16)).is_err());
    }
    fn seal(page: &mut [u8]) {
        let checksum = crc(&page[..PAGE - 4]);
        page[PAGE - 4..].copy_from_slice(&checksum.to_le_bytes());
    }
    fn fixture(payload: &[u8]) -> Vec<u8> {
        let mut bytes = vec![0; SIZE];
        let h = &mut bytes[..PAGE];
        h[..8].copy_from_slice(b"RMKRARM1");
        h[8] = 1; h[16] = 3; h[56..72].fill(0xab); seal(h);
        for index in 1..=2 {
            let p = &mut bytes[index * PAGE..(index + 1) * PAGE];
            p[..8].copy_from_slice(b"RMKRLOG1");
            p[8] = index as u8; p[12] = index as u8;
            p[16..24].copy_from_slice(&1000u64.to_le_bytes());
            p[24..40].fill(0xab);
            if index == 2 {
                p[40..44].copy_from_slice(&(payload.len() as u32).to_le_bytes());
                p[64..64 + payload.len()].copy_from_slice(payload);
            }
            seal(p);
        }
        bytes
    }
    #[test] fn valid_messages_are_normalized_and_private_text_is_dropped() {
        let payload = b"<6>[    0.000000] Linux version private-build-name\n<6>[    0.209226] rm_support: storage_ready; pre_storage_retention=unavailable\n<6>[    0.210000] Kernel command line: secret=PRIVATE_TOKEN /home/PRIVATE_USER\n<6>[    0.211000] calling  PRIVATE_USER+0x0/0x4 @ 1\n<30>[    0.300000] systemd[1]: systemd 256 running on PRIVATE_HOST\n";
        let report = summarize(&fixture(payload), &"ab".repeat(16)).unwrap();
        assert!(report.contains("\"capture_status\": \"complete\""));
        assert!(report.contains("retained_storage_ready"));
        assert!(report.contains("systemd_started"));
        // r13 preserves the actual entry, including unclassified public
        // symbols. Sensitive paths, labelled tokens and hostnames are replaced.
        for private in ["/home/PRIVATE_USER", "secret=PRIVATE_TOKEN", "running on PRIVATE_HOST"] {
            assert!(!report.contains(private));
        }
        assert!(report.contains("Kernel command line:"));
    }
    #[test] fn torn_writes_and_other_attempts_are_not_accepted() {
        let mut bytes = fixture(b"<6>[    0.000000] Linux version test\n");
        assert!(summarize(&bytes, &"cd".repeat(16)).is_err());
        bytes[2 * PAGE + 100] ^= 1;
        let report = summarize(&bytes, &"ab".repeat(16)).unwrap();
        assert!(report.contains("\"capture_status\": \"partial\""));
        assert!(report.contains("\"trailing_invalid\": true"));
        assert!(!report.contains("kernel_started"));
        let p = &mut bytes[PAGE..2 * PAGE];
        p[12] = 0; seal(p);
        assert!(summarize(&bytes, &"ab".repeat(16)).unwrap().contains("torn_claim"));
    }
}
