//! The SAP signer: assets + machine + initialize, then the setup handshake
//! with Apple (certificate GET + exchange POST), and finally `sign`. Port of
//! ipatool v2.7.0 `internal/sap/signer_local.go` (MIT).

use crate::assets;
use crate::machine::Machine;
use crate::protocol::SetupProtocol;
use anyhow::bail;

#[derive(Clone)]
pub struct Config {
    pub setup_url: String,
    pub certificate_url: String,
    pub version: u32,
    pub hardware_id: Vec<u8>,
}

impl Config {
    /// The OneiOS defaults (the reference's `sap` config, with OneiOS's own
    /// hardware ID marker).
    pub fn oneios() -> Config {
        Config {
            setup_url: crate::SAP_SETUP_URL.to_string(),
            certificate_url: crate::SAP_CERTIFICATE_URL.to_string(),
            version: crate::SAP_VERSION,
            hardware_id: crate::SAP_HARDWARE_ID.to_vec(),
        }
    }

    /// The URLs whose hosts a warm-up probe has to reach: the setup endpoint (the signer host) and,
    /// when it is another host, the certificate endpoint. One URL per host.
    pub fn probe_urls(&self) -> Vec<String> {
        let host_of = |u: &str| url::Url::parse(u).ok().and_then(|p| p.host_str().map(str::to_string));
        let mut urls = vec![self.setup_url.clone()];
        if host_of(&self.certificate_url) != host_of(&self.setup_url) {
            urls.push(self.certificate_url.clone());
        }
        urls
    }

    pub fn validate(&self) -> crate::Result<()> {
        if self.version != crate::SAP_VERSION {
            bail!("unsupported SAP version {}", self.version);
        }
        if self.hardware_id.is_empty() || self.hardware_id.len() > 20 {
            bail!("SAP hardware ID must contain between 1 and 20 bytes");
        }
        validate_endpoint("setup", &self.setup_url)?;
        validate_endpoint("certificate", &self.certificate_url)?;
        Ok(())
    }
}

fn validate_endpoint(label: &str, value: &str) -> crate::Result<()> {
    let parsed = url::Url::parse(value)
        .map_err(|_| anyhow::anyhow!("SAP {label} URL must be an absolute HTTPS URL"))?;
    if parsed.scheme() != "https" || parsed.host_str().is_none() || !parsed.username().is_empty() {
        bail!("SAP {label} URL must be an absolute HTTPS URL");
    }
    Ok(())
}

pub struct Signer {
    machine: Option<Machine>,
    context: u64,
    hardware: Vec<u8>,
    closed: bool,
}

impl Signer {
    /// Build the signer: load assets, start the machine, initialize the SAP
    /// session and complete the setup handshake with Apple.
    pub fn new(config: &Config, home_override: Option<std::path::PathBuf>) -> crate::Result<Signer> {
        config.validate()?;
        let t0 = std::time::Instant::now();
        let phase = |what: &str| {
            crate::service::log(&format!("sapd: setup: {what} ({:.1} s)", t0.elapsed().as_secs_f64()));
        };
        let bundle = assets::load(home_override.as_deref())?;
        phase("assets ready");
        let mut machine = Machine::open_owned(bundle)?;
        phase("machine up");
        let context = machine.initialize(&config.hardware_id)?;
        phase("initialized");

        let protocol = SetupProtocol;
        let certificate = protocol.certificate(&config.certificate_url)?;
        phase(&format!("certificate {} bytes", certificate.len()));
        let (request, state) = machine.exchange(config.version, &config.hardware_id, context, &certificate)?;
        if state != 1 {
            bail!("SAP setup entered unexpected state {state}");
        }
        if request.is_empty() {
            bail!("SAP setup message is empty");
        }
        phase(&format!("request {} bytes", request.len()));
        let reply = protocol.exchange(&config.setup_url, &request)?;
        phase(&format!("reply {} bytes", reply.len()));
        let (_, state) = machine.exchange(config.version, &config.hardware_id, context, &reply)?;
        if state != 0 {
            bail!("SAP setup completed in unexpected state {state}");
        }
        phase("done");

        Ok(Signer {
            machine: Some(machine),
            context,
            hardware: config.hardware_id.clone(),
            closed: false,
        })
    }

    /// Sign `input` with the SAP session; the signature Apple's software would
    /// make for these bytes.
    pub fn sign(&mut self, input: &[u8]) -> crate::Result<Vec<u8>> {
        if self.closed {
            bail!("SAP signer is closed");
        }
        let machine = self
            .machine
            .as_mut()
            .ok_or_else(|| anyhow::anyhow!("SAP signer has no machine"))?;
        let signature = machine.sign(self.context, input)?;
        if signature.is_empty() {
            bail!("sign Apple request: signature is empty");
        }
        Ok(signature)
    }

    /// Tear down the session and drop the machine.
    pub fn close(&mut self) {
        if self.closed {
            return;
        }
        self.closed = true;
        if let Some(mut machine) = self.machine.take() {
            let _ = machine.teardown(self.context);
            self.context = 0;
            drop(machine);
        }
        for b in self.hardware.iter_mut() {
            *b = 0;
        }
    }
}

impl Drop for Signer {
    fn drop(&mut self) {
        self.close();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn probe_urls_one_per_host() {
        let c = Config::oneios();
        let urls = c.probe_urls();
        assert_eq!(urls, vec![crate::SAP_SETUP_URL.to_string(), crate::SAP_CERTIFICATE_URL.to_string()]);
        let same = Config { certificate_url: "https://fpinit.itunes.apple.com/other".into(), ..Config::oneios() };
        assert_eq!(same.probe_urls(), vec![crate::SAP_SETUP_URL.to_string()]);
    }

    #[test]
    fn config_validation() {
        let mut c = Config::oneios();
        c.validate().unwrap();
        c.version = 210;
        assert!(c.validate().is_err());
        let c2 = Config { version: 200, hardware_id: vec![], ..Config::oneios() };
        assert!(c2.validate().is_err());
        let c3 = Config { setup_url: "/setup".into(), ..Config::oneios() };
        assert!(c3.validate().is_err());
        let c4 = Config { certificate_url: "http://x/cert".into(), ..Config::oneios() };
        assert!(c4.validate().is_err());
        let c5 = Config { setup_url: "https://user@x/setup".into(), ..Config::oneios() };
        assert!(c5.validate().is_err());
    }
}
