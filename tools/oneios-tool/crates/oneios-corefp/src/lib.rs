//! `oneios-tool corefp`: Apple Music's shared objects (libCoreFP.so and its
//! siblings) on Linux — the extraction from an APK, the dependency surface, and
//! the bootstrap that loads the library and runs its init path (JNI_OnLoad)
//! under qemu-aarch64.  tools/oneios-tool/README.md "corefp".
//!
//! Exit status: 0 done; 1 a refused check or an unreadable file; 2 a wrong
//! command line; 3 the bootstrap stub's own failure (an unbound symbol or a
//! missing init export), a failing qemu run, or no way to build the stub.

pub mod boot;
pub mod deps;
pub mod elf;
pub mod fetch;
pub mod patch;
pub mod place;
pub mod run;
pub mod selectors;
pub mod unpack;

use clap::{Args, Subcommand};
use std::path::PathBuf;

#[derive(Subcommand, Debug)]
pub enum Command {
    /// Extract the arm64 native libs (libCoreFP.so and its set) from an APK or an XAPK into DIR
    Unpack {
        /// the APK, or the XAPK (bundle) that holds it
        apk: PathBuf,
        /// the runtime dir: the libs go to DIR/lib/arm64-v8a/, the record to DIR/corefp.json
        dir: PathBuf,
    },
    /// The dependency surface of one ARM64 Android shared object: NEEDED, undefined symbols, exports,
    /// relocations; `--check` verifies every undefined symbol has a binding in the bootstrap's table
    Deps {
        /// the shared object to read
        so: PathBuf,
        /// refuse (exit 1) when an undefined symbol has no binding in the bootstrap's table
        #[arg(long)]
        check: bool,
    },
    /// Load SO with the CoreFP bootstrap stub and run its init path under qemu-aarch64
    Run {
        /// the shared object to load (libCoreFP.so)
        so: PathBuf,
        #[command(flatten)]
        opts: RunOpts,
    },
    /// The Store/FairPlay chain of one boot, from a text log: fairplayd, the lockdownd/accountsd
    /// hang evidence, AMSErrorDomain, the store daemons (README "corefp": the acceptance proxy)
    Boot {
        /// the text of a boot's log (`phone log --save FILE`, a pulled ioslog.txt)
        log: PathBuf,
    },
}

#[derive(Args, Debug)]
pub struct RunOpts {
    /// where to build the stub loader (default out/corefp/ under the working directory)
    #[arg(long, value_name = "DIR")]
    stub: Option<PathBuf>,
    /// the qemu-aarch64 binary (default: qemu-aarch64 from PATH)
    #[arg(long, value_name = "PATH")]
    qemu: Option<PathBuf>,
    /// the Android NDK's toolchain directory (default: ANDROID_NDK, /opt/android-sdk/ndk/*,
    /// ~/Android/Sdk/ndk/*, ~/Library/Android/sdk/ndk/*)
    #[arg(long, value_name = "PATH")]
    ndk: Option<PathBuf>,
}

pub fn main(command: Command) -> i32 {
    match command {
        Command::Unpack { apk, dir } => unpack::main(&apk, &dir),
        Command::Deps { so, check } => deps::main(&so, check),
        Command::Run { so, opts } => run::main(&so, &opts),
        Command::Boot { log } => boot::main(&log),
    }
}

#[cfg(test)]
mod tests;
