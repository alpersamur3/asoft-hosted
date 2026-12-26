// SPDX-License-Identifier: MIT
//! Android Keystore 2 stable AIDL client. The helper never opens the vendor HAL directly.
//! Method ordinals and parcel fields come from the frozen AIDL, linked in docs/keystore-tee.md.
use crate::protocol::{Backend, Error, MAX_ENVELOPE, NONCE_SIZE};
use onebridges::hal::aidl::{self, CallError, Connection, Object, Parcel, Reader};
use onebridges::hal::{SERVICE_MANAGER, SM_GET_SERVICE};
use onebridges::proto::{keystore_alias_valid, KEYSTORE_ALIAS_PREFIX};
use std::{cell::Cell, fmt, fs::File, io::Read};
use zeroize::Zeroizing;

const SERVICE: &str = "android.system.keystore2.IKeystoreService";
const INSTANCE: &str = "android.system.keystore2.IKeystoreService/default";
const LEVEL: &str = "android.system.keystore2.IKeystoreSecurityLevel";
const OPERATION: &str = "android.system.keystore2.IKeystoreOperation";
const TRUSTED_ENVIRONMENT: i32 = 1;

const GET_SECURITY_LEVEL: u32 = 1;
const GET_KEY_ENTRY: u32 = 2;
const CREATE_OPERATION: u32 = 1;
const GENERATE_KEY: u32 = 2;
const UPDATE_AAD: u32 = 1;
const FINISH: u32 = 3;

const DOMAIN_APP: i32 = 0;
const DOMAIN_KEY_ID: i32 = 4;
const KEY_NOT_FOUND: i32 = 7;

const PURPOSE: i32 = 0x2000_0001;
const ALGORITHM: i32 = 0x1000_0002;
const KEY_SIZE: i32 = 0x3000_0003;
const BLOCK_MODE: i32 = 0x2000_0004;
const PADDING: i32 = 0x2000_0006;
const MIN_MAC_LENGTH: i32 = 0x3000_0008;
const NO_AUTH_REQUIRED: i32 = 0x7000_01f7;
const NONCE: i32 = 0x9000_03e9u32 as i32;
const MAC_LENGTH: i32 = 0x3000_03eb;

const ENCRYPT: i32 = 0;
const DECRYPT: i32 = 1;
const AES: i32 = 32;
const GCM: i32 = 32;
const PADDING_NONE: i32 = 1;

const VALUE_ALGORITHM: i32 = 1;
const VALUE_BLOCK_MODE: i32 = 2;
const VALUE_PADDING: i32 = 3;
const VALUE_PURPOSE: i32 = 7;
const VALUE_BOOL: i32 = 10;
const VALUE_INTEGER: i32 = 11;
const VALUE_BLOB: i32 = 14;
const BAD_PARCEL: i32 = -libc::EPROTO;

#[derive(Debug)]
pub struct Failure {
    step: &'static str,
    error: CallError,
}

impl fmt::Display for Failure {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} failed (transport {}, service {})", self.step, self.error.rc, self.error.specific)
    }
}
impl std::error::Error for Failure {}

struct Handle<'a> {
    conn: &'a Connection,
    id: u32,
}

impl Drop for Handle<'_> {
    fn drop(&mut self) {
        self.conn.release(self.id);
    }
}

impl Handle<'_> {
    fn call<T>(
        &self,
        step: &'static str,
        method: u32,
        parcel: &mut Parcel,
        reply: impl FnOnce(&mut Reader<'_>) -> Result<T, i32>,
    ) -> Result<T, Failure> {
        let result = self.conn.call(self.id, method, parcel, reply);
        parcel.wipe();
        result.map_err(|error| Failure { step, error })
    }

    fn check_interface(&self, descriptor: &str) -> Result<(), Failure> {
        self.call("Binder interface", aidl::INTERFACE, &mut Parcel::new(), |r| match r.string(128) {
            Some(name) if name == descriptor => Ok(()),
            _ => Err(BAD_PARCEL),
        })
    }
}

