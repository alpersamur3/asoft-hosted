//! `oneios-tool corefp fetch --out DIR [--package PKG]... [--arch ARCH]`: download Apple Music's APKs
//! from APKPure into DIR for `oneios-tool image corefp-place --apk`, when Apple Music is not installed on the
//! phone. No install happens: the APKs are only read for `lib/arm64-v8a/libCoreFP.so`.
//!
//! The protocol is EFF apkeep's APKPure backend (external/Apkeep at the pin in scripts/setup/get-references.sh;
//! src/download_sources/apkpure.rs, MIT): a versions-page GET with the x-cv/x-sv/x-abis/x-gp headers, every
//! download-URL regex match in page order (newest builds first), then the first file that holds the arm64
//! library (an `.apk`, or an `.xapk` bundle when APKPure splits the build; `corefp-place --apk` reads either). The transfer is plain ureq (rustls, no OpenSSL) streaming GETs with
//! redirects: APKPure's CDN refuses the HEAD that oneios-image's transfer planner starts with (405), so the
//! resumable downloader cannot be used here; like apkeep, a failed file is retried from the start, at most
//! three attempts.
//!
//! APKPure is a third-party mirror: EFF's own usage note asks for explicit acknowledgement of the dangers
//! (upstream malware modification), so this command always behaves acknowledged (documented here, in the app's
//! confirm dialog and in docs/corefp.md) instead of taking it as an option. The fetched APKs are never
//! installed or trusted: `corefp-place` only extracts the library, whose CDHash the set's owner-trust.json
//! then pins.
//!
//! Lines, mirroring `sapd kit-fetch` (the app's root script reads the same way):
//!
//! ```text
//! @@APKFET file: <name> <sha256> <bytes>      one per downloaded file
//! @@APKFET fetched: <n> files                 (last line, matching `sapd kit-fetch`'s `@@KIT placed: N files`)
//! @@APKFET none: WHY                          (no arm64 build found; DIR left empty, exit 0)
//! @@APKFET error: WHY                         (exit 1)
//! ```
//!
//! Exit: 0 fetched (or `none`); 1 a refusal or a fault; 3 a wrong command line.

use anyhow::{bail, Context, Result};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::Duration;

/// The default Apple Music packages, Play's and the India listing's (OneiosCorefp.PACKAGES in the app).
const PACKAGES: &[&str] = &["com.apple.android.music", "com.apple.android.music.india"];
/// The ABI the guest needs (arm64e userland reads arm64-v8a).
const ARCH: &str = "arm64-v8a";
/// apkeep's versions endpoint (its APKPURE_VERSIONS_URL_FORMAT).
const VERSIONS_URL: &str = "https://api.pureapk.com/m/v3/cms/app_version?hl=en-US&package_name=";
/// apkeep's download-URL expression (its APKPURE_DOWNLOAD_URL_REGEX): group 1 the XAPKJ/APKJ marker,
/// group 2 the download URL.
const DOWNLOAD_URL_REGEX: &str =
    r"(X?APKJ)..(https?://(www\.)?[-a-zA-Z0-9@:%._\+~#=]{1,256}\.[a-zA-Z0-9()]{1,6}\b([-a-zA-Z0-9()@:%_\+.~#?&//=]*))";
/// A fetched APK larger than this is refused (Apple Music is tens of MB; same bound as the SAPD kit).
const SIZE_MAX: u64 = 1 << 30;

struct Opts {
    out: PathBuf,
    packages: Vec<String>,
    arch: String,
}

