//! `corefp deps`: the dependency surface of one ARM64 Android shared object —
//! what it NEEDs, what it imports, what it exports, its relocations and flags —
//! and with `--check` the guarantee the bootstrap needs: every import has a
//! binding in the bootstrap's table (`run` refuses the object otherwise).

use std::path::Path;

use crate::elf::read;

/// The bootstrap's binding table (stub/loader.c `kImports`): every bionic libc
/// entry point Apple's "Core" shared objects (libCoreFP.so, libCoreLSKD.so)
/// import.  `deps --check` refuses an object with an import outside this set —
/// that is the static guarantee behind the loader's "every undefined symbol
/// bound".  The C table is compared with this one by tests/corefp/run.sh so
/// they cannot drift apart.
pub const IMPORTS: &[(&str, &str)] = &[
    ("__cxa_atexit", "bionic"),
    ("__cxa_finalize", "bionic"),
    ("__errno", "bionic"),
    ("__system_property_get", "bionic"),
    ("arc4random", "bionic"),
    ("clock_gettime", "bionic"),
    ("close", "bionic"),
    ("fclose", "bionic"),
    ("flock", "bionic"),
    ("fopen", "bionic"),
    ("free", "bionic"),
    ("fstat", "bionic"),
    ("gettimeofday", "bionic"),
    ("ioctl", "bionic: the loader's own form (bionic's is overloaded)"),
    ("lstat", "bionic"),
    ("malloc", "bionic"),
    ("mktime", "bionic"),
    ("open", "bionic"),
    ("pthread_create", "bionic"),
    ("pthread_kill", "bionic: refused by the bootstrap (it never kills its own threads)"),
    ("pthread_once", "bionic"),
    ("pthread_rwlock_destroy", "bionic"),
    ("pthread_rwlock_init", "bionic"),
    ("pthread_rwlock_rdlock", "bionic"),
    ("pthread_rwlock_unlock", "bionic"),
    ("pthread_rwlock_wrlock", "bionic"),
    ("pthread_self", "bionic"),
    ("read", "bionic"),
    ("rename", "bionic"),
    ("sleep", "bionic"),
    ("socket", "bionic"),
    ("umask", "bionic"),
    ("unlink", "bionic"),
    ("vsnprintf", "bionic"),
    ("write", "bionic"),
    ("dlclose", "the bootstrap's own (a loaded object here never needs closing)"),
    ("dlopen", "the bootstrap's own (no dynamic loader behind it: answers NULL)"),
    ("dlsym", "the bootstrap's own (answers NULL)"),
];

pub fn bindable(name: &str) -> Option<&str> {
    IMPORTS.iter().find(|(n, _)| *n == name).map(|(_, why)| *why)
}

pub fn main(so: &Path, check: bool) -> i32 {
    let read_ok = read(so);
    let dyn_ = match read_ok {
        Ok(d) => d,
        Err(e) => {
            eprintln!("oneios-tool corefp deps: {e:#}");
            return 1;
        }
    };
    let refusals: Vec<String> = Vec::new();
    let mut refusals = refusals;
    println!(
        "corefp: {}: aarch64 shared object{}: {} NEEDED, {} imports, {} exports; flags {}",
        so.display(),
        dyn_.soname.map(|s| format!(" \"{s}\"")).unwrap_or_default(),
        dyn_.needed.len(),
        dyn_.imports.len(),
        dyn_.exports.len(),
        dyn_.flags.join(" "),
    );
    println!("corefp:   NEEDED: {}", dyn_.needed.join(" "));
    println!("corefp:   imports ({}):", dyn_.imports.len());
    for s in &dyn_.imports {
        let why = bindable(&s.name);
        let tag = if let Some(why) = why { format!("bound ({why})") } else { "NO BINDING".to_string() };
        if why.is_none() {
            refusals.push(s.name.clone());
        }
        println!("corefp:     {}{}  {}", s.name, s.version.as_ref().map(|v| format!("@{v}")).unwrap_or_default(), tag);
    }
    println!("corefp:   exports ({}):", dyn_.exports.len());
    for s in &dyn_.exports {
        println!("corefp:     {}{}", s.name, s.version.as_ref().map(|v| format!("@{}", v)).unwrap_or_default());
    }
    let r = &dyn_.relocs;
    println!(
        "corefp:   relocs: {} rela ({} relative, {} glob_dat, {} abs64) + {} plt ({} jump-slot)",
        r.rela, r.relative, r.glob_dat, r.abs64, r.plt, r.jump_slot
    );
    if check {
        if refusals.is_empty() {
            println!(
                "corefp:   check: every import has a binding in the bootstrap's table ({}/{})",
                dyn_.imports.len(),
                dyn_.imports.len()
            );
            0
        } else {
            println!("corefp:   check: {} import(s) with no binding: {}", refusals.len(), refusals.join(", "));
            1
        }
    } else {
        if !refusals.is_empty() {
            println!("corefp:   warning: {} import(s) with no binding: {}", refusals.len(), refusals.join(", "));
        }
        0
    }
}
