//! Restore the public headers that current Apple XNU source omits.
//!
//! This is the Rust implementation of UniXNU's `scripts/prepare-xnu-source.py`. The pinned driver calls
//! `oneios-tool kernel prepare-xnu-source` after making and patching `.cache/xnu-work`; no Python preparer runs.
//! DriverKit and its crypto subdirectory come from `UNIXNU_DRIVERKIT_TAG` (default xnu-10063.121.3), TrustCache
//! from `UNIXNU_TRUSTCACHE_TAG` (default xnu-8796.101.5). Downloads are checked against GitHub's Git blob SHA-1,
//! recorded with their SHA-256, and merged into `.cache/sources/xnu-restored-headers.json` in a stable order.

use std::collections::HashMap;
use std::io::Read;
use std::path::{Component, Path};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use anyhow::{anyhow, bail, Context, Result};
use oneios_common::job;
use oneios_common::json::{self, Value};
use rayon::prelude::*;
use sha1::{Digest as _, Sha1};

const DRIVERKIT_TAG: &str = "xnu-10063.121.3";
const TRUSTCACHE_TAG: &str = "xnu-8796.101.5";
const API_ROOT: &str = "https://api.github.com/repos/apple-oss-distributions/xnu/contents";

#[derive(Clone, Debug)]
struct Entry {
    name: String,
    relative: String,
    download_url: String,
    git_blob: String,
}

impl Entry {
    fn from_json(value: &Value, prefix: &str) -> Result<Option<Entry>> {
        if value.get("type").and_then(Value::as_str) != Some("file") {
            return Ok(None);
        }
        let name =
            value.get("name").and_then(Value::as_str).ok_or_else(|| anyhow!("GitHub header entry has no name"))?;
        if !name.ends_with(".h") {
            return Ok(None);
        }
        let relative = format!("{prefix}{name}");
        let path = Path::new(&relative);
        if path.is_absolute() || path.components().any(|part| !matches!(part, Component::Normal(_))) {
            bail!("unsafe restored header path {relative:?}");
        }
        let field = |key: &str| {
            value
                .get(key)
                .and_then(Value::as_str)
                .map(str::to_owned)
                .ok_or_else(|| anyhow!("GitHub header {name} has no {key}"))
        };
        Ok(Some(Entry {
            name: name.to_owned(),
            relative,
            download_url: field("download_url")?,
            git_blob: field("sha")?,
        }))
    }
}

fn entry_list(value: &Value, prefix: &str) -> Result<Vec<Entry>> {
    value
        .as_list()
        .ok_or_else(|| anyhow!("GitHub contents response is not a list"))?
        .iter()
        .filter_map(|value| match Entry::from_json(value, prefix) {
            Ok(Some(entry)) => Some(Ok(entry)),
            Ok(None) => None,
            Err(error) => Some(Err(error)),
        })
        .collect()
}

fn git_blob_sha1(data: &[u8]) -> String {
    let mut hash = Sha1::new();
    hash.update(b"blob ");
    hash.update(data.len().to_string().as_bytes());
    hash.update([0]);
    hash.update(data);
    oneios_common::hex(&hash.finalize())
}

fn record(entry: &Entry, tag: &str, data: &[u8], digest: String) -> Value {
    let mut record = Value::dict();
    record.set("name", entry.relative.as_str());
    record.set("source_tag", tag);
    record.set("git_blob", digest);
    record.set("sha256", oneios_common::sha256_hex(data));
    record
}

#[derive(Debug)]
struct Restored {
    record: Value,
    bytes: usize,
}

fn restore(
    entry: &Entry,
    destination: &Path,
    tag: &str,
    fetch: &(dyn Fn(&str) -> Result<Vec<u8>> + Sync),
) -> Result<Option<Restored>> {
    let target = destination.join(&entry.relative);
    if target.exists() {
        return Ok(None);
    }
    let data = fetch(&entry.download_url).with_context(|| format!("failed fetching {}", entry.name))?;
    let digest = git_blob_sha1(&data);
    if digest != entry.git_blob {
        bail!("Git blob hash mismatch: {}", entry.name);
    }
    if let Some(parent) = target.parent() {
        std::fs::create_dir_all(parent).with_context(|| parent.display().to_string())?;
    }
    oneios_common::atomic_write(&target, &data)?;
    Ok(Some(Restored { bytes: data.len(), record: record(entry, tag, &data, digest) }))
}

