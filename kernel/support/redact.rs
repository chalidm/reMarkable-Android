// SPDX-License-Identifier: GPL-3.0-or-later
//! Targeted replacement, not message classification/deletion. The same rules
//! run before retaining journal text and again before any log leaves the tablet.
use regex::Regex;
use std::sync::OnceLock;

pub const PROFILE: &str = "boot-redaction-r13";
pub const MAX_MESSAGE: usize = 1536;
#[allow(dead_code)]
pub fn rules_json() -> String {
    serde_json::to_string(&rules().iter().map(|(r, replacement)| (r.as_str(), *replacement)).collect::<Vec<_>>()).unwrap()
}

fn rules() -> &'static Vec<(Regex, &'static str)> {
    static RULES: OnceLock<Vec<(Regex, &'static str)>> = OnceLock::new();
    RULES.get_or_init(|| [
        // Quoted and unquoted assignments; retain the key and replace its value.
        (r#"(?i)\b(password|passwd|passphrase|psk|secret|token|access_token|refresh_token|authorization|cookie|ssid|serial(?:[ _-]?number)?|hostname|machine[-_]id|boot[-_]id|username|account|email)(\s*[:=]\s*)(?:\"[^\"]*\"|'[^']*'|[^\s,;]+)"#, "$1$2[redacted]"),
        (r#"(?i)\b(?:bearer|basic)\s+[a-z0-9+/=_\-.]+"#, "[authorization]"),
        (r#"\b[a-zA-Z][a-zA-Z0-9+.-]*://[^\s<>\"']+"#, "[url]"),
        (r#"\b[A-Za-z0-9.!#$%&'*+/=?^_`{|}~-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b"#, "[email]"),
        (r"(?i)\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b", "[uuid]"),
        (r"(?i)\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b", "[mac]"),
        (r"\b(?:[0-9]{1,3}\.){3}[0-9]{1,3}\b", "[ip]"),
        (r"(?i)(?:\b(?:[0-9a-f]{1,4}:){7}[0-9a-f]{1,4}\b|\b[0-9a-f]{1,4}(?::[0-9a-f]{1,4})*::[0-9a-f:]*|::[0-9a-f:]+)(?:%[a-zA-Z0-9_.-]+)?", "[ip]"),
        (r"(?i)\b[0-9a-f]{24,}\b", "[identifier]"),
        // Quoted private paths may contain spaces; redact the whole value.
        (r#"\"/(?:home|root|data|tmp|run|media|mnt|var/lib|var/log|etc/remarkable|etc/NetworkManager)(?:/[^\"]*)?\""#, "\"[private-path]\""),
        (r#"'/(?:home|root|data|tmp|run|media|mnt|var/lib|var/log|etc/remarkable|etc/NetworkManager)(?:/[^']*)?'"#, "'[private-path]'"),
        (r#"/(?:home|root|data|tmp|run|var/lib)/[^\s\"'<>:,;)]*/(redroid-rootfs\.squashfs|remarkable-android-overlay\.squashfs|android-data\.ext4|runtime-prepare\.lock|ui-ready|boot-success)\b"#, "[private-path]/$1"),
        (r#"/(?:home|root|data|tmp|media|mnt)\b(?:/[^\s\"'<>:,;)]*)?"#, "[private-path]"),
        // App data, connection profiles and runtime instance paths are private.
        (r#"/(?:run|var/lib|var/log|etc/remarkable|etc/NetworkManager)\b(?:/[^\s\"'<>:,;)]*)?"#, "[state-path]"),
        (r"(?i)\b(?:setting|set|changed|changing) (?:the )?(?:host name|hostname) (?:to )?[^\s,;]+", "Setting hostname to [redacted]"),
        (r#"(?i)\b(Detected hostname|running on)\s+(?:\"[^\"]*\"|'[^']*'|[^\s,;]+)"#, "$1 [redacted]"),
        (r#"(?i)\b(hostname (?:set|changed) to)\s+(?:\"[^\"]*\"|'[^']*'|[^\s,;]+)"#, "$1 [redacted]"),
    ].into_iter().map(|(p, replacement)| (Regex::new(p).expect("fixed redaction rule"), replacement)).collect())
}

pub fn redact(input: &str, secrets: &[String]) -> (String, u32, bool) {
    let mut text: String = input.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
    let mut changes = 0;
    for secret in secrets.iter().filter(|s| s.len() >= 4 && s.len() <= 512) {
        let count = text.matches(secret.as_str()).count();
        if count > 0 { changes += count as u32; text = text.replace(secret.as_str(), "[device-value]"); }
    }
    for (pattern, replacement) in rules() {
        let count = pattern.find_iter(&text).filter(|m| !m.as_str().ends_with("[redacted]")).count();
        if count > 0 {
            changes += count as u32;
            text = pattern.replace_all(&text, *replacement).into_owned();
        }
    }
    let truncated = text.len() > MAX_MESSAGE;
    if truncated {
        let mut end = MAX_MESSAGE;
        while !text.is_char_boundary(end) { end -= 1; }
        text.truncate(end);
    }
    (text, changes, truncated)
}

#[allow(dead_code)]
pub fn device_values() -> Vec<String> {
    let mut values = Vec::new();
    for path in ["/proc/sys/kernel/hostname", "/etc/machine-id", "/proc/sys/kernel/random/boot_id",
        "/sys/class/block/mmcblk0/device/cid", "/sys/firmware/devicetree/base/serial-number"] {
        if let Ok(s) = std::fs::read_to_string(path) {
            let s = s.trim_matches(|c: char| c.is_whitespace() || c == '\0');
            if (4..=512).contains(&s.len()) { values.push(s.to_string()); }
        }
    }
    values.sort_by_key(|v| std::cmp::Reverse(v.len()));
    values.dedup();
    values
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn keeps_failure_while_replacing_sensitive_values() {
        let (s, n, _) = redact("homecryptor: failed opening /home/alice/private/notes: Permission denied; password='secret word' serial=ABC123 token=secret-token", &[]);
        assert!(s.contains("homecryptor: failed opening [private-path]: Permission denied"));
        for value in ["alice", "notes", "secret word", "ABC123", "secret-token"] { assert!(!s.contains(value)); }
        assert!(n >= 4);
    }
    #[test] fn retains_public_kernel_evidence() {
        let input = "imx93-pinctrl 443c0000.pinctrl: probe failed: -22; /dev/mmcblk0p2 I/O error";
        assert_eq!(redact(input, &[]).0, input);
        let path = "/usr/lib/remarkable-android/runtime-prepare /usr/lib/rootfs-helper";
        assert_eq!(redact(path, &[]).0, path);
        let (s, _, _) = redact("cannot open '/home/alice/My private notes': Permission denied", &[]);
        assert_eq!(s, "cannot open '[private-path]': Permission denied");
    }
    #[test] fn identifiers_and_known_values_are_replaced() {
        let s = redact("my-tablet aa:bb:cc:dd:ee:ff 192.168.1.3 fe80::1234:abcd alice@example.org https://a.example/x?q=secret 42ca2ad1-dae2-4b88-8174-a3b51fed12fe", &["my-tablet".into()]).0;
        for v in ["my-tablet", "aa:bb", "192.168", "1234:abcd", "alice@", "q=secret", "42ca2ad1"] { assert!(!s.contains(v), "{s}"); }
    }
    #[test] fn redaction_is_idempotent_and_unicode_is_bounded() {
        let s = redact("password=hello /home/a/file serial=ABC123", &[]).0;
        assert_eq!(redact(&s, &[]).0, s);
        let (s, _, truncated) = redact(&"€".repeat(1000), &[]);
        assert!(truncated && s.len() <= MAX_MESSAGE);
    }
}
