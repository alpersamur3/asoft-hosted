//! `oneios-tool log redact`: rewrite a pulled log bundle (`xnuhost.log`, `ioslog.txt`, `session-logs/`) so it can go
//! on a public GitHub issue: every known identifier becomes a stable placeholder — the first IMEI seen `[imei:1]`,
//! a different one `[imei:2]`, the same value always the same token — so a redacted bundle stays
//! cross-referenceable. `--check` rescans the output and fails with `file:line` for anything that survived.
//!
//! Redaction is pattern- and context-based: it covers the standard identifiers (IMEI and IMEISV, ICCID, MAC, UDID,
//! ECID, serial, MLB, MEID, IMSI, email, public IPv4, E.164 phone numbers) and every value a known identity key
//! introduces (`SerialNumber:`, `identity-mlb=`, `WiFiAddress:`, ...), but it is not a cryptographic guarantee —
//! read the manifest and grep the output before attaching it anywhere public. Values are never written anywhere:
//! the manifest holds counts only.
//!
//! The passes, in order (nothing is redacted inside a token an earlier pass wrote, and a token's `[` ends a context
//! value run, so no double redaction):
//! 1. whole-token patterns, most specific first: UDID (40 hex, and the `8hex-16hex` form udid-version 2 gives), MAC
//!    (`:`, `-` or no separator), email, public IPv4, E.164 phone number, then the digit runs (IMEI 15, IMEISV 16,
//!    ICCID 19 or 20 — each Luhn-checked through `oneios-switches`' `luhn_digit`);
//! 2. the context pass: a value that follows a known identity key on the same line, even when no pattern matched
//!    (this is what catches serials and MLBs, whose format alone says nothing).
//!
//! Private, loopback and link-local IPv4 addresses are kept: they help debugging. A standalone 16-hex token is NOT
//! redacted unless a key introduces it (an ECID with no key is indistinguishable from any hex word).

use anyhow::{anyhow, bail, Result};
use oneios_switches::identity::luhn_digit;
use std::collections::{BTreeMap, HashMap};
use std::path::{Path, PathBuf};

/// The identifier kinds, each with its token label (`[<label>:N]`).
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
enum Kind {
    Imei,
    Iccid,
    Meid,
    Imsi,
    Mac,
    Udid,
    Ecid,
    Email,
    Ip,
    Phone,
    Serial,
    Mlb,
}

impl Kind {
    fn label(self) -> &'static str {
        match self {
            Kind::Imei => "imei",
            Kind::Iccid => "iccid",
            Kind::Meid => "meid",
            Kind::Imsi => "imsi",
            Kind::Mac => "mac",
            Kind::Udid => "udid",
            Kind::Ecid => "ecid",
            Kind::Email => "email",
            Kind::Ip => "ip",
            Kind::Phone => "phone",
            Kind::Serial => "serial",
            Kind::Mlb => "mlb",
        }
    }
}

/// The keys whose value is redacted even when no pattern matched (case-insensitive; `:`, `=` or space separated,
/// quotes tolerated). Longest first, though the key-byte boundaries (`[A-Za-z0-9_-]`) already keep `serial` from
/// matching inside `serial-number` or `identity-serial`. `eth0`/`wlan0` are deliberately not here: their MAC comes
/// from the MAC pattern alone, and the WiFi/Bluetooth keys below make their value a `mac` token whatever its shape.
const CONTEXT_KEYS: &[(&str, Kind)] = &[
    ("ioplatformserialnumber", Kind::Serial),
    ("mainlogicboard", Kind::Mlb),
    ("serialnumber", Kind::Serial),
    ("serial-number", Kind::Serial),
    ("identity-serial", Kind::Serial),
    ("identity-mlb", Kind::Mlb),
    ("identity-ecid", Kind::Ecid),
    ("uniquedeviceid", Kind::Udid),
    ("uniquechipid", Kind::Ecid),
    ("bluetoothaddress", Kind::Mac),
    ("phonenumber", Kind::Phone),
    ("wifiaddress", Kind::Mac),
    ("serial", Kind::Serial),
    ("mlb", Kind::Mlb),
    ("imeisv", Kind::Imei),
    ("iccid", Kind::Iccid),
    ("imei", Kind::Imei),
    ("meid", Kind::Meid),
    ("imsi", Kind::Imsi),
    ("udid", Kind::Udid),
    ("ecid", Kind::Ecid),
    ("mynumber", Kind::Phone),
];

/// Values after a key that are not identifiers but ordinary words (`serial: unknown`): never redacted.
const STOP_WORDS: &[&str] = &[
    "unknown",
    "none",
    "null",
    "n/a",
    "not",
    "no",
    "yes",
    "true",
    "false",
    "ok",
    "missing",
    "invalid",
    "error",
    "failed",
    "default",
    "unset",
    "set",
    "empty",
    "all",
    "any",
    "available",
    "unavailable",
];

/// The counts per token label, as the manifest and the summary print them (counts only, never values).
pub type Counts = BTreeMap<&'static str, usize>;

/// One redaction candidate: the byte span on a line, the kind, and the normalised value its token maps from.
struct Cand {
    start: usize,
    end: usize,
    kind: Kind,
    norm: String,
}

