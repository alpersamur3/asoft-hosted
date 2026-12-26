//! Build the hosted kernel and its audited collection for one iOS build.

use clap::{Args as ClapArgs, ValueEnum};
use oneios_common::{job, json};
use std::fs::{self, OpenOptions};
use std::path::{Path, PathBuf};

#[derive(Clone, Copy, Debug, ValueEnum)]
pub enum Crypto {
    Original,
    Source,
}

#[derive(ClapArgs, Debug)]
pub struct Args {
    /// iOS build or full hosted OS profile name
    #[arg(long, default_value = "24B156")]
    pub profile: String,
    /// Build work tree name, with the iOS build appended
    #[arg(long, default_value = "cli")]
    pub out: String,
    /// Corecrypto provider for the hosted kernel
    #[arg(long, value_enum, default_value = "original")]
    pub crypto: Crypto,
    /// Build and use a RELEASE reference (or use reference.macho beside --kernel)
    #[arg(long)]
    pub reference: bool,
    /// Compile xnu.macho only
    #[arg(long, conflicts_with = "kernel")]
    pub no_prelink: bool,
    /// Prelink an existing hosted xnu.macho instead of compiling one
    #[arg(long, value_name = "FILE")]
    pub kernel: Option<PathBuf>,
}

fn profile(name: &str) -> Result<(&'static str, &'static str, &'static str), String> {
    match name {
        "24A446" | "ios-27.0.1-24A446" => Ok(("24A446", "ios-27.0.1-24A446", "ios-27.0.1-iPhone18,2.toml")),
        "24B156" | "ios-27.2.1-24B156" => Ok(("24B156", "ios-27.2.1-24B156", "ios-27.2.1-iPhone18,2.toml")),
        _ => Err(format!("unsupported hosted profile {name:?}; choose 24A446 or 24B156")),
    }
}

fn text(path: &Path) -> Result<&str, String> {
    path.to_str().ok_or_else(|| format!("path is not UTF-8: {}", path.display()))
}

fn prepare_inputs(root: &Path, build: &str, profile: &str, pin: &str, jobs: usize) -> Result<PathBuf, String> {
    let out = root.join("out/kernel-inputs").join(build);
    let cache = out.join("kernelcache.macho");
    let tree = out.join("devicetree.bin");
    if cache.is_file() && tree.is_file() && oneios_image::sha256_of(text(&cache)?).map_err(|e| e.to_string())? == pin {
        println!("build kernel: using decoded inputs in {}", out.display());
        return Ok(cache);
    }

    let members = oneios_image::profile_text(profile, "members").map_err(|e| e.to_string())?;
    let member = |role| {
        members
            .lines()
            .filter_map(|line| {
                let mut fields = line.split('\t');
                let name = fields.next()?;
                let local = fields.nth(1)?;
                (name == role).then_some(local)
            })
            .next()
            .ok_or_else(|| format!("{profile}: no {role} member"))
    };
    let cache_member = member("kernelcache")?;
    let tree_member = member("devicetree")?;
    let have_members = |dir: &Path| dir.join(cache_member).is_file() && dir.join(tree_member).is_file();
    let user_inputs = std::env::var_os("INPUTS").map(PathBuf::from);
    let full = user_inputs.as_ref().map(|dir| root.join(dir)).unwrap_or_else(|| root.join("inputs").join(build));
    let inputs = if have_members(&full) || user_inputs.is_some() { full } else { out.join("ipsw") };
    if !have_members(&inputs) {
        println!("build kernel: fetching the {build} kernel and device tree inputs");
        oneios_image::fetch(profile, text(&inputs)?, jobs, Some("kernelcache,devicetree,buildmanifest"), None, true)
            .map_err(|e| e.to_string())?;
    }

    fs::create_dir_all(&out).map_err(|e| format!("{}: {e}", out.display()))?;
    let decode = |input, output: &Path| -> Result<_, String> {
        let mut tmp = output.as_os_str().to_os_string();
        tmp.push(".partial");
        let tmp = job::temp(PathBuf::from(tmp));
        let note = oneios_image::im4p::cmd(text(&inputs.join(input))?, text(tmp.path())?).map_err(|e| e.to_string())?;
        let sha = oneios_image::sha256_of(text(tmp.path())?).map_err(|e| e.to_string())?;
        Ok((tmp, sha, note))
    };
    let cache_task = || decode(cache_member, &cache);
    let tree_task = || decode(tree_member, &tree);
    let (cache_result, tree_result) =
        if jobs > 1 { rayon::join(cache_task, tree_task) } else { (cache_task(), tree_task()) };
    let (decoded_cache, cache_hash, cache_note) = cache_result?;
    let (decoded_tree, tree_hash, tree_note) = tree_result?;
    if cache_hash != pin {
        return Err(format!("{build} kernelcache has sha256 {cache_hash}, expected {pin}"));
    }
    println!("{cache_note}\n{tree_note}");
    for (tmp, output) in [(decoded_cache, &cache), (decoded_tree, &tree)] {
        fs::rename(tmp.path(), output).map_err(|e| format!("{}: {e}", output.display()))?;
        tmp.keep();
    }
    let sums = format!("{cache_hash}  kernelcache.macho\n{tree_hash}  devicetree.bin\n");
    let sums_temp = job::temp(out.join("SHA256SUMS.partial"));
    fs::write(sums_temp.path(), sums).map_err(|e| format!("{}: {e}", sums_temp.path().display()))?;
    fs::rename(sums_temp.path(), out.join("SHA256SUMS")).map_err(|e| format!("{}: {e}", out.display()))?;
    Ok(cache)
}