const USAGE: &str = "usage: oneios-tool corefp fetch --out DIR [--package PKG]... [--arch ARCH]
  download Apple Music's APKs from APKPure into DIR (an empty folder) for `oneios-tool image
  corefp-place --apk`: the newest build of --package (default com.apple.android.music, then
  com.apple.android.music.india) for --arch (default arm64-v8a). Writes only DIR (the files and
  nothing else); the last line is `@@APKFET fetched: ...`; `@@APKFET none: WHY` (DIR left empty)
  when no package has an arm64 build carrying the library; `@@APKFET error: WHY` (exit 1). Exit 3 for a wrong command line.";

fn parse(args: &[String]) -> Option<Opts> {
    let mut out = None;
    let mut packages = Vec::new();
    let mut arch = None;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--help" | "-h" => return None,
            "--out" => out = Some(PathBuf::from(it.next()?)),
            "--package" => packages.push(it.next()?.to_string()),
            "--arch" => arch = Some(it.next()?.to_string()),
            _ => return None,
        }
    }
    Some(Opts {
        out: out?,
        packages: if packages.is_empty() { PACKAGES.iter().map(|s| s.to_string()).collect() } else { packages },
        arch: arch.unwrap_or_else(|| ARCH.to_string()),
    })
}

fn agent() -> ureq::Agent {
    ureq::AgentBuilder::new().timeout_connect(Duration::from_secs(30)).timeout_read(Duration::from_secs(60)).build()
}

/// The versions page of one package (apkeep's headers, so the answer is the installable set for the ABI).
fn versions_page(agent: &ureq::Agent, base: &str, package: &str, arch: &str) -> Result<String> {
    let url = format!("{base}{package}");
    let mut last = String::new();
    for attempt in 1..=2u32 {
        match agent.get(&url).set("x-cv", "3172501").set("x-sv", "29").set("x-abis", arch).set("x-gp", "1").call() {
            Ok(response) if response.status() == 200 => {
                return response.into_string().map_err(|e| anyhow::anyhow!("{url}: {e}"))
            }
            Ok(response) => last = format!("{url}: HTTP {}", response.status()),
            Err(e) => last = format!("{url} (attempt {attempt}): {e}"),
        }
    }
    bail!("{last}")
}

/// Every download URL of the versions page, newest first, with whether APKPure marked it a split bundle (XAPKJ).
fn download_urls(page: &str) -> Vec<(bool, String)> {
    let Ok(re) = regex::Regex::new(DOWNLOAD_URL_REGEX) else { return Vec::new() };
    re.captures_iter(page)
        .filter_map(|caps| {
            let url = caps.get(2)?.as_str().to_string();
            Some((caps.get(1).is_some_and(|m| m.as_str() == "XAPKJ"), url))
        })
        .collect()
}

/// Stream one URL into `dest` (up to three attempts, from the start; redirects followed).
fn download(agent: &ureq::Agent, url: &str, dest: &Path) -> Result<u64> {
    let mut last = String::new();
    for attempt in 1..=3u32 {
        let _ = std::fs::remove_file(dest);
        match (|| -> Result<u64> {
            let response = agent.get(url).call().map_err(|e| anyhow::anyhow!("{url}: {e}"))?;
            if response.status() != 200 {
                bail!("{url}: HTTP {}", response.status());
            }
            let mut reader = response.into_reader();
            let mut out = std::fs::File::create(dest).with_context(|| format!("write {}", dest.display()))?;
            let mut bytes = 0u64;
            let mut buf = vec![0u8; 1 << 20];
            loop {
                let read = reader.read(&mut buf).with_context(|| format!("read {url}"))?;
                if read == 0 {
                    break;
                }
                bytes += read as u64;
                if bytes > SIZE_MAX {
                    bail!("{} is over the 1 GiB limit", dest.display());
                }
                std::io::Write::write_all(&mut out, &buf[..read])
                    .with_context(|| format!("write {}", dest.display()))?;
            }
            if bytes == 0 {
                bail!("{url} downloaded nothing");
            }
            Ok(bytes)
        })() {
            Ok(bytes) => return Ok(bytes),
            Err(e) => {
                let _ = std::fs::remove_file(dest);
                last = format!("{e:#}");
                if attempt == 3 {
                    break;
                }
            }
        }
    }
    bail!("{last}")
}

fn sha256_file(path: &Path) -> Result<String> {
    Ok(oneios_common::sha256_hex(&std::fs::read(path).with_context(|| format!("read {}", path.display()))?))
}

/// How many page entries to try: the page lists the newest builds first, and the first entries of one
/// version are its ABI splits (only one carries the arm64 library).
const MAX_VARIANTS: usize = 4;

/// Fetch one package's newest arm64 build for the ABI into `out`; the downloaded file's name, or None when no
/// listed build carries the arm64 library. The page's entries are tried in order and a build without
/// `lib/arm64-v8a/libCoreFP.so` (a 32-bit split, an x86 build) is deleted again, so an arm64-first page costs
/// one download and a wrong-arch-first page costs one per older split.
fn fetch_package(agent: &ureq::Agent, base: &str, package: &str, arch: &str, out: &Path) -> Result<Option<String>> {
    let page = versions_page(agent, base, package, arch)?;
    for (bundle, url) in download_urls(&page).into_iter().take(MAX_VARIANTS) {
        let name = if bundle { format!("{package}.xapk") } else { format!("{package}.apk") };
        let dest = out.join(&name);
        if dest.exists() {
            bail!("{} is already there: fetch into an empty folder", dest.display());
        }
        if download(agent, &url, &dest).is_err() {
            continue;
        }
        if crate::unpack::find_corefp(&dest).is_ok() {
            return Ok(Some(name));
        }
        let _ = std::fs::remove_file(&dest);
    }
    Ok(None)
}

/// `oneios-tool corefp fetch ARGS...`; the exit status (0 fetched or nothing to do, 1 `@@APKFET error:`,
/// 3 a wrong command line).
pub fn main(args: &[String]) -> i32 {
    let run = || -> Result<String, String> {
        let o = parse(args).ok_or_else(|| USAGE.to_string()).map_err(|u| format!("usage: {u}"))?;
        std::fs::create_dir_all(&o.out).map_err(|e| format!("{}: {e}", o.out.display()))?;
        if std::fs::read_dir(&o.out).map_err(|e| format!("{}: {e}", o.out.display()))?.next().is_some() {
            return Err(format!("{} is not an empty folder", o.out.display()));
        }
        let agent = agent();
        let mut fetched: Vec<(String, String, u64)> = Vec::new();
        for package in &o.packages {
            match fetch_package(&agent, VERSIONS_URL, package, &o.arch, &o.out) {
                Ok(None) => {}
                Ok(Some(name)) => {
                    let path = o.out.join(&name);
                    let bytes = std::fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
                    let sha = sha256_file(&path).map_err(|e| format!("{e:#}"))?;
                    println!("@@APKFET file: {name} {sha} {bytes}");
                    fetched.push((name, sha, bytes));
                }
                Err(why) => return Err(format!("{package}: {why:#}")),
            }
            if !fetched.is_empty() {
                break;
            }
        }
        if fetched.is_empty() {
            return Ok("@@APKFET none: no arm64 build of the packages holds lib/arm64-v8a/libCoreFP.so".to_string());
        }
        let bytes: u64 = fetched.iter().map(|(_, _, b)| b).sum();
        let names: Vec<&str> = fetched.iter().map(|(n, _, _)| n.as_str()).collect();
        println!("corefp-fetch: {} files; {} bytes ({}, {})", fetched.len(), bytes, names.join(", "), o.arch);
        Ok(format!("@@APKFET fetched: {} files", fetched.len()))
    };
    match run() {
        Ok(line) => {
            println!("{line}");
            0
        }
        Err(why) => {
            if why.starts_with("usage: ") {
                eprintln!("{}", why.strip_prefix("usage: ").unwrap_or(&why));
                3
            } else {
                println!("@@APKFET error: {why}");
                1
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(words: &[&str]) -> Vec<String> {
        words.iter().map(|s| s.to_string()).collect()
    }

    #[test]
    fn the_command_line_defaults_and_refusals() {
        let o = parse(&args(&["--out", "d"])).unwrap();
        assert_eq!(o.out, PathBuf::from("d"));
        assert_eq!(
            o.packages,
            vec!["com.apple.android.music".to_string(), "com.apple.android.music.india".to_string()]
        );
        assert_eq!(o.arch, "arm64-v8a");
        let o = parse(&args(&["--out", "d", "--package", "com.example.app", "--arch", "x86"])).unwrap();
        assert_eq!(o.packages, vec!["com.example.app".to_string()]);
        assert_eq!(o.arch, "x86");
        assert!(parse(&args(&[])).is_none(), "no --out");
        assert!(parse(&args(&["--out"])).is_none(), "a missing value");
        assert!(parse(&args(&["--out", "d", "--nope"])).is_none(), "an unknown flag");
        assert!(parse(&args(&["-h"])).is_none(), "help is usage, not a run");
    }

    #[test]
    fn the_download_urls_come_newest_first() {
        let page = "v4.7.1:ab12 XAPKJabhttps://download.apkpure.com/v4.7.1/app.xapk then v4.7.0:cd34 APKJabhttps://download.apkpure.com/v4.7.0/app.apk";
        assert_eq!(
            download_urls(page),
            vec![
                (true, "https://download.apkpure.com/v4.7.1/app.xapk".to_string()),
                (false, "https://download.apkpure.com/v4.7.0/app.apk".to_string()),
            ],
            "every match in page order, XAPKJ marking the split bundles"
        );
        assert!(download_urls("no versions here").is_empty());
    }

    /// Two garbage builds are skipped and deleted, so the fetch reports none and leaves no files behind.
    #[test]
    fn builds_without_the_library_are_skipped() {
        let bad: Vec<u8> = (0..1024u32).map(|i| (i % 251) as u8).collect();
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let served = std::sync::Arc::new(bad);
        let handle = std::thread::spawn(move || {
            for stream in listener.incoming().take(5) {
                let mut stream = stream.unwrap();
                let mut head = Vec::new();
                let mut byte = [0u8; 1];
                use std::io::Read;
                while head.len() < 4096 {
                    if stream.read_exact(&mut byte).is_err() {
                        break;
                    }
                    head.push(byte[0]);
                    if head.ends_with(b"\r\n\r\n") {
                        break;
                    }
                }
                let head = String::from_utf8_lossy(&head);
                let path = head.split_whitespace().nth(1).unwrap_or("/").to_string();
                let response: Vec<u8> = if path.starts_with("/v?") {
                    let a = format!("http://127.0.0.1:{port}/a.apk");
                    let b = format!("http://127.0.0.1:{port}/b.apk");
                    let body = format!("v9.9.9:ab12 XAPKJab{a} tail v9.9.9:cd34 XAPKJab{b} tail");
                    format!("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len())
                        .into_bytes()
                } else if path == "/a.apk" {
                    format!("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{port}/ra\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").into_bytes()
                } else if path == "/b.apk" {
                    format!("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{port}/rb\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").into_bytes()
                } else {
                    let mut response =
                        format!("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", served.len())
                            .into_bytes();
                    response.extend_from_slice(&served);
                    response
                };
                use std::io::Write;
                let _ = stream.write_all(&response);
            }
        });
        let dir = std::env::temp_dir().join(format!("oneios-corefp-fetch-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let agent = agent();
        let base = format!("http://127.0.0.1:{port}/v?p=");
        assert!(fetch_package(&agent, &base, "com.example.app", "arm64-v8a", &dir).expect("fetch runs").is_none());
        assert!(std::fs::read_dir(&dir).unwrap().next().is_none(), "rejected builds leave no files");
        handle.join().unwrap();
        let _ = std::fs::remove_dir_all(&dir);
    }
}
