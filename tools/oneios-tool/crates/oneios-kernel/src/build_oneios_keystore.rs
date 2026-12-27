//! `oneios-tool kernel gen keystore` (was kernel/patches/oneios-hosted/keystore/build-oneios-keystore.py).
//!
//! The hosted kernel's key store archive, built between the two kernel passes from the compile records of the first:
//!
//!   build/oneios-keystore/liboneioskeystore.a   OneiOSKeyStore.cpp (the patch folder: oneios_keystore_start, the
//!                                               class keys, wrap and unwrap) and UniXNU's AppleKeyStoreState
//!                                               (NativeKeyStoreEvents.cpp: the AppleKeyStore service and its user client)
//!
//! Why: the phone has no Secure Enclave and AppleSEPKeyStore is left out of kernel.kc, so launchd finds no AppleKeyStore
//! service and MobileKeyBag cannot load a system keybag (README.md of the patch folder). Not a security boundary.
//!
//! NativeKeyStoreEvents.cpp is compiled from a staged copy. It dispatches wrap, unwrap and migration queries
//! to OneiOS and passes method arguments to the rate-limited logger. The component's classes subclass IOService
//! and IOUserClient of the kernel itself, so no binding to the kernel collection is generated.
//! Its static initializer is taken out of __mod_init_func and called by oneios_keystore_start inside a module load.
//!
//! Force-loaded by CONFIG_XNU_EXTRA_LD_ARCHIVES and started from oneios_board_late_start (0022-keystore.patch).
//! kernel/build-hosted.sh adds it to the board's archives of the build's device repository.
//! Run by UniXNU's driver in the build tree, with UNIXNU_DEVICE = the device repository. No Apple file is read.

use crate::gen::{self, Compile, Ctx};
use anyhow::Result;
use std::path::{Path, PathBuf};

const REQUIRED: [&str; 8] = [
    "_oneios_keystore_start",
    "_oneios_keystore_wrap",
    "_oneios_keystore_migration",
    "_oneios_keystore_selector",
    "__GLOBAL__sub_I_NativeKeyStoreEvents.cpp",
    "_native_keyevents_allocate",
    "_native_aks_encode_state",
    "__ZN13AppleKeyStore10gMetaClassE",
];
pub const EDITS: [(&str, &str); 5] = [
    ("namespace {\n",
     "extern \"C\" IOReturn oneios_keystore_wrap(uint32_t selector, IOExternalMethodArguments *args);\nextern \"C\" IOReturn oneios_keystore_migration(uint32_t selector, IOExternalMethodArguments *args);\nextern \"C\" IOReturn oneios_keystore_selector(uint32_t selector, IOExternalMethodArguments *args);\nnamespace {\n"),
    ("        default: break;\n",
     "        case 10: case 11: rc = oneios_keystore_wrap(selector, args); break;\n        case 34: case 93: rc = oneios_keystore_migration(selector, args); break;\n        case 8: case 23: case 31: case 32: case 40: case 100: case 102: case 103: case 107: case 115: case 139: rc = oneios_keystore_selector(selector, args); break;\n        default: break;\n"),
    ("case 0: case 4: case 5: case 9: case 12: case 13: case 26: case 27: case 55: case 101: case 102:\n",
     "case 0: case 4: case 5: case 9: case 12: case 13: case 26: case 27: case 55: case 101:\n"),
    ("void native_aks_call(uint32_t selector, int32_t result);",
     "void native_aks_call(uint32_t selector, int32_t result, IOExternalMethodArguments *args);"),
    ("native_aks_call(selector, (int32_t)rc);",
     "if (rc == kIOReturnSuccess && args && args->asyncWakePort != MACH_PORT_NULL) releaseAsyncReference64(args->asyncReference);\n        native_aks_call(selector, (int32_t)rc, args);"),
];

pub fn main() -> Result<()> {
    let ctx = Ctx::new("build-oneios-keystore", "run through the kernel build")?;
    let here = ctx.repo.join("kernel/patches/oneios-hosted/keystore");
    let component = ctx.repo.join("external/Droid-VM-UniXNU/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp");
    gen::need_files(
        &[
            ctx.repo.join("drivers/sources.txt"),
            component.clone(),
            ctx.records.join("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"),
            here.join("OneiOSKeyStore.cpp"),
        ],
        |path| {
            format!("build-oneios-keystore: {} missing (external/Droid-VM-UniXNU: git submodule update --init drivers/AppleKeyStoreState)",
                                   path.display())
        },
    )?;
    let out = ctx.tree.join("build/oneios-keystore");
    gen::mkdirs(&out)?;
    let record = ctx.record("iokit")?;
    let compile = Compile { ctx: &ctx, shown: 6000 };
    let mut objects = Vec::new();
    for source in [here.join("OneiOSKeyStore.cpp"), staged_component(&component, &out)?] {
        objects.push(compile.object(&record, &source, &out.join(gen::stem(&source) + ".o"), &[])?);
    }
    // The component's static initializer registers its two classes: it must run inside the board's module load, not
    // with the kernel's own initializers. Out of __mod_init_func, and global so OneiOSKeyStore.cpp can call it.
    let late = out.join("NativeKeyStoreEvents.late.o");
    gen::late_object(
        &gen::which("llvm-objcopy", "objcopy"),
        &out.join("NativeKeyStoreEvents.o"),
        &late,
        &["__DATA,__mod_init_func"],
        "__GLOBAL__sub_I_NativeKeyStoreEvents.cpp",
    )?;
    objects[1] = late;
    let archive = out.join("liboneioskeystore.a");
    gen::archive(&archive, &objects)?;
    gen::require_definitions(&ctx, &archive, &REQUIRED)?;
    gen::write_objects(&ctx, &out, Some("iokit"), &[here.join("OneiOSKeyStore.cpp"), component])?;
    println!("build-oneios-keystore: {} ({} objects)", archive.display(), objects.len());
    Ok(())
}

/// NativeKeyStoreEvents.cpp with the hosted dispatch and logging edits.
pub fn staged_text(text: String) -> Result<String> {
    gen::replace_once(text, &EDITS, |anchor| {
        format!("build-oneios-keystore: NativeKeyStoreEvents.cpp no longer has exactly one {}", anchor.trim())
    })
}

fn staged_component(component: &Path, out: &Path) -> Result<PathBuf> {
    let staged = out.join("NativeKeyStoreEvents.cpp"); // the same file name: the static initializer is named after it
    gen::write_text(&staged, &staged_text(gen::read_text(component)?)?)?;
    Ok(staged)
}