pub struct Keystore {
    conn: Connection,
    service: u32,
}

impl Drop for Keystore {
    fn drop(&mut self) {
        self.conn.release(self.service);
    }
}

impl Keystore {
    pub fn connect() -> Result<Self, Failure> {
        let conn = Connection::open(Some("/dev/binder"), None, None)
            .map_err(|error| Failure { step: "open /dev/binder", error: error.errno().into() })?;
        let mut p = Parcel::with_token(SERVICE_MANAGER);
        p.put_str(INSTANCE);
        let service = conn
            .call(0, SM_GET_SERVICE, &p, |r| aidl::take_handle(&conn, r))
            .map_err(|error| Failure { step: "find Keystore 2", error })?;
        let keystore = Self { conn, service };
        keystore.check_service()?;
        Ok(keystore)
    }

    fn check_service(&self) -> Result<(), Failure> {
        self.conn
            .call(self.service, aidl::INTERFACE, &Parcel::new(), |r| {
                if r.string(128).as_deref() == Some(SERVICE) {
                    Ok(())
                } else {
                    Err(BAD_PARCEL)
                }
            })
            .map_err(|error| Failure { step: "Keystore 2 interface", error })
    }

    fn level(&self) -> Result<Handle<'_>, Failure> {
        let mut p = Parcel::with_token(SERVICE);
        p.put_i32(TRUSTED_ENVIRONMENT);
        let id = self
            .conn
            .call(self.service, GET_SECURITY_LEVEL, &p, |r| aidl::take_handle(&self.conn, r))
            .map_err(|error| Failure { step: "get TEE security level", error })?;
        let level = Handle { conn: &self.conn, id };
        level.check_interface(LEVEL)?;
        Ok(level)
    }

    /// A read-only lookup. It proves access to the requested backend from this process.
    pub fn probe(&self) -> Result<(), Failure> {
        self.level().map(drop)
    }

    pub fn key(&self, alias: &str) -> Result<TeeKey<'_>, Failure> {
        if !keystore_alias_valid(alias) {
            return Err(Failure { step: "validate OneiOS alias", error: (-libc::EINVAL).into() });
        }
        let mut p = Parcel::with_token(SERVICE);
        descriptor(&mut p, DOMAIN_APP, -1, Some(alias));
        let (id, key_id) = self
            .conn
            .call(self.service, GET_KEY_ENTRY, &p, |r| {
                let end = parcelable(r, r.size())?;
                let Object::Handle(id) = r.binder() else { return Err(BAD_PARCEL) };
                let key_id = tee_key_metadata(r, end)?;
                self.conn.acquire(id)?;
                Ok((id, key_id))
            })
            .map_err(|error| Failure { step: "get OneiOS TEE key", error })?;
        let level = Handle { conn: &self.conn, id };
        level.check_interface(LEVEL)?;
        Ok(TeeKey { level, key_id, reported_error: Cell::new(false), healthy: Cell::new(true) })
    }

    /// Explicit setup only. Never accepts an existing alias from a caller and never rebinds on lookup errors.
    pub fn provision(&self) -> Result<String, Box<dyn std::error::Error>> {
        let mut random = [0; 16];
        File::open("/dev/urandom")?.read_exact(&mut random)?;
        let alias = format!("{KEYSTORE_ALIAS_PREFIX}{}", random.iter().map(|b| format!("{b:02x}")).collect::<String>());

        let level = self.level()?;
        let mut p = Parcel::with_token(SERVICE);
        descriptor(&mut p, DOMAIN_APP, -1, Some(&alias));
        match self.conn.call(self.service, GET_KEY_ENTRY, &p, |_| Ok(())) {
            Err(e) if e.rc == -libc::EREMOTEIO && e.specific == KEY_NOT_FOUND => {}
            Err(error) => return Err(Failure { step: "check new OneiOS alias", error }.into()),
            Ok(()) => return Err("generated alias already exists".into()),
        }
        let mut p = generation(&alias);
        // Print the candidate before the mutating call so it can be recovered after an uncertain result.
        eprintln!("oneios-keystore-tee: provisioning candidate {alias}");
        level.call("generate OneiOS TEE key", GENERATE_KEY, &mut p, |r| tee_key_metadata(r, r.size()).map(drop))?;
        self.key(&alias)?;
        Ok(alias)
    }
}

