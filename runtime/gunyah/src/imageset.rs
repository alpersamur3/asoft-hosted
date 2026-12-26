// SPDX-License-Identifier: MIT
//! Format 1 image set validation for `oneios-gunyah` (read-only, zero path traversal).

use onebridges::hw::gunyah::is_safe_path;
use std::fs;
use std::path::{Path, PathBuf};

/// Validated paths of a Format 1 OneiOS image set ready for `crosvm` block/kernel wiring.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ValidatedImageSet {
    pub manifest: String,
    pub kernel: String,
    pub os_img: String,
    pub systemos_img: String,
    pub app_img: String,
    /// Writable `data.img` path passed to `crosvm`.
    pub data_img: String,
    /// Set when `data.img` does not yet exist and will be seeded from `<image>/data.seed`.
    pub data_seed: Option<String>,
}

/// Validates that `image_dir` holds a Format 1 image set (`manifest.json`, `kernel.kc`, `os.img`, `systemos.img`,
/// `app.img`, and `data.img` or `data.seed`) without path traversal or symlink escapes.
pub fn validate(image_dir: &str, data_dir: &str, custom_kernel: Option<&str>) -> Result<ValidatedImageSet, String> {
    if !is_safe_path(image_dir) {
        return Err(format!("unsafe --image path: {image_dir:?}"));
    }
    if !data_dir.is_empty() && !is_safe_path(data_dir) {
        return Err(format!("unsafe --data path: {data_dir:?}"));
    }
    let img_root =
        fs::canonicalize(image_dir).map_err(|e| format!("image directory {image_dir:?} is not accessible: {e}"))?;
    if !img_root.is_dir() {
        return Err(format!("image path {image_dir:?} is not a directory"));
    }

    let manifest_path = check_contained_file(&img_root, image_dir, "manifest.json")?;
    validate_manifest_format(&manifest_path)?;

    let kernel = match custom_kernel {
        Some(custom) => {
            if !is_safe_path(custom) {
                return Err(format!("unsafe gunyah-kernel path: {custom:?}"));
            }
            let meta =
                fs::metadata(custom).map_err(|e| format!("custom kernel {custom:?} is missing or unreadable: {e}"))?;
            if !meta.is_file() {
                return Err(format!("custom kernel {custom:?} is not a regular file"));
            }
            custom.to_owned()
        }
        None => check_contained_file(&img_root, image_dir, "kernel.kc")?,
    };

    let os_img = check_contained_file(&img_root, image_dir, "os.img")?;
    let systemos_img = check_contained_file(&img_root, image_dir, "systemos.img")?;
    let app_img = check_contained_file(&img_root, image_dir, "app.img")?;

    let (data_img, data_seed) = resolve_data_image(&img_root, image_dir, data_dir)?;

    Ok(ValidatedImageSet { manifest: manifest_path, kernel, os_img, systemos_img, app_img, data_img, data_seed })
}

fn check_contained_file(img_root_canon: &Path, image_dir: &str, name: &str) -> Result<String, String> {
    if !is_safe_path(name) || name.contains('/') {
        return Err(format!("invalid image member name {name:?}"));
    }
    let joined = Path::new(image_dir).join(name);
    let canon = fs::canonicalize(&joined).map_err(|_| format!("missing required image file: {}", joined.display()))?;
    if !canon.starts_with(img_root_canon) {
        return Err(format!("image file {} escapes image directory", joined.display()));
    }
    let meta = fs::metadata(&canon).map_err(|e| format!("cannot stat {}: {e}", joined.display()))?;
    if !meta.is_file() {
        return Err(format!("required image file {} is not a regular file", joined.display()));
    }
    Ok(joined.to_string_lossy().into_owned())
}

fn resolve_data_image(
    img_root_canon: &Path,
    image_dir: &str,
    data_dir: &str,
) -> Result<(String, Option<String>), String> {
    if !data_dir.is_empty() {
        let candidate = PathBuf::from(data_dir).join("data.img");
        if candidate.is_file() {
            return Ok((candidate.to_string_lossy().into_owned(), None));
        }
    }
    if let Ok(in_image) = check_contained_file(img_root_canon, image_dir, "data.img") {
        return Ok((in_image, None));
    }
    if let Ok(seed) = check_contained_file(img_root_canon, image_dir, "data.seed") {
        let target = if !data_dir.is_empty() {
            PathBuf::from(data_dir).join("data.img").to_string_lossy().into_owned()
        } else {
            seed.clone()
        };
        return Ok((target, Some(seed)));
    }
    Err(format!(
        "missing writable data image: expected data.img in {} or data.img/data.seed in {image_dir}",
        if data_dir.is_empty() { image_dir } else { data_dir }
    ))
}

/// Minimal clean-room check that `manifest.json` is an object declaring `"format": 1`.
fn validate_manifest_format(path: &str) -> Result<(), String> {
    let bytes = xh_core::fs::read_bytes(path, 1 << 20).map_err(|e| format!("cannot read {path}: {e}"))?;
    let text = String::from_utf8(bytes).map_err(|_| format!("{path} is not valid UTF-8"))?;
    let trimmed = text.trim();
    if !trimmed.starts_with('{') || !trimmed.ends_with('}') {
        return Err(format!("{path} is not a JSON object"));
    }
    // Look for `"format"` followed by optional whitespace, `:`, optional whitespace, and `1` (not `10`, etc.).
    let mut rest = trimmed;
    while let Some(pos) = rest.find("\"format\"") {
        let after_key = rest[pos + "\"format\"".len()..].trim_start();
        if let Some(after_colon) = after_key.strip_prefix(':') {
            let val = after_colon.trim_start();
            if let Some(after_num) = val.strip_prefix('1') {
                if after_num.is_empty() || !after_num.as_bytes()[0].is_ascii_digit() {
                    return Ok(());
                }
            }
            return Err(format!("{path}: unsupported image format (expected \"format\": 1)"));
        }
        rest = &rest[pos + "\"format\"".len()..];
    }
    Err(format!("{path}: missing \"format\": 1"))
}