/// The values seen so far and the stable number each got: the same original always the same token, a different
/// original of a kind the next number of that kind (`[imei:1]`, `[imei:2]`, but `[serial:1]` alongside).
#[derive(Default)]
struct Ids {
    map: HashMap<(Kind, String), usize>,
    used: HashMap<Kind, usize>,
}

impl Ids {
    /// The token for `norm`, counting it in `counts`.
    fn token(&mut self, kind: Kind, norm: &str, counts: &mut Counts) -> String {
        let n = match self.map.get(&(kind, norm.to_owned())) {
            Some(&n) => n,
            None => {
                let used = self.used.entry(kind).or_default();
                *used += 1;
                let n = *used;
                self.map.insert((kind, norm.to_owned()), n);
                n
            }
        };
        *counts.entry(kind.label()).or_default() += 1;
        format!("[{}:{}]", kind.label(), n)
    }
}

fn is_word(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

fn hex_at(b: &[u8], i: usize) -> bool {
    i < b.len() && b[i].is_ascii_hexdigit()
}

/// The maximal runs of hex digits (byte ranges).
fn hex_runs(b: &[u8]) -> Vec<(usize, usize)> {
    let mut runs = Vec::new();
    let mut i = 0;
    while i < b.len() {
        if b[i].is_ascii_hexdigit() {
            let s = i;
            while i < b.len() && b[i].is_ascii_hexdigit() {
                i += 1;
            }
            runs.push((s, i));
        } else {
            i += 1;
        }
    }
    runs
}

/// The Luhn check digit of a payload of any length: `luhn_digit` doubles every second digit counting from the left,
/// which is the right rule for an even payload (an IMEI's 14, a 19-digit ICCID's 18); an odd payload (a 20-digit
/// ICCID's 19) gets a leading 0 so the same vetted function serves both.
fn luhn_check(payload: &[u8]) -> u8 {
    if payload.len().is_multiple_of(2) {
        luhn_digit(payload)
    } else {
        let mut padded = Vec::with_capacity(payload.len() + 1);
        padded.push(0);
        padded.extend_from_slice(payload);
        luhn_digit(&padded)
    }
}

/// The whole-token candidates, most specific first: UDID (40 hex, and the `8hex-16hex` of udid-version 2), a bare
/// 12-hex MAC, IMEI/IMEISV/ICCID digit runs.
fn push_hex_tokens(line: &str, out: &mut Vec<Cand>) {
    let b = line.as_bytes();
    for (s, e) in hex_runs(b) {
        let bounded = (s == 0 || !is_word(b[s - 1])) && (e == b.len() || !is_word(b[e]));
        if !bounded {
            continue;
        }
        let kind = match e - s {
            40 => Kind::Udid,
            12 => Kind::Mac,
            15 | 16 | 19 | 20 if b[s..e].iter().all(u8::is_ascii_digit) => {
                let digits: Vec<u8> = b[s..e].iter().map(|c| c - b'0').collect();
                // An IMEISV keeps only its first 15 digits as the token's key: the same IMEI, one token.
                let norm_len = if e - s == 16 { 15 } else { e - s };
                let luhn_ok = luhn_check(&digits[..norm_len - 1]) == digits[norm_len - 1];
                if !luhn_ok {
                    continue;
                }
                let norm = line[s..s + norm_len].to_owned();
                out.push(Cand { start: s, end: e, kind: if e - s >= 19 { Kind::Iccid } else { Kind::Imei }, norm });
                continue;
            }
            _ => continue,
        };
        out.push(Cand { start: s, end: e, kind, norm: line[s..e].to_ascii_uppercase() });
    }
    // The UDID udid-version 2 gives: 8 hex, '-', 16 hex, word-bounded (CCCCCCCC-EEEEEEEEEEEEEEEE).
    let mut i = 0;
    while i + 25 <= b.len() {
        let pair = b[i + 8] == b'-'
            && (i == 0 || !is_word(b[i - 1]))
            && (i + 25 == b.len() || !is_word(b[i + 25]))
            && (0..8).all(|k| b[i + k].is_ascii_hexdigit())
            && (9..25).all(|k| b[i + k].is_ascii_hexdigit());
        if pair {
            let norm: String = (0..8).chain(9..25).map(|k| (b[i + k] as char).to_ascii_uppercase()).collect();
            out.push(Cand { start: i, end: i + 25, kind: Kind::Udid, norm });
            i += 25;
        } else {
            i += 1;
        }
    }
}

/// The end of a `hh`-separated six-group MAC starting at `i` (`sep` is `:` or `-`), None when the shape breaks.
fn mac_end(b: &[u8], i: usize, sep: u8) -> Option<usize> {
    let mut j = i;
    for g in 0..6 {
        if !hex_at(b, j) || !hex_at(b, j + 1) {
            return None;
        }
        j += 2;
        if g < 5 {
            if j >= b.len() || b[j] != sep {
                return None;
            }
            j += 1;
        }
    }
    Some(j)
}

/// Separated MACs (`aa:bb:cc:dd:ee:ff`, `AA-BB-CC-DD-EE-FF`; the caller checks the boundaries).
fn push_macs(line: &str, out: &mut Vec<Cand>) {
    let b = line.as_bytes();
    for i in 0..b.len() {
        // Not in the middle of a longer MAC-ish run (`xx:aa:bb:...`): the byte before must not be a hex digit, nor
        // a separator followed by one.
        if !b[i].is_ascii_hexdigit()
            || i > 1 && (b[i - 1] == b':' || b[i - 1] == b'-') && hex_at(b, i - 2)
            || i > 0 && b[i - 1].is_ascii_hexdigit()
        {
            continue;
        }
        for sep in *b":-" {
            if let Some(end) = mac_end(b, i, sep) {
                let bounded = end == b.len() || !b[end].is_ascii_hexdigit() && !(b[end] == sep && hex_at(b, end + 1));
                if bounded {
                    let norm = line[i..end].to_ascii_uppercase().chars().filter(|c| c.is_ascii_hexdigit()).collect();
                    out.push(Cand { start: i, end, kind: Kind::Mac, norm });
                }
            }
        }
    }
}

/// Email addresses: a local run, `@`, a dotted domain (any case; lower-cased for the token's key).
fn push_emails(line: &str, out: &mut Vec<Cand>) {
    let b = line.as_bytes();
    let local = |c: u8| c.is_ascii_alphanumeric() || matches!(c, b'.' | b'_' | b'%' | b'+' | b'-' | b'#');
    let domain = |c: u8| c.is_ascii_alphanumeric() || c == b'.' || c == b'-';
    for (i, &c) in b.iter().enumerate() {
        if c != b'@' {
            continue;
        }
        let mut s = i;
        while s > 0 && local(b[s - 1]) {
            s -= 1;
        }
        let mut e = i + 1;
        while e < b.len() && domain(b[e]) {
            e += 1;
        }
        let (l, d) = (&line[s..i], &line[i + 1..e]);
        let shaped = !l.is_empty()
            && !l.starts_with('.')
            && !l.starts_with('-')
            && !l.starts_with('+')
            && !l.ends_with('.')
            && !l.ends_with('-')
            && !l.ends_with('+')
            && d.len() >= 3
            && d.starts_with(|c: char| c.is_ascii_alphanumeric())
            && d.ends_with(|c: char| c.is_ascii_alphanumeric())
            && d.contains('.');
        if shaped {
            out.push(Cand { start: s, end: e, kind: Kind::Email, norm: format!("{l}@{d}").to_ascii_lowercase() });
        }
    }
}

/// A public IPv4 address; private (10/8, 172.16/12, 192.168/16), loopback (127/8), link-local (169.254/16),
/// `0.0.0.0` and `255.255.255.255` are kept: they help debugging.
fn public_ip(o: &[u32; 4]) -> bool {
    !(o[0] == 10
        || o[0] == 127
        || o[0] == 172 && (16..=31).contains(&o[1])
        || o[0] == 192 && o[1] == 168
        || o[0] == 169 && o[1] == 254
        || *o == [0, 0, 0, 0]
        || *o == [255, 255, 255, 255])
}

fn push_ips(line: &str, out: &mut Vec<Cand>) {
    let b = line.as_bytes();
    let mut i = 0;
    while i < b.len() {
        if !b[i].is_ascii_digit() {
            i += 1;
            continue;
        }
        // Not inside a longer dotted or word run (`1.2.3.4.5`, `a1.2.3.4`).
        let start_ok = i == 0 || !is_word(b[i - 1]) && !(b[i - 1] == b'.' && i >= 2 && b[i - 2].is_ascii_digit());
        let mut j = i;
        let mut oct = [0u32; 4];
        let mut shaped = start_ok;
        for (g, o) in oct.iter_mut().enumerate() {
            let mut v = 0u32;
            let mut n = 0;
            while j < b.len() && b[j].is_ascii_digit() && n < 3 {
                v = v * 10 + u32::from(b[j] - b'0');
                j += 1;
                n += 1;
            }
            if n == 0 || j < b.len() && b[j].is_ascii_digit() {
                shaped = false;
            }
            *o = v;
            if g < 3 {
                if j < b.len() && b[j] == b'.' {
                    j += 1;
                } else {
                    shaped = false;
                }
            }
        }
        let end_ok = j >= b.len() || !is_word(b[j]) && !(b[j] == b'.' && j + 1 < b.len() && b[j + 1].is_ascii_digit());
        if shaped && end_ok && oct.iter().all(|o| *o <= 255) && public_ip(&oct) {
            let norm = format!("{}.{}.{}.{}", oct[0], oct[1], oct[2], oct[3]);
            out.push(Cand { start: i, end: j, kind: Kind::Ip, norm });
            i = j;
        } else {
            i += 1;
        }
    }
}

/// E.164-ish phone numbers: `+` and 7 to 15 digits, word-bounded on both sides.
fn push_phones(line: &str, out: &mut Vec<Cand>) {
    let b = line.as_bytes();
    for (i, &c) in b.iter().enumerate() {
        if c != b'+' || i > 0 && is_word(b[i - 1]) {
            continue;
        }
        let mut e = i + 1;
        while e < b.len() && b[e].is_ascii_digit() {
            e += 1;
        }
        let n = e - (i + 1);
        if (7..=15).contains(&n) && (e == b.len() || !is_word(b[e])) {
            out.push(Cand { start: i, end: e, kind: Kind::Phone, norm: line[i + 1..e].to_owned() });
        }
    }
}

/// The whole-token candidates of a line, most specific first.
fn candidates(line: &str) -> Vec<Cand> {
    let mut out = Vec::new();
    push_hex_tokens(line, &mut out);
    push_macs(line, &mut out);
    push_emails(line, &mut out);
    push_ips(line, &mut out);
    push_phones(line, &mut out);
    out
}

/// A byte that may not touch a key on either side: `[A-Za-z0-9_-]`.
fn is_key_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'-'
}

