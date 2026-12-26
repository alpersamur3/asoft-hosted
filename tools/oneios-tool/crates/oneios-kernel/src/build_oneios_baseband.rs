//! `oneios-tool kernel gen baseband`.
//!
//! The hosted kernel's baseband archive, built between the two kernel passes from the compile records of the first:
//!
//!   build/oneios-baseband/liboneiosbaseband.a   OneiOSBaseband.cpp (the patch folder): the AppleBaseband* services and
//!                                               user clients CommCenter's libIOABP / libTelephonyBasebandDynamic open,
//!                                               and oneios_baseband_start
//!
//! Why: with a baseband node in the device tree launchd loads the cellular CommCenter job, which wants an IOKit baseband
//! (README.md of the patch folder). Plain IOService / IOUserClient subclasses of the kernel itself: no binding to an
//! original class of the collection. Their static initializer is taken out of __mod_init_func and called by
//! oneios_baseband_start inside a module load (as the key store does). The bridge channel is the kernel's own
//! (drivers/bridge/OneiOSBridge.c, in the board archive): the header is found through -I.
//!
//! Force-loaded by CONFIG_XNU_EXTRA_LD_ARCHIVES; started by oneios_drivers_start (weak oneios_baseband_start in
//! OneiOSBridge.c). No Apple file is read.

use crate::gen::{self, Compile, Ctx};
use anyhow::Result;

const REQUIRED: [&str; 2] = ["_oneios_baseband_start", "__GLOBAL__sub_I_OneiOSBaseband.cpp"];

pub fn main() -> Result<()> {
    let ctx = Ctx::new("build-oneios-baseband", "run through the kernel build")?;
    let here = ctx.repo.join("kernel/patches/oneios-hosted/baseband");
    let source = here.join("OneiOSBaseband.cpp");
    gen::need_files(
        &[
            ctx.repo.join("drivers/sources.txt"),
            ctx.records.join("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"),
            source.clone(),
        ],
        |path| format!("build-oneios-baseband: {} missing", path.display()),
    )?;
    let out = ctx.tree.join("build/oneios-baseband");
    gen::mkdirs(&out)?;
    let record = ctx.record("iokit")?;
    let compile = Compile { ctx: &ctx, shown: 6000 };
    let include = vec![format!("-I{}", ctx.repo.join("drivers/bridge").display())];
    let object = compile.object(&record, &source, &out.join(gen::stem(&source) + ".o"), &include)?;
    // The classes' static initializer registers them: it must run inside the board's module load, not with the kernel's own
    // initializers. Out of __mod_init_func, and global so oneios_baseband_start can call it.
    let late = out.join("OneiOSBaseband.late.o");
    gen::late_object(
        &gen::which("llvm-objcopy", "objcopy"),
        &object,
        &late,
        &["__DATA,__mod_init_func"],
        "__GLOBAL__sub_I_OneiOSBaseband.cpp",
    )?;
    let archive = out.join("liboneiosbaseband.a");
    gen::archive(&archive, &[late])?;
    gen::require_definitions(&ctx, &archive, &REQUIRED)?;
    gen::write_objects(&ctx, &out, Some("iokit"), &[source])?;
    println!("build-oneios-baseband: {} (1 object)", archive.display());
    Ok(())
}