pub fn run(args: Args, root: &Path) -> Result<(), String> {
    let jobs = if job::jobs_given() {
        job::jobs()
    } else if let Some(value) = std::env::var_os("JOBS") {
        value
            .to_str()
            .and_then(|s| s.parse().ok())
            .filter(|n| *n > 0)
            .ok_or_else(|| "JOBS must be a positive integer".to_owned())?
    } else {
        std::thread::available_parallelism().map_or(1, usize::from)
    };
    // The nested prelink algorithms use Rayon. Scope their worker count here so it
    // matches the compiler job budget, including legacy JOBS overrides.
    rayon::ThreadPoolBuilder::new()
        .num_threads(jobs)
        .build()
        .map_err(|e| format!("could not start {jobs} kernel build workers: {e}"))?
        .install(|| run_with_jobs(args, root, jobs))
}

fn run_with_jobs(args: Args, root: &Path, jobs: usize) -> Result<(), String> {
    let root = root.canonicalize().map_err(|e| format!("{}: {e}", root.display()))?;
    let (build, os, ipsw) = profile(&args.profile)?;
    if args.out.is_empty() || !args.out.bytes().all(|c| c.is_ascii_alphanumeric() || b"-_".contains(&c)) {
        return Err("--out must be a name containing only ASCII letters, digits, hyphens, or underscores".into());
    }
    if std::env::var_os("X18").is_some_and(|value| !value.is_empty()) && !args.no_prelink {
        return Err("X18 rewriting is only supported by kernel/prelink/build.sh".into());
    }

    let name = format!("{}-{build}", args.out);
    let output = root.join("out/kernel");
    fs::create_dir_all(&output).map_err(|e| format!("{}: {e}", output.display()))?;
    // Bootstrap stages profiles and patches in a shared pinned source checkout.
    let lock_path = output.join(".oneios-tool-build.lock");
    let lock = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(&lock_path)
        .map_err(|e| format!("{}: {e}", lock_path.display()))?;
    lock.try_lock().map_err(|e| format!("could not lock {}: {e}", lock_path.display()))?;
    let cache = if args.no_prelink {
        None
    } else {
        oneios_common::job::step("kernel inputs");
        let pin_path = root.join("kernel/unixnu/profiles/os").join(os).join("profile.toml");
        let pin = oneios_prelink::build::pinned(text(&pin_path)?).map_err(|e| format!("{e:#}"))?;
        Some(prepare_inputs(&root, build, text(&root.join("profiles").join(ipsw))?, &pin, jobs)?)
    };

    let kernel = if let Some(kernel) = args.kernel {
        // Explicit CLI paths are relative to the caller's working directory.
        let kernel = kernel.canonicalize().map_err(|e| format!("{}: {e}", kernel.display()))?;
        let mut record = kernel.as_os_str().to_os_string();
        record.push(".build.json");
        let record = PathBuf::from(record);
        if record.is_file() {
            let metadata = json::load(&record).map_err(|e| format!("{}: {e}", record.display()))?;
            if metadata.get("profile").and_then(|value| value.as_str()) != Some(os) {
                return Err(format!("{} does not record profile {os}", record.display()));
            }
        }
        kernel
    } else {
        let tool = std::env::current_exe().map_err(|e| format!("find oneios-tool executable: {e}"))?;
        let (crypto, hosted_crypto) = match args.crypto {
            Crypto::Original => ("original", oneios_kernel::hosted_build::Crypto::Original),
            Crypto::Source => ("source", oneios_kernel::hosted_build::Crypto::Source),
        };
        println!("build kernel: compiling hosted {os} ({crypto} corecrypto, {jobs} jobs)");
        oneios_common::job::step("hosted kernel compile");
        oneios_kernel::hosted_build::run(&oneios_kernel::hosted_build::Config {
            root: &root,
            name: &name,
            profile: os,
            jobs,
            crypto: hosted_crypto,
            reference: args.reference,
            tool: &tool,
        })
        .map_err(|e| format!("{e:#}"))?
    };

    let Some(cache) = cache else { return Ok(()) };
    let repo = text(&root)?;
    let inputs = oneios_imagebuild::Prelink::from_repo(text(&kernel)?, repo, build);
    let xnuprelink = match std::env::var_os("XNUPRELINK") {
        Some(path) => text(&root.join(path))?.to_owned(),
        None => inputs.xnuprelink,
    };
    let reference = args.reference.then(|| kernel.with_file_name("reference.macho"));
    oneios_prelink::build::run(oneios_prelink::build::Args {
        kernel: inputs.xnu,
        kernelcache: text(&cache)?.to_owned(),
        profile: inputs.profile,
        reviewed: inputs.reviewed,
        more_reviewed: inputs.more_reviewed,
        pairs: inputs.pairs,
        stubs: inputs.stubs,
        xnuprelink,
        reference: reference.as_deref().map(text).transpose()?.map(str::to_owned),
        out: text(&output.join(format!("{build}-{}", args.out)))?.to_owned(),
        repo: Some(repo.to_owned()),
        no_git: false,
        oneios_commit: None,
        xnuprelink_commit: None,
        remove_work: false,
    })
    .map_err(|e| format!("{e:#}"))
}

pub fn main(args: Args, root: &Path) -> i32 {
    match run(args, root) {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("build kernel: {error}");
            1
        }
    }
}