/// A byte a context value may carry.
fn is_value_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'+' | b'/' | b'=' | b':' | b'-' | b'_' | b'.')
}

/// The next context key from `from`, skipping the tokens earlier passes wrote (`[kind:N]`); the key must not touch
/// a key byte on either side. Returns the key's span and kind.
fn find_key(b: &[u8], from: usize) -> Option<(usize, usize, Kind)> {
    let mut i = from;
    while i < b.len() {
        if b[i] == b'[' {
            let rel = b[i..].iter().position(|&c| c == b']')?;
            i += rel + 1;
            continue;
        }
        if i == 0 || !is_key_byte(b[i - 1]) {
            if let Some(&(key, kind)) = CONTEXT_KEYS.iter().find(|(key, _)| {
                let ke = i + key.len();
                ke <= b.len() && b[i..ke].eq_ignore_ascii_case(key.as_bytes()) && (ke == b.len() || !is_key_byte(b[ke]))
            }) {
                return Some((i, i + key.len(), kind));
            }
        }
        i += 1;
    }
    None
}

/// The value after a known key as the normalised form its token maps from; None when it is not worth redacting
/// (too short, an ordinary word such as `unknown`, or, for an ECID key, not a 16-to-32-digit hex chip id).
fn context_token(kind: Kind, value: &str) -> Option<String> {
    if value.len() < 3 {
        return None;
    }
    match kind {
        Kind::Ecid => {
            let hex = value.strip_prefix("0x").or_else(|| value.strip_prefix("0X")).unwrap_or(value);
            ((16..=32).contains(&hex.len()) && hex.bytes().all(|b| b.is_ascii_hexdigit()))
                .then(|| hex.to_ascii_uppercase())
        }
        Kind::Mac => Some(value.to_ascii_uppercase().chars().filter(|c| c.is_ascii_hexdigit()).collect()),
        _ => {
            let lower = value.to_ascii_lowercase();
            (!STOP_WORDS.contains(&lower.as_str())).then(|| value.to_owned())
        }
    }
}