fn restore_all(
    entries: &[Entry],
    destination: &Path,
    tag: &str,
    label: &str,
    workers: usize,
    fetch: &(dyn Fn(&str) -> Result<Vec<u8>> + Sync),
) -> Result<Vec<Value>> {
    let candidates: Vec<&Entry> = entries.iter().filter(|entry| !destination.join(&entry.relative).exists()).collect();
    let total = candidates.len();
    if total == 0 {
        println!("prepare-xnu-source: {label}: all headers already present (0 downloads)");
        return Ok(Vec::new());
    }
    println!("prepare-xnu-source: {label}: downloading {total} missing headers with {workers} workers");
    let progress = job::begin(&format!("XNU {label} headers"), "files", total as u64);
    let started = Instant::now();
    let done = AtomicUsize::new(0);
    let size = AtomicU64::new(0);
    let output_lock = Mutex::new(());
    let listening = job::listening();
    let pool =
        rayon::ThreadPoolBuilder::new().num_threads(workers).build().context("start XNU header download workers")?;
    let results = pool.install(|| {
        candidates
            .par_iter()
            .map(|entry| {
                let restored = restore(entry, destination, tag, fetch);
                if let Ok(Some(restored)) = &restored {
                    let n = done.fetch_add(1, Ordering::Relaxed) + 1;
                    let bytes = size.fetch_add(restored.bytes as u64, Ordering::Relaxed)
                        + restored.bytes as u64;
                    progress.add(1);
                    if !listening {
                        let _lock = output_lock.lock().unwrap();
                        let elapsed = started.elapsed().as_secs_f64().max(0.001);
                        let rate = n as f64 / elapsed;
                        let eta = (total - n) as f64 / rate;
                        let name = restored
                            .record
                            .get("name")
                            .and_then(Value::as_str)
                            .unwrap_or(&entry.relative);
                        println!(
                            "prepare-xnu-source: {label}: {n}/{total} downloaded, {:.2} MiB, {rate:.1} files/s, ETA {eta:.0}s; last={name}",
                            bytes as f64 / 1048576.0
                        );
                    }
                }
                restored
            })
            .collect::<Vec<Result<Option<Restored>>>>()
    });
    job::end();
    let mut records = Vec::new();
    for restored in results {
        if let Some(restored) = restored? {
            records.push(restored.record);
        }
    }
    Ok(records)
}

fn parse_bytes(data: &[u8], what: &str) -> Result<Value> {
    let text = std::str::from_utf8(data).with_context(|| format!("{what}: not UTF-8"))?;
    json::parse(text).map_err(|error| anyhow!("{what}: {error}"))
}

fn cached(path: &Path, url: &str, fetch: &(dyn Fn(&str) -> Result<Vec<u8>> + Sync)) -> Result<Value> {
    if !path.exists() {
        let data = fetch(url).with_context(|| format!("fetch {url}"))?;
        if let Some(parent) = path.parent() {
            std::fs::create_dir_all(parent).with_context(|| parent.display().to_string())?;
        }
        oneios_common::atomic_write(path, &data)?;
    }
    let data = std::fs::read(path).with_context(|| path.display().to_string())?;
    parse_bytes(&data, &path.display().to_string())
}

