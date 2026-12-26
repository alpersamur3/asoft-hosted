// SPDX-License-Identifier: MIT
//! `oneios-tool a64`: ARM64 `arm64e` (PAC / LSE / RCpc / FP16 / DIT) -> `arm64` (ARMv8.0) binary & dyld-shared-cache
//! census, lowering, verification, preflight, and self-test toolchain for non-PAC Project Treble devices.
//!
//! Ported from `akshaynexus/iOSPlus10` (`tools/op10tool/src/`, branch `laurel-sprout`, MIT license).

pub mod a64;
pub mod a64test;
pub mod census;
pub mod dsc;
pub mod lower;
pub mod table;

use anyhow::{bail, Result};
use clap::Subcommand;
use std::path::PathBuf;

#[derive(Subcommand, Debug)]
pub enum Command {
    /// Census of a dyld shared cache and Mach-O tree on an ARMv8.0 CPU (needs llvm-mc): classes, LSE, PAC, slide info, layout
    Census {
        /// Main dyld_shared_cache_arm64e file (subcaches next to it)
        #[arg(long)]
        cache: Option<PathBuf>,
        /// Tree of Mach-O files; all arm64e slices are counted (repeatable)
        #[arg(long)]
        root: Vec<PathBuf>,
        /// Output folder
        #[arg(long)]
        out: PathBuf,
        /// Use at most N root files, evenly spaced (0 = all)
        #[arg(long, default_value_t = 0)]
        sample: usize,
        /// Count every arm64 slice, not only arm64e (for a lowered tree)
        #[arg(long)]
        all_slices: bool,
    },
    /// Write a lowered copy of a dyld shared cache or Mach-O tree for an ARMv8.0 CPU (never in place): PAC, RCpc, LSE/FP16 trampolines, DIT, auth rebases, new signatures
    Lower {
        /// Main dyld_shared_cache_arm64e file (subcaches next to it)
        #[arg(long)]
        cache: Option<PathBuf>,
        /// One Mach-O file or a tree of them (repeatable)
        #[arg(long)]
        macho: Vec<PathBuf>,
        /// New output folder (must be empty or absent unless --plan; optional when --runtime-table is set)
        #[arg(long, required_unless_present = "runtime_table")]
        out: Option<PathBuf>,
        /// Comma list: all, pac, rcpc, lse, sysreg, slide, fp16 (fcmp/fcmpe/fmov-imm on half registers)
        #[arg(long, default_value = "all")]
        rules: String,
        /// Code-signature page shift of the output (12 for a 4 KiB kernel; 0 keeps the file's own and rehashes in place)
        #[arg(long, default_value_t = 0)]
        page_shift: u32,
        /// Image never loaded on this device (substring, repeatable): its __text becomes trampoline space and it is not lowered
        #[arg(long)]
        dead_image: Vec<String>,
        /// Plan only: report the numbers and write no lowered output
        #[arg(long)]
        plan: bool,
        /// Write a compact binary A64T v1 runtime page-patch sidecar table (zero-slack only; never modifies or copies input files)
        #[arg(long, value_name = "FILE")]
        runtime_table: Option<PathBuf>,
    },
    /// Check a lowered copy against the original: only allowed word changes, trampolines valid on cortex-a73, signatures, slide chains
    Verify {
        /// Main cache file of the original
        #[arg(long)]
        orig: PathBuf,
        /// Output folder (or main cache file) of `a64 lower`
        #[arg(long)]
        lowered: PathBuf,
        /// Same list as `a64 lower --dead-image`
        #[arg(long)]
        dead_image: Vec<String>,
        /// Tree of the original Mach-O files: also check `lowered/macho`
        #[arg(long)]
        macho_orig: Option<PathBuf>,
    },
    /// Run dyld and kernel preflight checks on each file of a dyld shared cache, printing per-subcache failure reasons
    Preflight {
        /// Main cache file
        #[arg(long, value_name = "FILE", required_unless_present = "path")]
        cache: Option<PathBuf>,
        /// Positional main cache file (alternative to --cache)
        #[arg(value_name = "CACHE", conflicts_with = "cache")]
        path: Option<PathBuf>,
    },
    /// Run each LSE form and FP16 compare/fmov natively (qemu-aarch64 -cpu max) and through its trampoline (-cpu cortex-a53); compare every register, NZCV, FPSR, red zone, and memory
    Selftest {
        /// Extra words, one hex per line (`lse-words.txt` of `a64 lower`)
        #[arg(long)]
        words: Option<PathBuf>,
        /// Work folder (defaults to a temporary folder cleaned up on exit)
        #[arg(long)]
        out: Option<PathBuf>,
    },
}

