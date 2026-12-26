//! Cryptographic anti-spam attestation for tracker reports (`POST /api/reports`):
//! - Per-device random install identity (`$STAGE/config/report-device.key`, 32 random bytes,
//!   0600, hashed to a 32-hex anonymous `device_fp` — zero hardware identifiers / zero PII).
//! - SHA-256 Hashcash proof-of-work bound to the server's signed single-use challenge nonce,
//!   `device_fp`, `bundle_sha256`, and `metrics_sha256`.

use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::fs;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

pub const MAX_DIFFICULTY: u8 = 24;

#[derive(Clone, Debug, PartialEq)]
pub struct Challenge {
    pub nonce: String,
    pub sig: String,
    pub expires_at: String,
    pub difficulty: u8,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Attestation {
    pub version: u8,
    pub nonce: String,
    pub sig: String,
    pub expires_at: String,
    pub difficulty: u8,
    pub device_fp: String,
    pub bundle_sha256: String,
    pub metrics_sha256: String,
    pub counter: u64,
    pub pow_hash: String,
}

impl Attestation {
    pub fn to_json(&self) -> Value {
        json!({
            "version": self.version,
            "nonce": self.nonce,
            "sig": self.sig,
            "expires_at": self.expires_at,
            "difficulty": self.difficulty,
            "device_fp": self.device_fp,
            "bundle_sha256": self.bundle_sha256,
            "metrics_sha256": self.metrics_sha256,
            "counter": self.counter,
            "pow_hash": self.pow_hash,
        })
    }
}

pub fn sha256_hex(bytes: &[u8]) -> String {
    let mut h = Sha256::new();
    h.update(bytes);
    let out = h.finalize();
    out.iter().map(|b| format!("{b:02x}")).collect()
}

/// Count leading zero bits in a 32-byte SHA-256 digest.
pub fn leading_zero_bits(digest: &[u8]) -> u32 {
    let mut bits = 0u32;
    for &b in digest {
        if b == 0 {
            bits += 8;
        } else {
            bits += b.leading_zeros();
            break;
        }
    }
    bits
}

/// Read or generate an anonymous per-stage random install key (`$STAGE/config/report-device.key`)
/// and return its 32-hex SHA-256 fingerprint. Never reads IMEI, serial, or Android ID.
pub fn device_fp_for_stage(stage: &str) -> Result<String> {
    let key_path = Path::new(stage).join("config/report-device.key");
    let raw = match fs::read(&key_path) {
        Ok(b) if b.len() >= 32 => b,
        _ => {
            if let Some(parent) = key_path.parent() {
                fs::create_dir_all(parent).map_err(|e| anyhow!("{}: {e}", parent.display()))?;
            }
            let mut seed = [0u8; 32];
            if let Ok(mut f) = fs::File::open("/dev/urandom") {
                use std::io::Read;
                f.read_exact(&mut seed).map_err(|e| anyhow!("/dev/urandom: {e}"))?;
            } else {
                let nanos = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_nanos();
                let mut h = Sha256::new();
                h.update(nanos.to_le_bytes());
                h.update(std::process::id().to_le_bytes());
                h.update(stage.as_bytes());
                seed.copy_from_slice(&h.finalize());
            }
            fs::write(&key_path, &seed).map_err(|e| anyhow!("{}: {e}", key_path.display()))?;
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let _ = fs::set_permissions(&key_path, fs::Permissions::from_mode(0o600));
            }
            seed.to_vec()
        }
    };
    let mut h = Sha256::new();
    h.update(b"oneios-device-fp-v1:");
    h.update(&raw);
    let out = h.finalize();
    Ok(out[..16].iter().map(|b| format!("{b:02x}")).collect())
}

/// Solve SHA-256 Hashcash PoW binding `challenge` to `(device_fp, bundle_sha256, metrics_sha256)`.
pub fn solve_pow(
    challenge: &Challenge,
    device_fp: &str,
    bundle_sha256: &str,
    metrics_sha256: &str,
) -> Result<Attestation> {
    if challenge.difficulty > MAX_DIFFICULTY {
        bail!("challenge difficulty {} exceeds max {}", challenge.difficulty, MAX_DIFFICULTY);
    }
    if challenge.nonce.is_empty() || challenge.sig.is_empty() {
        bail!("challenge nonce and sig are required");
    }
    let prefix = format!("oneios-report-v1:{}:{}:{}:{}:", challenge.nonce, device_fp, bundle_sha256, metrics_sha256);
    let prefix_bytes = prefix.as_bytes();
    let want = u32::from(challenge.difficulty);

    for counter in 0u64.. {
        let mut h = Sha256::new();
        h.update(prefix_bytes);
        h.update(counter.to_string().as_bytes());
        let digest = h.finalize();
        if leading_zero_bits(&digest) >= want {
            let pow_hash: String = digest.iter().map(|b| format!("{b:02x}")).collect();
            return Ok(Attestation {
                version: 1,
                nonce: challenge.nonce.clone(),
                sig: challenge.sig.clone(),
                expires_at: challenge.expires_at.clone(),
                difficulty: challenge.difficulty,
                device_fp: device_fp.to_string(),
                bundle_sha256: bundle_sha256.to_string(),
                metrics_sha256: metrics_sha256.to_string(),
                counter,
                pow_hash,
            });
        }
    }
    bail!("exhausted PoW search space")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn solves_and_verifies_pow() {
        let ch = Challenge {
            nonce: "abc123".into(),
            sig: "deadbeef".into(),
            expires_at: "2026-12-11T12:00:00Z".into(),
            difficulty: 12,
        };
        let att = solve_pow(&ch, "0123456789abcdef0123456789abcdef", "bundlehash", "metricshash").unwrap();
        assert_eq!(att.version, 1);
        assert!(att.pow_hash.starts_with("000"));
        let check = sha256_hex(
            format!(
                "oneios-report-v1:{}:{}:{}:{}:{}",
                ch.nonce, att.device_fp, att.bundle_sha256, att.metrics_sha256, att.counter
            )
            .as_bytes(),
        );
        assert_eq!(check, att.pow_hash);
    }
}