fn descriptor(p: &mut Parcel, domain: i32, namespace: i64, alias: Option<&str>) {
    p.put_parcelable(|p| {
        p.put_i32(domain);
        p.put_i64(namespace);
        p.put_string(alias);
        p.put_i32(-1); // no opaque KeyMint blob (APP / KEY_ID)
    });
}

fn parameter(p: &mut Parcel, tag: i32, variant: i32, value: impl FnOnce(&mut Parcel)) {
    p.put_parcelable(|p| {
        p.put_i32(tag);
        p.put_i32(1); // non-null KeyParameterValue union, followed by its discriminant
        p.put_i32(variant);
        value(p);
    });
}

fn number(p: &mut Parcel, tag: i32, variant: i32, value: i32) {
    parameter(p, tag, variant, |p| p.put_i32(value));
}

fn generation(alias: &str) -> Parcel {
    let mut p = Parcel::with_token(LEVEL);
    descriptor(&mut p, DOMAIN_APP, -1, Some(alias));
    p.put_i32(0); // no attestation key
    p.put_i32(8); // KeyParameter array count
    number(&mut p, PURPOSE, VALUE_PURPOSE, ENCRYPT);
    number(&mut p, PURPOSE, VALUE_PURPOSE, DECRYPT);
    number(&mut p, ALGORITHM, VALUE_ALGORITHM, AES);
    number(&mut p, KEY_SIZE, VALUE_INTEGER, 256);
    number(&mut p, BLOCK_MODE, VALUE_BLOCK_MODE, GCM);
    number(&mut p, PADDING, VALUE_PADDING, PADDING_NONE);
    number(&mut p, MIN_MAC_LENGTH, VALUE_INTEGER, 128);
    number(&mut p, NO_AUTH_REQUIRED, VALUE_BOOL, 1);
    p.put_i32(0); // generation flags
    p.put_bytes(&[]); // Keystore/KeyMint supplies entropy
    p
}

fn operation(key_id: i64, nonce: Option<&[u8; NONCE_SIZE]>) -> Parcel {
    let mut p = Parcel::with_token(LEVEL);
    descriptor(&mut p, DOMAIN_KEY_ID, key_id, None);
    p.put_i32(if nonce.is_some() { 5 } else { 4 });
    number(&mut p, PURPOSE, VALUE_PURPOSE, if nonce.is_some() { DECRYPT } else { ENCRYPT });
    number(&mut p, BLOCK_MODE, VALUE_BLOCK_MODE, GCM);
    number(&mut p, PADDING, VALUE_PADDING, PADDING_NONE);
    number(&mut p, MAC_LENGTH, VALUE_INTEGER, 128);
    if let Some(nonce) = nonce {
        parameter(&mut p, NONCE, VALUE_BLOB, |p| p.put_bytes(nonce));
    }
    p.put_i32(0); // false: normal operation, no forced slot/pruning privilege
    p
}

fn parcelable(r: &mut Reader<'_>, enclosing_end: usize) -> Result<usize, i32> {
    r.parcelable().filter(|&end| end <= enclosing_end && end % 4 == 0).ok_or(BAD_PARCEL)
}

fn tee_key_metadata(r: &mut Reader<'_>, enclosing_end: usize) -> Result<i64, i32> {
    let end = parcelable(r, enclosing_end)?;
    let descriptor_end = parcelable(r, end)?;
    let domain = r.i32();
    let key_id = r.i64();
    if r.is_bad() || domain != DOMAIN_KEY_ID || r.position() > descriptor_end {
        return Err(BAD_PARCEL);
    }
    r.set_position(descriptor_end);
    if r.i32() != TRUSTED_ENVIRONMENT || r.is_bad() || r.position() > end {
        return Err(BAD_PARCEL);
    }
    Ok(key_id)
}