fn run(command: Command) -> Result<()> {
    match command {
        Command::Census { cache, root, out, sample, all_slices } => {
            if cache.is_none() && root.is_empty() {
                bail!("pass --cache FILE and/or --root DIR");
            }
            census::run(cache.as_deref(), &root, &out, sample, all_slices)
        }
        Command::Lower { cache, macho, out, rules, page_shift, dead_image, plan, runtime_table } => {
            if cache.is_none() && macho.is_empty() {
                bail!("pass --cache FILE and/or --macho PATH");
            }
            if let Some(table_path) = runtime_table {
                lower::run_runtime_table(
                    cache.as_deref(),
                    &macho,
                    &table_path,
                    out.as_deref(),
                    &rules,
                    &dead_image,
                    plan,
                )?;
                Ok(())
            } else {
                let out = out.expect("clap requires --out unless --runtime-table is set");
                lower::run(cache.as_deref(), &macho, &out, &rules, page_shift, &dead_image, plan)
            }
        }
        Command::Verify { orig, lowered, dead_image, macho_orig } => {
            lower::verify(&orig, &lowered, &dead_image, macho_orig.as_deref())
        }
        Command::Preflight { cache, path } => {
            let target = cache.or(path).expect("clap ensures one of --cache or CACHE");
            lower::preflight(&target)
        }
        Command::Selftest { words, out } => match out {
            Some(dir) => a64test::run(words.as_deref(), &dir),
            None => a64test::run_in_temp(words.as_deref()),
        },
    }
}

pub fn main(command: Command) -> i32 {
    match run(command) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("oneios-tool a64: {e:#}");
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use clap::Parser;

    #[derive(Parser)]
    struct TestCli {
        #[command(subcommand)]
        cmd: Command,
    }

    #[test]
    fn cli_parses_all_subcommands() {
        assert!(matches!(
            TestCli::try_parse_from(["a64", "selftest"]).unwrap().cmd,
            Command::Selftest { words: None, out: None }
        ));
        assert!(matches!(
            TestCli::try_parse_from(["a64", "preflight", "--cache", "/tmp/dsc"]).unwrap().cmd,
            Command::Preflight { cache: Some(_), path: None }
        ));
        assert!(matches!(
            TestCli::try_parse_from(["a64", "preflight", "/tmp/dsc"]).unwrap().cmd,
            Command::Preflight { cache: None, path: Some(_) }
        ));
        assert!(matches!(
            TestCli::try_parse_from(["a64", "census", "--cache", "/tmp/dsc", "--out", "/tmp/out"]).unwrap().cmd,
            Command::Census { cache: Some(_), .. }
        ));
        assert!(matches!(
            TestCli::try_parse_from(["a64", "lower", "--macho", "/tmp/bin", "--out", "/tmp/out", "--plan"])
                .unwrap()
                .cmd,
            Command::Lower { out: Some(_), plan: true, runtime_table: None, .. }
        ));
        assert!(matches!(
            TestCli::try_parse_from(["a64", "lower", "--cache", "/tmp/dsc", "--runtime-table", "/tmp/a64.table"])
                .unwrap()
                .cmd,
            Command::Lower { cache: Some(_), out: None, runtime_table: Some(_), .. }
        ));
        assert!(matches!(
            TestCli::try_parse_from([
                "a64",
                "lower",
                "--cache",
                "/tmp/dsc",
                "--macho",
                "/tmp/bin",
                "--out",
                "/tmp/report",
                "--runtime-table",
                "/tmp/a64.table"
            ])
            .unwrap()
            .cmd,
            Command::Lower { cache: Some(_), out: Some(_), runtime_table: Some(_), .. }
        ));
        assert!(TestCli::try_parse_from(["a64", "lower", "--cache", "/tmp/dsc"]).is_err());
        assert!(matches!(
            TestCli::try_parse_from(["a64", "verify", "--orig", "/tmp/dsc", "--lowered", "/tmp/out"]).unwrap().cmd,
            Command::Verify { .. }
        ));
    }
}
