use std::env;
use std::path::{Path, PathBuf};

/// How to invoke `oneios-tool` from the GUI.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum OneiosToolBin {
    /// A compiled binary path (`tools/oneios-tool/target/release/oneios-tool`, `$ONEIOS_TOOL`, or on `PATH`).
    Binary(PathBuf),
    /// Fallback to `cargo run --release --manifest-path ... --` when no compiled binary exists yet.
    CargoRun { manifest_path: PathBuf },
}

impl OneiosToolBin {
    pub fn display_summary(&self) -> String {
        match self {
            Self::Binary(p) => p.display().to_string(),
            Self::CargoRun { .. } => "cargo run (not yet compiled)".to_string(),
        }
    }

    pub fn is_compiled(&self) -> bool {
        matches!(self, Self::Binary(_))
    }

    /// Returns `(program, prefix_args)` to invoke `oneios-tool`.
    pub fn invocation(&self) -> (String, Vec<String>) {
        match self {
            Self::Binary(p) => (p.display().to_string(), Vec::new()),
            Self::CargoRun { manifest_path } => (
                "cargo".to_string(),
                vec![
                    "run".to_string(),
                    "--release".to_string(),
                    "--manifest-path".to_string(),
                    manifest_path.display().to_string(),
                    "--".to_string(),
                ],
            ),
        }
    }
}

/// Resolved repository and tool locations.
#[derive(Debug, Clone)]
pub struct RepoPaths {
    pub root: PathBuf,
    pub oneios_tool: OneiosToolBin,
}

impl RepoPaths {
    /// Discover the OneiOS repository root and `oneios-tool` binary.
    pub fn discover() -> Self {
        let root = discover_repo_root().unwrap_or_else(|| env::current_dir().unwrap_or_else(|_| PathBuf::from(".")));
        let oneios_tool = discover_oneios_tool(&root);
        Self { root, oneios_tool }
    }

    /// Build `RepoPaths` from an explicit root (useful for tests).
    pub fn from_root(root: PathBuf) -> Self {
        let oneios_tool = discover_oneios_tool(&root);
        Self { root, oneios_tool }
    }

    pub fn script(&self, rel: &str) -> PathBuf {
        self.root.join(rel)
    }

    pub fn session_logs_dir(&self) -> PathBuf {
        self.root.join("out").join("session-logs")
    }

    pub fn out_logs_dir(&self) -> PathBuf {
        self.root.join("out").join("logs")
    }

    pub fn oneios_tool_manifest(&self) -> PathBuf {
        self.root.join("tools").join("oneios-tool").join("Cargo.toml")
    }
}

fn looks_like_oneios_root(dir: &Path) -> bool {
    dir.join("tools").join("oneios-tool").join("Cargo.toml").is_file()
        || (dir.join("AGENTS.md").is_file() && dir.join("runtime").is_dir())
}

fn walk_up_for_root(start: &Path) -> Option<PathBuf> {
    let mut cur = Some(start);
    while let Some(dir) = cur {
        if looks_like_oneios_root(dir) {
            return Some(dir.to_path_buf());
        }
        cur = dir.parent();
    }
    None
}

pub fn discover_repo_root() -> Option<PathBuf> {
    if let Ok(explicit) = env::var("ONEIOS_REPO") {
        let p = PathBuf::from(explicit);
        if looks_like_oneios_root(&p) {
            return Some(p);
        }
    }
    if let Ok(cwd) = env::current_dir()
        && let Some(found) = walk_up_for_root(&cwd)
    {
        return Some(found);
    }
    if let Ok(exe) = env::current_exe()
        && let Some(parent) = exe.parent()
        && let Some(found) = walk_up_for_root(parent)
    {
        return Some(found);
    }
    None
}

pub fn discover_oneios_tool(repo_root: &Path) -> OneiosToolBin {
    if let Ok(explicit) = env::var("ONEIOS_TOOL") {
        let p = PathBuf::from(explicit);
        if p.is_file() {
            return OneiosToolBin::Binary(p);
        }
    }

    let release_bin = repo_root.join("tools").join("oneios-tool").join("target").join("release").join("oneios-tool");
    if release_bin.is_file() {
        return OneiosToolBin::Binary(release_bin);
    }

    let debug_bin = repo_root.join("tools").join("oneios-tool").join("target").join("debug").join("oneios-tool");
    if debug_bin.is_file() {
        return OneiosToolBin::Binary(debug_bin);
    }

    if let Some(in_path) = find_on_path("oneios-tool") {
        return OneiosToolBin::Binary(in_path);
    }

    OneiosToolBin::CargoRun { manifest_path: repo_root.join("tools").join("oneios-tool").join("Cargo.toml") }
}

pub fn find_on_path(binary: &str) -> Option<PathBuf> {
    let path_var = env::var_os("PATH")?;
    for dir in env::split_paths(&path_var) {
        let candidate = dir.join(binary);
        if candidate.is_file() {
            return Some(candidate);
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    #[test]
    fn discovers_repo_root_and_cargo_run_fallback() {
        let tmp = tempfile::tempdir().unwrap();
        let manifest_dir = tmp.path().join("tools").join("oneios-tool");
        fs::create_dir_all(&manifest_dir).unwrap();
        fs::write(manifest_dir.join("Cargo.toml"), "[package]\nname = \"x\"\n").unwrap();

        let nested = tmp.path().join("tools").join("oneios-gui").join("src");
        fs::create_dir_all(&nested).unwrap();

        assert_eq!(walk_up_for_root(&nested), Some(tmp.path().to_path_buf()));

        let paths = RepoPaths::from_root(tmp.path().to_path_buf());
        match paths.oneios_tool {
            OneiosToolBin::CargoRun { manifest_path } => {
                assert_eq!(manifest_path, manifest_dir.join("Cargo.toml"));
            }
            OneiosToolBin::Binary(_) => {
                // Only possible if `oneios-tool` is already installed on system PATH.
            }
        }
    }

    #[test]
    fn prefers_release_binary_when_present() {
        let tmp = tempfile::tempdir().unwrap();
        let rel_dir = tmp.path().join("tools").join("oneios-tool").join("target").join("release");
        fs::create_dir_all(&rel_dir).unwrap();
        let bin = rel_dir.join("oneios-tool");
        fs::write(&bin, b"#!/bin/sh\n").unwrap();

        let tool = discover_oneios_tool(tmp.path());
        assert_eq!(tool, OneiosToolBin::Binary(bin));
    }
}