/// The context pass on a line the pattern pass already redacted: a value that follows a known identity key becomes
/// a token even when no pattern matched (this is what catches serials and MLBs). A value run stops at `[`, so a
/// token the pattern pass wrote (`SerialNumber: [mac:1]`) ends it: no double redaction.
fn context_pass(line: &str, ids: &mut Ids, counts: &mut Counts) -> String {
    let b = line.as_bytes();
    let mut out = String::with_capacity(line.len());
    let mut i = 0;
    while i < b.len() {
        let Some((ks, ke, kind)) = find_key(b, i) else {
            out.push_str(&line[i..]);
            return out;
        };
        out.push_str(&line[i..ks]);
        out.push_str(&line[ks..ke]);
        let mut j = ke;
        while j < b.len() && matches!(b[j], b' ' | b'\t' | b':' | b'=' | b'"' | b'\'') {
            j += 1;
        }
        let mut e = j;
        while e < b.len() && e - j < 64 && is_value_byte(b[e]) {
            e += 1;
        }
        // Trailing separators are not part of the value (a MAC's inner ones are).
        let mut ve = e;
        while ve > j && matches!(b[ve - 1], b':' | b'=' | b'"' | b'\'') {
            ve -= 1;
        }
        out.push_str(&line[ke..j]);
        match context_token(kind, &line[j..ve]) {
            Some(norm) => {
                out.push_str(&ids.token(kind, &norm, counts));
                i = e;
            }
            None => {
                out.push_str(&line[j..e]);
                i = e;
            }
        }
    }
    out
}

/// One line redacted: the pattern pass, then the context pass on what is left.
fn redact_line(line: &str, ids: &mut Ids, counts: &mut Counts) -> String {
    let line = apply(line, candidates(line), ids, counts);
    context_pass(&line, ids, counts)
}

/// The candidates that win (the first of each overlapping group), replaced right to left with their tokens.
fn apply(line: &str, cands: Vec<Cand>, ids: &mut Ids, counts: &mut Counts) -> String {
    let mut taken: Vec<(usize, usize)> = Vec::new();
    let mut accepted: Vec<&Cand> = Vec::new();
    for c in &cands {
        if taken.iter().all(|&(s, e)| c.start >= e || s >= c.end) {
            taken.push((c.start, c.end));
            accepted.push(c);
        }
    }
    accepted.sort_by_key(|c| c.start);
    let mut out = String::with_capacity(line.len());
    let mut pos = 0;
    for c in accepted {
        out.push_str(&line[pos..c.start]);
        out.push_str(&ids.token(c.kind, &c.norm, counts));
        pos = c.end;
    }
    out.push_str(&line[pos..]);
    out
}