/// Python's `{entry['name']: entry for entry in existing + restored}`: the first position and last value of a
/// name wins. `restore_all` returns its input order even though transfers finish concurrently, so new records are
/// deterministic too.
fn merge_records(existing: &[Value], restored: &[Value]) -> Result<Vec<Value>> {
    let mut records = Vec::new();
    let mut positions = HashMap::<String, usize>::new();
    for value in existing.iter().chain(restored) {
        let name = value
            .get("name")
            .and_then(Value::as_str)
            .ok_or_else(|| anyhow!("restored-header record has no name"))?
            .to_owned();
        if let Some(position) = positions.get(&name).copied() {
            records[position] = value.clone();
        } else {
            positions.insert(name, records.len());
            records.push(value.clone());
        }
    }
    Ok(records)
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Summary {
    pub driverkit: usize,
    pub trustcache: usize,
}

fn prepare_with_fetch(
    tree: &Path,
    driverkit_tag: &str,
    trust_tag: &str,
    jobs: usize,
    fetch: &(dyn Fn(&str) -> Result<Vec<u8>> + Sync),
) -> Result<Summary> {
    let work = tree.join(".cache/xnu-work");
    let destination = work.join("iokit/DriverKit");
    if !destination.is_dir() {
        bail!("Create the local XNU work source before preparing headers");
    }
    let workers = jobs.max(1).min(16);
    let sources = tree.join(".cache/sources");
    let version = driverkit_tag.strip_prefix("xnu-").unwrap_or(driverkit_tag);
    let cache = sources.join(format!("xnu-driverkit-{version}.json"));
    let url = format!("{API_ROOT}/iokit/DriverKit?ref={driverkit_tag}");
    let driverkit = cached(&cache, &url, fetch)?;
    let mut entries = entry_list(&driverkit, "")?;

    let crypto_cache = sources.join(format!("xnu-driverkit-crypto-{version}.json"));
    let crypto_url = format!("{API_ROOT}/iokit/DriverKit/crypto?ref={driverkit_tag}");
    let crypto = cached(&crypto_cache, &crypto_url, fetch)?;
    entries.extend(entry_list(&crypto, "crypto/")?);
    let driverkit_records = restore_all(&entries, &destination, driverkit_tag, "DriverKit", workers, fetch)?;

    let trust_version = trust_tag.strip_prefix("xnu-").unwrap_or(trust_tag);
    let trust_cache = sources.join(format!("xnu-trustcache-{trust_version}.json"));
    let trust_url = format!("{API_ROOT}/EXTERNAL_HEADERS/TrustCache?ref={trust_tag}");
    let trust = cached(&trust_cache, &trust_url, fetch)?;
    let trust_entries = entry_list(&trust, "")?;
    let trust_destination = work.join("EXTERNAL_HEADERS/TrustCache");
    let trust_records = restore_all(&trust_entries, &trust_destination, trust_tag, "TrustCache", workers, fetch)?;

    let previous = sources.join("xnu-restored-headers.json");
    let existing = if previous.exists() {
        let data = std::fs::read(&previous).with_context(|| previous.display().to_string())?;
        parse_bytes(&data, &previous.display().to_string())?
            .as_list()
            .map(<[Value]>::to_vec)
            .ok_or_else(|| anyhow!("{}: not a list", previous.display()))?
    } else {
        Vec::new()
    };
    let restored = driverkit_records.len() + trust_records.len();
    let records =
        merge_records(&existing, &driverkit_records.iter().chain(&trust_records).cloned().collect::<Vec<_>>())?;
    let text = json::dumps(&Value::List(records), Some(2), false) + "\n";
    oneios_common::atomic_write(&previous, text.as_bytes())?;
    println!("Restored {restored} omitted public headers from Apple; blob hashes verified");
    Ok(Summary { driverkit: driverkit_records.len(), trustcache: trust_records.len() })
}

fn token_for<'a>(url: &str, token: Option<&'a str>) -> Option<&'a str> {
    let host = url.strip_prefix("https://").and_then(|rest| rest.split('/').next())?;
    matches!(host, "api.github.com" | "raw.githubusercontent.com").then_some(token).flatten()
}

fn http_fetch(token: Option<String>) -> impl Fn(&str) -> Result<Vec<u8>> + Sync {
    move |url| {
        let agent = ureq::AgentBuilder::new()
            .user_agent("unixnu-prepare-xnu-source")
            .timeout(Duration::from_secs(60))
            // Do not forward a GitHub bearer token to a redirect's different host.
            .redirects(0)
            .build();
        for attempt in 0..4 {
            let mut request = agent.get(url);
            if let Some(token) = token_for(url, token.as_deref()) {
                request = request.set("Authorization", &format!("Bearer {token}"));
            }
            let result = match request.call() {
                Ok(response) => {
                    let mut data = Vec::new();
                    response.into_reader().read_to_end(&mut data).with_context(|| format!("read {url}")).map(|_| data)
                }
                Err(error) => Err(anyhow!("{url}: {error}")),
            };
            match result {
                Ok(data) => return Ok(data),
                Err(error) if attempt == 3 => return Err(error),
                Err(_) => job::nap(Duration::from_secs(1 << attempt))
                    .map_err(|stop| anyhow!("download retry stopped: {stop}"))?,
            }
        }
        unreachable!("four attempts return or retry")
    }
}

