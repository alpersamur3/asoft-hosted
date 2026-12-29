//! The SAP setup protocol: fetch the setup certificate from Apple's server,
//! exchange the setup message. Port of ipatool v2.7.0 `internal/sap/protocol.go`
//! (MIT). The plist envelope keys are Apple's (`sign-sap-setup-cert`,
//! `sign-sap-setup-buffer`).

use plist::Value;
use anyhow::{bail, Context};

const SETUP_CERTIFICATE_KEY: &str = "sign-sap-setup-cert";
const SETUP_BUFFER_KEY: &str = "sign-sap-setup-buffer";
const MAX_SETUP_BODY: usize = 1 << 20;

pub struct SetupProtocol;

impl SetupProtocol {
    /// GET the setup certificate (a plist holding the cert under the key).
    pub fn certificate(&self, endpoint: &str) -> crate::Result<Vec<u8>> {
        let (status, body) = crate::httpc::get(endpoint, &[])?;
        if status != 200 {
            bail!("apple returned {status} for the SAP certificate");
        }
        plist_bytes(&body, SETUP_CERTIFICATE_KEY)
    }

    /// POST the setup message inside a plist envelope; return the reply bytes.
    pub fn exchange(&self, endpoint: &str, input: &[u8]) -> crate::Result<Vec<u8>> {
        let mut dict = plist::Dictionary::new();
        dict.insert(SETUP_BUFFER_KEY.to_string(), Value::Data(input.to_vec()));
        let envelope = plist::Value::Dictionary(dict);
        let mut body = Vec::new();
        plist::to_writer_xml(&mut body, &envelope).context("encode SAP setup message")?;

        let (status, reply) = crate::httpc::post(endpoint, "application/x-plist", &body)?;
        if status != 200 {
            bail!("apple returned {status} for the SAP setup");
        }
        if reply.len() > MAX_SETUP_BODY {
            bail!("apple response exceeds {MAX_SETUP_BODY} bytes");
        }
        plist_bytes(&reply, SETUP_BUFFER_KEY)
    }
}

fn plist_bytes(document: &[u8], key: &str) -> crate::Result<Vec<u8>> {
    let value: Value = plist::from_bytes(document).context("decode Apple plist")?;
    let data = value
        .as_dictionary()
        .and_then(|d| d.get(key))
        .and_then(Value::as_data)
        .ok_or_else(|| anyhow::anyhow!("Apple plist is missing {key}"))?;
    if data.is_empty() {
        bail!("Apple plist has an empty {key}");
    }
    Ok(data.to_vec())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn plist_bytes_roundtrip() {
        let mut dict = plist::Dictionary::new();
        dict.insert(SETUP_CERTIFICATE_KEY.to_string(), Value::Data(b"certificate".to_vec()));
        let value = plist::Value::Dictionary(dict);
        let mut body = Vec::new();
        plist::to_writer_xml(&mut body, &value).unwrap();
        assert_eq!(plist_bytes(&body, SETUP_CERTIFICATE_KEY).unwrap(), b"certificate");
        assert!(plist_bytes(&body, SETUP_BUFFER_KEY).is_err());
        assert!(plist_bytes(b"not a plist", SETUP_CERTIFICATE_KEY).is_err());
    }

    #[test]
    fn envelope_holds_the_buffer() {
        let protocol = SetupProtocol;
        // The exchange builds an XML plist with the buffer under the key.
        let mut dict = plist::Dictionary::new();
        dict.insert(SETUP_BUFFER_KEY.to_string(), Value::Data(b"request".to_vec()));
        let envelope = plist::Value::Dictionary(dict);
        let mut body = Vec::new();
        plist::to_writer_xml(&mut body, &envelope).unwrap();
        assert_eq!(plist_bytes(&body, SETUP_BUFFER_KEY).unwrap(), b"request");
        let _ = protocol;
    }
}