/// A whole text redacted, line by line; `lines` counts the lines that changed.
fn redact_text(text: &str, ids: &mut Ids, counts: &mut Counts, lines: &mut usize) -> String {
    text.split('\n')
        .map(|line| {
            let red = redact_line(line, ids, counts);
            if red != line {
                *lines += 1;
            }
            red
        })
        .collect::<Vec<_>>()
        .join("\n")
}

/// The `--check` rescan: the lines (1-based) and kinds that a text still carries. A throwaway id map — only
/// whether anything is found matters, and a redacted text finds nothing (its tokens are never re-redacted).
fn scan_hits(text: &str, ids: &mut Ids) -> Vec<(usize, &'static str)> {
    let mut hits = Vec::new();
    let mut counts = Counts::new();
    for (n, line) in text.split('\n').enumerate() {
        let before = counts.clone();
        let red = redact_line(line, ids, &mut counts);
        if red != line {
            hits.extend(
                counts.iter().filter(|(k, v)| **v > before.get(**k).copied().unwrap_or(0)).map(|(k, _)| (n + 1, *k)),
            );
        }
    }
    hits
}

/// The redaction engine of one run: the stable ids it hands out are shared by every text it redacts (the same
/// original always the same token across a whole bundle), and it keeps the totals.
#[derive(Default)]
pub struct Engine {
    ids: Ids,
    total: Counts,
}

impl Engine {
    pub fn new() -> Engine {
        Engine::default()
    }

    /// One text redacted: the text, its counts per token label, and its changed lines.
    pub fn redact(&mut self, text: &str) -> (String, Counts, usize) {
        let mut counts = Counts::new();
        let mut lines = 0;
        let out = redact_text(text, &mut self.ids, &mut counts, &mut lines);
        for (k, v) in &counts {
            *self.total.entry(*k).or_default() += v;
        }
        (out, counts, lines)
    }

    /// The `--check` rescan of a text: the lines (1-based) and kinds that still carry an identifier. A text this
    /// engine redacted finds nothing (its tokens are never re-redacted).
    pub fn scan(&mut self, text: &str) -> Vec<(usize, &'static str)> {
        scan_hits(text, &mut self.ids)
    }

    /// The totals over every text so far.
    pub fn totals(&self) -> &Counts {
        &self.total
    }
}

/// The counts per token label as the manifest and the summary print them: `imei 2, serial 1`.
pub fn fmt_counts(counts: &Counts) -> String {
    counts.iter().map(|(k, v)| format!("{k} {v}")).collect::<Vec<_>>().join(", ")
}

/// One file's result: its path under the output tree, its counts, its changed lines, and why it was copied
/// verbatim instead of redacted, if it was.
struct FileResult {
    rel: PathBuf,
    counts: Counts,
    lines: usize,
    kept: Option<&'static str>,
}

/// The absolute form of a possibly relative path (the parent canonicalised, the name kept): what the walk compares
/// the output directory against.
fn abs_path(p: &Path) -> PathBuf {
    match (p.parent(), p.file_name()) {
        (Some(parent), Some(name)) => parent.canonicalize().map(|dir| dir.join(name)).unwrap_or_else(|_| p.to_owned()),
        _ => p.to_owned(),
    }
}

/// A log file's name: `.log`, `.txt`, or no extension at all (an extensionless file under a session-logs-style
/// folder). Anything else is copied verbatim and named in the manifest.
fn is_log_name(rel: &Path) -> bool {
    match rel.extension().and_then(|e| e.to_str()) {
        None => true,
        Some(ext) => ext.eq_ignore_ascii_case("log") || ext.eq_ignore_ascii_case("txt"),
    }
}

fn push_unique(files: &mut Vec<(PathBuf, PathBuf)>, src: PathBuf, rel: PathBuf) -> Result<()> {
    if files.iter().any(|(_, r)| r == &rel) {
        bail!("two inputs give {}: redact them to separate --out folders", rel.display());
    }
    files.push((src, rel));
    Ok(())
}

/// The files of the inputs: (source, path under the output tree). Folders are walked recursively in sorted order;
/// the output folder itself (a previous run's, inside the tree) is skipped.
fn collect(inputs: &[PathBuf], out_abs: &std::path::Path) -> Result<Vec<(PathBuf, PathBuf)>> {
    let mut files = Vec::new();
    for input in inputs {
        let meta = std::fs::metadata(input).map_err(|e| anyhow!("{}: {e}", input.display()))?;
        if meta.is_dir() {
            // The tree keeps the folder's own name (a pulled bundle's `session-logs/` stays `session-logs/`); an
            // input without a name (`.`) redacts into the output root.
            let root = input.file_name().map(PathBuf::from).unwrap_or_default();
            walk(input, &root, &mut files, out_abs)?;
        } else {
            let rel =
                input.file_name().map(PathBuf::from).ok_or_else(|| anyhow!("{}: no file name", input.display()))?;
            push_unique(&mut files, input.clone(), rel)?;
        }
    }
    Ok(files)
}