fn output_nonce(r: &mut Reader<'_>, end: usize) -> Result<Option<[u8; NONCE_SIZE]>, i32> {
    let challenge = r.i32();
    // NO_AUTH_REQUIRED AES keys should never carry an authorization challenge.
    if challenge != 0 || r.is_bad() || r.position() + 4 > end {
        return Err(BAD_PARCEL);
    }
    let start = r.position();
    if r.i32() == 0 {
        return Ok(None);
    }
    r.set_position(start);
    let end = parcelable(r, end)?;
    let count = r.i32();
    if r.is_bad() || !(0..=32).contains(&count) {
        return Err(BAD_PARCEL);
    }
    let mut found = None;
    for _ in 0..count {
        let field_end = parcelable(r, end)?;
        if r.u32() as i32 == NONCE {
            if r.i32() != 1 || r.i32() != VALUE_BLOB || found.is_some() {
                return Err(BAD_PARCEL);
            }
            found = Some(r.bytes().and_then(|b| b.try_into().ok()).ok_or(BAD_PARCEL)?);
        }
        if r.is_bad() || r.position() > field_end {
            return Err(BAD_PARCEL);
        }
        r.set_position(field_end);
    }
    Ok(found)
}

pub struct TeeKey<'a> {
    level: Handle<'a>,
    key_id: i64,
    reported_error: Cell<bool>,
    healthy: Cell<bool>,
}

impl TeeKey<'_> {
    fn crypto(
        &self,
        aad: &[u8],
        nonce: Option<&[u8; NONCE_SIZE]>,
        input: &[u8],
    ) -> Result<([u8; NONCE_SIZE], Zeroizing<Vec<u8>>), Failure> {
        let conn = self.level.conn;
        let (id, nonce) = self.level.call(
            "create TEE AES-GCM operation",
            CREATE_OPERATION,
            &mut operation(self.key_id, nonce),
            |r| {
                let end = parcelable(r, r.size())?;
                let Object::Handle(id) = r.binder() else { return Err(BAD_PARCEL) };
                let returned = output_nonce(r, end)?;
                let iv = match (nonce, returned) {
                    (None, Some(generated)) => generated,
                    (Some(expected), None) => *expected,
                    (Some(expected), Some(returned)) if *expected == returned => returned,
                    _ => return Err(BAD_PARCEL),
                };
                conn.acquire(id)?;
                Ok((id, iv))
            },
        )?;
        let operation = Handle { conn, id };
        let mut p = Parcel::with_token(OPERATION);
        p.put_bytes(aad);
        operation.call("send TEE AES-GCM AAD", UPDATE_AAD, &mut p, |_| Ok(()))?;
        let mut p = Parcel::with_token(OPERATION);
        p.put_bytes(input);
        p.put_i32(-1); // no signature
        let result = operation.call("finish TEE AES-GCM", FINISH, &mut p, |r| {
            let bytes = r.bytes().filter(|b| !b.is_empty() && b.len() <= MAX_ENVELOPE).ok_or(BAD_PARCEL)?;
            Ok(Zeroizing::new(bytes.to_vec()))
        });
        result.map(|bytes| (nonce, bytes))
    }

    fn report(&self, error: Failure) -> Error {
        if error.error.rc != -libc::EREMOTEIO {
            self.healthy.set(false);
        }
        if !self.reported_error.replace(true) {
            eprintln!("oneios-keystore-tee: {error}");
        }
        Error::Backend
    }
}