fn env_or(name: &str, default: &str) -> String {
    std::env::var(name).ok().filter(|value| !value.is_empty()).unwrap_or_else(|| default.to_owned())
}

fn requested_jobs() -> Result<usize> {
    if let Some(value) = std::env::var_os("UNIXNU_SOURCE_JOBS") {
        return value
            .to_str()
            .and_then(|text| text.parse::<usize>().ok())
            .filter(|jobs| *jobs > 0)
            .ok_or_else(|| anyhow!("UNIXNU_SOURCE_JOBS must be a positive integer"));
    }
    if job::jobs_given() {
        return Ok(job::jobs());
    }
    if let Some(value) = std::env::var_os("JOBS") {
        return value
            .to_str()
            .and_then(|text| text.parse::<usize>().ok())
            .filter(|jobs| *jobs > 0)
            .ok_or_else(|| anyhow!("JOBS must be a positive integer"));
    }
    Ok(std::thread::available_parallelism().map_or(1, usize::from))
}

pub fn prepare(tree: &Path, jobs: usize) -> Result<Summary> {
    let token = std::env::var("GITHUB_TOKEN")
        .ok()
        .filter(|value| !value.is_empty())
        .or_else(|| std::env::var("GH_TOKEN").ok().filter(|value| !value.is_empty()));
    prepare_with_fetch(
        tree,
        &env_or("UNIXNU_DRIVERKIT_TAG", DRIVERKIT_TAG),
        &env_or("UNIXNU_TRUSTCACHE_TAG", TRUSTCACHE_TAG),
        jobs,
        &http_fetch(token),
    )
}