fn walk(
    dir: &std::path::Path,
    rel: &std::path::Path,
    files: &mut Vec<(PathBuf, PathBuf)>,
    out_abs: &std::path::Path,
) -> Result<()> {
    let mut entries: Vec<std::fs::DirEntry> =
        std::fs::read_dir(dir).and_then(|rd| rd.collect()).map_err(|e| anyhow!("{}: {e}", dir.display()))?;
    entries.sort_by_key(|e| e.file_name());
    for e in entries {
        let path = dir.join(e.file_name());
        let r = rel.join(e.file_name());
        let same = std::fs::canonicalize(&path).map(|p| p == out_abs).unwrap_or(false);
        if same {
            continue;
        }
        let is_dir = e.file_type().map_err(|e| anyhow!("{}: {e}", path.display()))?.is_dir();
        if is_dir {
            walk(&path, &r, files, out_abs)?;
        } else {
            push_unique(files, path, r)?;
        }
    }
    Ok(())
}

/// Redact every input under `out`: the per-file results and the totals. The manifest, the summary and the check
/// are `run`'s.
fn process(inputs: &[PathBuf], out: &std::path::Path) -> Result<(Vec<FileResult>, Counts)> {
    let out_abs = abs_path(out);
    let files = collect(inputs, &out_abs)?;
    std::fs::create_dir_all(out).map_err(|e| anyhow!("{}: {e}", out.display()))?;
    let mut ids = Ids::default();
    let mut total = Counts::new();
    let mut results = Vec::new();
    for (src, rel) in &files {
        let dst = out.join(rel);
        if let Some(parent) = dst.parent() {
            std::fs::create_dir_all(parent).map_err(|e| anyhow!("{}: {e}", parent.display()))?;
        }
        let bytes = std::fs::read(src).map_err(|e| anyhow!("{}: {e}", src.display()))?;
        let kept = if !is_log_name(rel) {
            Some("not a log extension (.log, .txt, none)")
        } else if bytes[..bytes.len().min(8192)].contains(&0) {
            Some("binary (NUL in the first 8 KiB)")
        } else {
            None
        };
        let result = match kept {
            Some(reason) => {
                std::fs::write(&dst, &bytes).map_err(|e| anyhow!("{}: {e}", dst.display()))?;
                FileResult { rel: rel.clone(), counts: Counts::new(), lines: 0, kept: Some(reason) }
            }
            None => match String::from_utf8(bytes) {
                Err(e) => {
                    std::fs::write(&dst, e.into_bytes()).map_err(|err| anyhow!("{}: {err}", dst.display()))?;
                    FileResult { rel: rel.clone(), counts: Counts::new(), lines: 0, kept: Some("not UTF-8 text") }
                }
                Ok(text) => {
                    let mut counts = Counts::new();
                    let mut lines = 0;
                    let redacted = redact_text(&text, &mut ids, &mut counts, &mut lines);
                    std::fs::write(&dst, redacted).map_err(|e| anyhow!("{}: {e}", dst.display()))?;
                    for (k, v) in &counts {
                        *total.entry(*k).or_default() += v;
                    }
                    FileResult { rel: rel.clone(), counts, lines, kept: None }
                }
            },
        };
        results.push(result);
    }
    Ok((results, total))
}

