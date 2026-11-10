// SPDX-License-Identifier: GPL-3.0-or-later
//! Local private-corpus audit: never prints original text or identifiers.
mod redact;
use std::io::{self, BufRead};
fn main() {
    if std::env::args().nth(1).as_deref() == Some("--rules") { println!("{}", redact::rules_json()); return; }
    let secrets = redact::device_values();
    let (mut rows, mut changed, mut replacements, mut truncated) = (0, 0, 0, 0);
    for line in io::stdin().lock().lines().map_while(Result::ok) {
        let Ok(row) = serde_json::from_str::<serde_json::Value>(&line) else { continue };
        let Some(message) = row["MESSAGE"].as_str() else { continue };
        let (_, n, cut) = redact::redact(message, &secrets);
        rows += 1; changed += u64::from(n > 0); replacements += n as u64; truncated += u64::from(cut);
    }
    println!("profile={} entries={rows} redacted_entries={changed} replacements={replacements} long_entries={truncated}", redact::PROFILE);
}