pub fn main(tree: &Path) -> Result<i32> {
    prepare(tree, requested_jobs()?)?;
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn temporary(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("oneios-source-prepare-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn entry_json(name: &str, url: &str, data: &[u8]) -> Value {
        let mut entry = Value::dict();
        entry.set("name", name);
        entry.set("type", "file");
        entry.set("download_url", url);
        entry.set("sha", git_blob_sha1(data));
        entry
    }

    #[test]
    fn blob_hash_and_token_scope_match_the_source_contract() {
        assert_eq!(git_blob_sha1(b"hello\n"), "ce013625030ba8dba906f756967f9e9ca394464a");
        assert_eq!(token_for("https://api.github.com/x", Some("secret")), Some("secret"));
        assert_eq!(token_for("https://raw.githubusercontent.com/x", Some("secret")), Some("secret"));
        assert_eq!(token_for("https://example.com/api.github.com", Some("secret")), None);
        assert_eq!(token_for("http://api.github.com/x", Some("secret")), None);
    }

    #[test]
    fn restore_checks_the_blob_and_keeps_record_order() {
        let dir = temporary("restore");
        let entries = vec![
            Entry::from_json(&entry_json("b.h", "memory:b", b"bravo\n"), "").unwrap().unwrap(),
            Entry::from_json(&entry_json("a.h", "memory:a", b"alpha\n"), "crypto/").unwrap().unwrap(),
        ];
        let files = HashMap::from([("memory:a", b"alpha\n".to_vec()), ("memory:b", b"bravo\n".to_vec())]);
        let fetch = |url: &str| files.get(url).cloned().ok_or_else(|| anyhow!("missing {url}"));
        let records = restore_all(&entries, &dir, "xnu-test", "fixture", 2, &fetch).unwrap();
        let names: Vec<&str> = records.iter().filter_map(|r| r.get("name").and_then(Value::as_str)).collect();
        assert_eq!(names, ["b.h", "crypto/a.h"], "input order, not completion order");
        assert_eq!(std::fs::read(dir.join("b.h")).unwrap(), b"bravo\n");
        assert_eq!(std::fs::read(dir.join("crypto/a.h")).unwrap(), b"alpha\n");
        assert!(restore_all(&entries, &dir, "xnu-test", "fixture", 2, &|_| panic!("cached files downloaded again"))
            .unwrap()
            .is_empty());

        let mut bad = entry_json("bad.h", "memory:bad", b"expected");
        bad.set("sha", "0000000000000000000000000000000000000000");
        let bad = Entry::from_json(&bad, "").unwrap().unwrap();
        let error = restore(&bad, &dir, "xnu-test", &|_| Ok(b"actual".to_vec())).unwrap_err();
        assert!(error.to_string().contains("Git blob hash mismatch"));
        assert!(!dir.join("bad.h").exists());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn merge_is_stable_and_replaces_an_older_record() {
        let mut old_a = Value::dict();
        old_a.set("name", "a.h");
        old_a.set("source_tag", "old");
        let mut old_b = Value::dict();
        old_b.set("name", "b.h");
        old_b.set("source_tag", "old");
        let mut new_a = Value::dict();
        new_a.set("name", "a.h");
        new_a.set("source_tag", "new");
        let mut new_c = Value::dict();
        new_c.set("name", "c.h");
        new_c.set("source_tag", "new");
        let merged = merge_records(&[old_a, old_b], &[new_c, new_a]).unwrap();
        let names: Vec<&str> = merged.iter().filter_map(|r| r.get("name").and_then(Value::as_str)).collect();
        assert_eq!(names, ["a.h", "b.h", "c.h"]);
        assert_eq!(merged[0].get("source_tag").and_then(Value::as_str), Some("new"));
        assert_eq!(merged[2].get("source_tag").and_then(Value::as_str), Some("new"));
    }

    #[test]
    fn full_fixture_restores_driverkit_crypto_and_trustcache() {
        let dir = temporary("full");
        std::fs::create_dir_all(dir.join(".cache/xnu-work/iokit/DriverKit")).unwrap();
        let files = HashMap::from([
            ("https://raw.test/root.h", b"root\n".to_vec()),
            ("https://raw.test/crypto.h", b"crypto\n".to_vec()),
            ("https://raw.test/trust.h", b"trust\n".to_vec()),
        ]);
        let lists = HashMap::from([
            (
                format!("{API_ROOT}/iokit/DriverKit?ref=xnu-test"),
                json::dumps(
                    &Value::List(vec![entry_json("root.h", "https://raw.test/root.h", b"root\n")]),
                    None,
                    false,
                )
                .into_bytes(),
            ),
            (
                format!("{API_ROOT}/iokit/DriverKit/crypto?ref=xnu-test"),
                json::dumps(
                    &Value::List(vec![entry_json("crypto.h", "https://raw.test/crypto.h", b"crypto\n")]),
                    None,
                    false,
                )
                .into_bytes(),
            ),
            (
                format!("{API_ROOT}/EXTERNAL_HEADERS/TrustCache?ref=xnu-trust"),
                json::dumps(
                    &Value::List(vec![entry_json("trust.h", "https://raw.test/trust.h", b"trust\n")]),
                    None,
                    false,
                )
                .into_bytes(),
            ),
        ]);
        let fetch =
            |url: &str| files.get(url).or_else(|| lists.get(url)).cloned().ok_or_else(|| anyhow!("unexpected {url}"));
        let summary = prepare_with_fetch(&dir, "xnu-test", "xnu-trust", 2, &fetch).unwrap();
        assert_eq!(summary, Summary { driverkit: 2, trustcache: 1 });
        assert_eq!(std::fs::read(dir.join(".cache/xnu-work/iokit/DriverKit/crypto/crypto.h")).unwrap(), b"crypto\n");
        assert_eq!(std::fs::read(dir.join(".cache/xnu-work/EXTERNAL_HEADERS/TrustCache/trust.h")).unwrap(), b"trust\n");
        let record = dir.join(".cache/sources/xnu-restored-headers.json");
        let first = std::fs::read(&record).unwrap();
        let parsed = parse_bytes(&first, "record").unwrap();
        let names: Vec<&str> =
            parsed.as_list().unwrap().iter().filter_map(|r| r.get("name").and_then(Value::as_str)).collect();
        assert_eq!(names, ["root.h", "crypto/crypto.h", "trust.h"]);
        let cached = prepare_with_fetch(&dir, "xnu-test", "xnu-trust", 2, &|url| {
            if url.starts_with("https://raw.test/") {
                panic!("an existing header was downloaded: {url}")
            }
            fetch(url)
        })
        .unwrap();
        assert_eq!(cached, Summary::default());
        assert_eq!(std::fs::read(&record).unwrap(), first);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