/// `log redact IN... [--out DIR] [--check]`: the whole command — the redacted tree, the manifest, and, with
/// `--check`, a rescan of the output that fails with `file:line` for anything that survived. The returned text is
/// the command's stdout; the manifest always shows counts, never values.
pub fn run(inputs: &[PathBuf], out: &std::path::Path, check: bool, err: &mut dyn std::io::Write) -> Result<String> {
    let (results, total) = process(inputs, out)?;
    let manifest_path = out.join("redaction-manifest.txt");
    let mut manifest = String::from("# redaction manifest: counts only, never values\n");
    for input in inputs {
        manifest.push_str(&format!("input: {}\n", input.display()));
    }
    for r in &results {
        match r.kept {
            Some(reason) => manifest.push_str(&format!("{}: kept as is ({})\n", r.rel.display(), reason)),
            None if r.counts.is_empty() => manifest.push_str(&format!("{}: no identifier found\n", r.rel.display())),
            None => {
                manifest.push_str(&format!("{}: {} ({} line(s))\n", r.rel.display(), fmt_counts(&r.counts), r.lines))
            }
        }
    }
    manifest.push_str(&format!("total: {}\n", fmt_counts(&total)));
    std::fs::write(&manifest_path, &manifest).map_err(|e| anyhow!("{}: {e}", manifest_path.display()))?;

    let mut text = format!(
        "redacted {} file(s) -> {} ({})\nmanifest: {}\n",
        results.len(),
        out.display(),
        fmt_counts(&total),
        manifest_path.display()
    );
    if check {
        let mut hits = Vec::new();
        let mut ids = Ids::default();
        for r in &results {
            // The redacted files and the ones kept as is: a text file copied verbatim (another extension) is
            // still where an identifier survives. A file that is not text (the binaries) cannot be scanned.
            let path = out.join(&r.rel);
            let Ok(text) = std::fs::read_to_string(&path) else {
                continue;
            };
            for (line, kind) in scan_hits(&text, &mut ids) {
                hits.push(format!("  {}:{}: {kind}", path.display(), line));
            }
        }
        if !hits.is_empty() {
            writeln!(err, "{}", hits.join("\n"))?;
            bail!(
                "{} identifier(s) survived in {} (the lines are on stderr): fix or attach nothing",
                hits.len(),
                out.display()
            );
        }
        text.push_str(&format!("check: no known identifier survived ({} file(s) rescanned)\n", results.len()));
    }
    Ok(text)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A whole text redacted with its counts (the tests' helper).
    fn red(text: &str) -> (String, Counts) {
        let mut ids = Ids::default();
        let mut counts = Counts::new();
        let mut lines = 0;
        (redact_text(text, &mut ids, &mut counts, &mut lines), counts)
    }

    #[test]
    fn imei_luhn_and_imeisv() {
        // A textbook-valid IMEI is redacted; the same IMEI's IMEISV (16 digits) maps to the same token; a
        // 15-digit Luhn-invalid number is not an IMEI and stays.
        let (out, counts) = red("imei=490154203237518 imeisv=4901542032375189 bad=490154203237519\n");
        assert_eq!(out.matches("[imei:1]").count(), 2, "{out}");
        assert!(out.contains("bad=490154203237519"), "{out}");
        assert_eq!(counts.get("imei"), Some(&2));
    }

    #[test]
    fn iccid_luhn() {
        // The check digit comes from the vetted luhn_digit; the run's span, length and kind are what is tested.
        let base = b"891001234567890163";
        let digits: Vec<u8> = base.iter().map(|c| c - b'0').collect();
        let iccid = format!("{}{}", std::str::from_utf8(base).unwrap(), luhn_digit(&digits));
        let (out, counts) = red(&format!("iccid {iccid} other\n"));
        assert!(out.contains("[iccid:1]"), "{out}");
        assert_eq!(counts.get("iccid"), Some(&1));
        // A 19-digit run whose Luhn digit is wrong stays (no context key in front of it: the key pass would
        // redact any value, which is the point of that pass).
        let bad = format!("{}{}", std::str::from_utf8(base).unwrap(), (digits.last().unwrap() + 1) % 10);
        let (out, _) = red(&format!("num {bad}\n"));
        assert!(out.contains(&bad), "{out}");
    }

    #[test]
    fn serial_context_stable() {
        let (out, counts) =
            red("SerialNumber: F2LX9K7QWGTH\nlater identity-serial=F2LX9K7QWGTH and serial: ABCD123XYZ9\n");
        assert_eq!(out.matches("[serial:1]").count(), 2, "{out}");
        assert!(out.contains("[serial:2]"), "{out}");
        assert!(!out.contains("F2LX9K7QWGTH"), "{out}");
        assert_eq!(counts.get("serial"), Some(&3));
        // An ordinary word after a key is not an identifier.
        let (out, _) = red("serial: unknown\n");
        assert!(out.contains("serial: unknown"), "{out}");
    }

    #[test]
    fn macs_any_separator() {
        // The same MAC in the two shapes is one token; a different one gets the next number.
        let (out, counts) = red("wlan0 aa:bb:cc:dd:ee:ff eth0 AA-BB-CC-DD-EE-FF other 112233445566\n");
        assert_eq!(out.matches("[mac:1]").count(), 2, "{out}");
        assert!(out.contains("[mac:2]"), "{out}");
        assert_eq!(counts.get("mac"), Some(&3));
    }

    #[test]
    fn ips_public_only() {
        let (out, counts) = red(
            "dns 8.8.8.8 lan 192.168.1.10 lo 127.0.0.1 link 169.254.3.4 any 0.0.0.0 bcast 255.255.255.255 vpn 10.0.0.5\n",
        );
        assert!(out.contains("[ip:1]"), "{out}");
        assert!(!out.contains("8.8.8.8"), "{out}");
        for kept in ["192.168.1.10", "127.0.0.1", "169.254.3.4", "0.0.0.0", "255.255.255.255", "10.0.0.5"] {
            assert!(out.contains(kept), "{out}");
        }
        assert_eq!(counts.get("ip"), Some(&1));
        // A five-part dotted run and a word-glued address are not IPs.
        let (out, _) = red("1.2.3.4.5 a8.8.8.8\n");
        assert!(out.contains("1.2.3.4.5") && out.contains("a8.8.8.8"), "{out}");
    }

    #[test]
    fn email_and_phone() {
        let (out, counts) = red("mail User.Name+tag@Example.com hit +15551234567\n");
        assert!(out.contains("[email:1]") && out.contains("[phone:1]"), "{out}");
        assert_eq!(counts.get("email"), Some(&1));
        assert_eq!(counts.get("phone"), Some(&1));
        // The same address in another case maps to the same token.
        let (out, _) = red("a@x.io then A@X.IO\n");
        assert_eq!(out.matches("[email:1]").count(), 2, "{out}");
    }

    #[test]
    fn udid_and_v2_form() {
        let udid = "0123456789abcdef0123456789abcdef01234567";
        let (out, counts) =
            red(&format!("udid {udid} v2 00008150-0001020304050607 hash da39a3ee5e6b4b0d3255bfef95601890afd80709\n"));
        assert!(out.contains("[udid:1]") && out.contains("[udid:2]") && out.contains("[udid:3]"), "{out}");
        assert!(!out.contains(udid), "{out}");
        assert!(!out.contains("da39a3ee5e6b4b0d3255bfef95601890afd80709"), "{out}");
        assert_eq!(counts.get("udid"), Some(&3));
    }

    #[test]
    fn ecid_only_with_a_key() {
        // A 16-hex token after an ECID key is redacted; the same standalone token with no key stays.
        let (out, counts) = red("UniqueChipID: 001A2B3C4D5E6F70 lonely 001A2B3C4D5E6F70\n");
        assert!(out.contains("[ecid:1]"), "{out}");
        assert!(out.contains("lonely 001A2B3C4D5E6F70"), "{out}");
        assert_eq!(counts.get("ecid"), Some(&1));
        // identity-ecid with the 0x form too.
        let (out, _) = red("identity-ecid=0x1A2B3C4D5E6F7089\n");
        assert!(out.contains("[ecid:1]"), "{out}");
    }

    #[test]
    fn check_finds_nothing_on_redacted_output() {
        let (out, _) = red("SerialNumber: F2LX9K7QWGTH\nimei 490154203237518 ip 8.8.8.8 mail a@b.io\n");
        assert!(scan_hits(&out, &mut Ids::default()).is_empty(), "{out}");
        // The plain text has hits, with their line numbers.
        let hits = scan_hits("plain line\nSerialNumber: F2LX9K7QWGTH\nmore mail a@b.io\n", &mut Ids::default());
        assert_eq!(hits, vec![(2, "serial"), (3, "email")], "{hits:?}");
    }

    #[test]
    fn manifest_counts_match() {
        let (_, counts) = red(
            "imei 490154203237518\nimei 490154203237518 again\nmac aa:bb:cc:dd:ee:ff\nSerialNumber: F2LX9K7QWGTH\n",
        );
        assert_eq!(counts.get("imei"), Some(&2));
        assert_eq!(counts.get("mac"), Some(&1));
        assert_eq!(counts.get("serial"), Some(&1));
        assert_eq!(fmt_counts(&counts), "imei 2, mac 1, serial 1");
    }

    #[test]
    fn bundle_walk_keeps_relative_paths() {
        let root = std::env::temp_dir().join(format!("oneios-redact-walk-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(root.join("session-logs/sub")).unwrap();
        std::fs::write(root.join("xnuhost.log"), "SerialNumber: F2LX9K7QWGTH\n").unwrap();
        std::fs::write(root.join("session-logs/sub/live.txt"), "dns 8.8.8.8\n").unwrap();
        std::fs::write(root.join("session-logs/sub/store"), b"\0binary").unwrap();
        std::fs::write(root.join("session-logs/notes"), "imei 490154203237518\n").unwrap();
        let out = root.join("out");
        let (results, total) = process(&[root.join("xnuhost.log"), root.join("session-logs")], &out).unwrap();
        assert_eq!(results.len(), 4);
        assert_eq!(total.get("serial"), Some(&1));
        assert_eq!(total.get("ip"), Some(&1));
        assert_eq!(total.get("imei"), Some(&1));
        assert!(out.join("xnuhost.log").exists());
        assert!(out.join("session-logs/sub/live.txt").exists());
        let redacted = std::fs::read_to_string(out.join("xnuhost.log")).unwrap();
        assert!(redacted.contains("[serial:1]"), "{redacted}");
        let live = std::fs::read_to_string(out.join("session-logs/sub/live.txt")).unwrap();
        assert!(live.contains("[ip:1]"), "{live}");
        let notes = std::fs::read_to_string(out.join("session-logs/notes")).unwrap();
        assert!(notes.contains("[imei:1]"), "{notes}");
        // The binary file (no extension, NUL in the first 8 KiB) is copied verbatim and named in its result.
        let bin = results.iter().find(|r| r.kept.is_some()).unwrap();
        assert_eq!(bin.kept, Some("binary (NUL in the first 8 KiB)"));
        assert_eq!(std::fs::read(out.join("session-logs/sub/store")).unwrap(), b"\0binary");
        // A second run over the same tree does not walk its own output folder.
        let (results2, _) = process(&[root.join("session-logs")], &out).unwrap();
        assert_eq!(results2.len(), 3);
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn token_never_redacted_twice() {
        // A redacted line re-fed through the same passes stays as it is: no token grows a token.
        let (out, _) = red("WiFiAddress: aa:bb:cc:dd:ee:ff and [ecid:1] serial 12345678901234567890\n");
        let (again, _) = red(&out);
        assert_eq!(again, out, "{out}");
    }
}