impl Backend for TeeKey<'_> {
    fn healthy(&self) -> bool {
        self.healthy.get()
    }

    fn seal(&self, aad: &[u8], plain: &[u8]) -> Result<([u8; NONCE_SIZE], Vec<u8>), Error> {
        let (nonce, cipher) = self.crypto(aad, None, plain).map_err(|e| self.report(e))?;
        Ok((nonce, cipher.to_vec()))
    }

    fn open(&self, aad: &[u8], nonce: &[u8; NONCE_SIZE], input: &[u8]) -> Result<Zeroizing<Vec<u8>>, Error> {
        self.crypto(aad, Some(nonce), input).map(|(_, bytes)| bytes).map_err(|e| self.report(e))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encodes_app_generation_and_key_id_operation() {
        let gen = generation("oneios.wrap.v1.0123456789abcdef0123456789abcdef");
        let mut g = gen.reader();
        assert!(g.token(LEVEL));
        let end = parcelable(&mut g, gen.size()).unwrap();
        assert_eq!((g.i32(), g.i64()), (DOMAIN_APP, -1));
        assert!(keystore_alias_valid(&g.string(60).unwrap()));
        g.set_position(end);
        assert_eq!(g.i32(), 0);
        assert_eq!(g.i32(), 8);
        for (tag, variant, value) in [
            (PURPOSE, VALUE_PURPOSE, ENCRYPT),
            (PURPOSE, VALUE_PURPOSE, DECRYPT),
            (ALGORITHM, VALUE_ALGORITHM, AES),
            (KEY_SIZE, VALUE_INTEGER, 256),
            (BLOCK_MODE, VALUE_BLOCK_MODE, GCM),
            (PADDING, VALUE_PADDING, PADDING_NONE),
            (MIN_MAC_LENGTH, VALUE_INTEGER, 128),
            (NO_AUTH_REQUIRED, VALUE_BOOL, 1),
        ] {
            let end = parcelable(&mut g, gen.size()).unwrap();
            assert_eq!((g.i32(), g.i32(), g.i32(), g.i32()), (tag, 1, variant, value));
            assert_eq!(g.position(), end);
        }
        assert_eq!(g.i32(), 0);
        assert_eq!(g.bytes().unwrap(), &[]);
        assert_eq!(g.position(), gen.size());
        let parcel = operation(-42, Some(&[4; NONCE_SIZE]));
        let mut o = parcel.reader();
        assert!(o.token(LEVEL));
        let end = parcelable(&mut o, parcel.size()).unwrap();
        assert_eq!((o.i32(), o.i64()), (DOMAIN_KEY_ID, -42));
        o.set_position(end);
        assert_eq!(o.i32(), 5);
        for _ in 0..4 {
            let end = parcelable(&mut o, parcel.size()).unwrap();
            o.set_position(end);
        }
        let end = parcelable(&mut o, parcel.size()).unwrap();
        assert_eq!((o.i32(), o.i32(), o.i32()), (NONCE, 1, VALUE_BLOB));
        assert_eq!(o.bytes().unwrap(), &[4; NONCE_SIZE]);
        assert_eq!(o.position(), end);
        assert_eq!(o.i32(), 0);
        assert_eq!(o.position(), parcel.size());
    }

    #[test]
    fn validates_a_tee_key_and_rejects_software_metadata() {
        for level in [0, 1, 2, 100] {
            let mut p = Parcel::new();
            p.put_parcelable(|p| {
                descriptor(p, DOMAIN_KEY_ID, -42, None);
                p.put_i32(level);
            });
            assert_eq!(tee_key_metadata(&mut p.reader(), p.size()), if level == 1 { Ok(-42) } else { Err(BAD_PARCEL) });
        }
    }

    #[test]
    fn reads_a_single_generated_nonce_and_checks_the_challenge() {
        let mut p = Parcel::new();
        p.put_i32(0);
        p.put_parcelable(|p| {
            p.put_i32(1);
            parameter(p, NONCE, VALUE_BLOB, |p| p.put_bytes(&[42; NONCE_SIZE]));
        });
        assert_eq!(output_nonce(&mut p.reader(), p.size()), Ok(Some([42; NONCE_SIZE])));
        assert_eq!(output_nonce(&mut p.reader(), p.size() - 1), Err(BAD_PARCEL));
        let mut p = Parcel::new();
        p.put_i32(1);
        p.put_i32(0);
        assert_eq!(output_nonce(&mut p.reader(), p.size()), Err(BAD_PARCEL));
    }
}
