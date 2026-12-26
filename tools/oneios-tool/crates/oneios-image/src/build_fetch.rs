//! Download and prepare the local inputs of an image build.

use std::fs;
use std::path::{Path, PathBuf};

use clap::Args;
use rayon::prelude::*;

use crate::aea_decrypt::{aea_decrypt, profile_pin, AeaKey, AeaOptions};
use crate::profile::load_profile;

#[derive(Args)]
pub struct FetchArgs {
    /// OneiOS IPSW profile.
    profile: String,
    /// Output directory (default: inputs/<build> in the source checkout).
    #[arg(long)]
    indir: Option<PathBuf>,
    /// Only compare the profile with the IPSW.
    #[arg(long)]
    list: bool,
    /// Comma-separated profile member roles.
    #[arg(long)]
    only: Option<String>,
    /// Alternate local IPSW or URL.
    #[arg(long)]
    source: Option<String>,
    /// Keep the authenticated AEA inputs after decryption.
    #[arg(long)]
    keep_aea: bool,
    /// Concurrent HTTP range connections per member.
    #[arg(short = 'j', long, value_parser = clap::value_parser!(u16).range(1..=128))]
    connections: Option<u16>,
}

pub fn run(args: FetchArgs, root: Option<&Path>) -> Result<(), String> {
    let profile = load_profile(&args.profile).map_err(|e| e.to_string())?;
    if args.list {
        crate::ipsw::cmd_check_ipsw(&args.profile, args.source.as_deref()).map_err(|e| e.to_string())?;
        return Ok(());
    }
    let indir = args
        .indir
        .or_else(|| root.map(|root| root.join("inputs").join(profile.text("os", "build"))))
        .ok_or("specify --indir or run from a OneiOS source checkout")?;
    let indir_text = indir.to_str().ok_or("input directory must be UTF-8")?;
    let roles: Option<Vec<_>> = args.only.as_deref().map(|value| value.split(',').collect());
    if let Some(roles) = &roles {
        for role in roles {
            if profile.member_of(role).is_none() {
                return Err(format!("unknown member role {role:?}"));
            }
        }
    }
    let cpus = std::thread::available_parallelism().map_or(1, usize::from);
    let jobs = if oneios_common::job::jobs_given() { oneios_common::job::jobs() } else { cpus };
    let connections = args.connections.map_or(jobs, usize::from);
    fs::create_dir_all(&indir).map_err(|e| format!("{}: {e}", indir.display()))?;
    let lock_path = indir.join(".oneios-fetch.lock");
    let lock = fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(&lock_path)
        .map_err(|e| format!("{}: {e}", lock_path.display()))?;
    lock.try_lock().map_err(|e| format!("{}: {e}", lock_path.display()))?;
    let needs_aea = profile.members().iter().any(|member| {
        crate::py::truthy(member.get("aea")) && !indir.join(crate::profile::input_name(member)).is_file()
    });
    if args.only.is_none() && needs_aea {
        let required = profile.table("ipsw").get("need_gib").and_then(crate::py::as_int).unwrap_or(30);
        if let Some(free) = crate::aea_decrypt::free_bytes(&indir) {
            let free = free >> 30;
            if i128::from(free) < required {
                return Err(format!("{} has {free} GiB free; the profile asks for {required} GiB", indir.display()));
            }
        }
    }
    crate::fetch(&args.profile, indir_text, connections, args.only.as_deref(), args.source.as_deref(), true)
        .map_err(|e| e.to_string())?;

    // Each AEA decode uses the full CPU budget. Serialize the two decodes so the
    // shared key cache and inputs.json have a single writer, and avoid doubling
    // the temporary space and worker count.
    for member in profile.members() {
        let role = member.get("role").and_then(|v| v.as_str()).unwrap_or("");
        if roles.as_ref().is_some_and(|roles| !roles.contains(&role)) || !crate::py::truthy(member.get("aea")) {
            continue;
        }
        let path = member.get("path").and_then(|v| v.as_str()).ok_or("missing IPSW member path")?;
        let encrypted = indir.join(crate::py::basename(path));
        if !encrypted.is_file() {
            continue;
        }
        let plain = indir.join(crate::profile::input_name(member));
        let enc = encrypted.to_str().ok_or("encrypted member path must be UTF-8")?;
        let out = plain.to_str().ok_or("decrypted member path must be UTF-8")?;
        aea_decrypt(
            enc,
            out,
            &AeaOptions {
                key: AeaKey::Service { cache: Some(indir.join(".aea-keys")) },
                jobs,
                resume: true,
                plain_sha256: profile_pin(&args.profile, enc).map_err(|e| e.to_string())?,
                log: &|line| println!("{line}"),
                embedded: false,
            },
        )
        .map_err(|e| e.to_string())?;
        crate::record_plain_input(indir_text, role, out).map_err(|e| e.to_string())?;
        if !args.keep_aea {
            fs::remove_file(&encrypted).map_err(|e| format!("{}: {e}", encrypted.display()))?;
        }
    }
    write_sums(&indir)?;
    println!("inputs of {} are in {}", profile.text("os", "name"), indir.display());
    Ok(())
}

fn write_sums(indir: &Path) -> Result<(), String> {
    let mut paths = Vec::new();
    let mut bytes = 0u64;
    for entry in fs::read_dir(indir).map_err(|e| format!("{}: {e}", indir.display()))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let name = entry.file_name();
        let name = name.to_str().ok_or("input file name must be UTF-8")?;
        if matches!(name, "SHA256SUMS" | ".oneios-fetch.lock")
            || name.starts_with("inputs.json")
            || name.contains(".part")
        {
            continue;
        }
        if entry.file_type().map_err(|e| e.to_string())?.is_file() {
            bytes = bytes.saturating_add(entry.metadata().map_err(|e| e.to_string())?.len());
            paths.push((name.to_owned(), entry.path()));
        }
    }
    paths.sort_unstable_by(|a, b| a.0.cmp(&b.0));
    oneios_common::job::begin("input checksums", "bytes", bytes);
    let lines: Result<Vec<_>, String> = paths
        .par_iter()
        .map(|(name, path)| {
            let path = path.to_str().ok_or("input file path must be UTF-8")?;
            let digest = crate::sha256_of(path).map_err(|e| e.to_string())?;
            Ok(format!("{digest}  {name}\n"))
        })
        .collect();
    oneios_common::job::end();
    let path = indir.join("SHA256SUMS");
    oneios_common::atomic_write(&path, lines?.concat().as_bytes()).map_err(|e| format!("{}: {e}", path.display()))
}
