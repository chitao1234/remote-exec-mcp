use std::collections::BTreeMap;
use std::fmt;
use std::io::Cursor;

use anyhow::{Context, ensure};
use rcgen::{
    BasicConstraints, CertificateParams, DnType, ExtendedKeyUsagePurpose, IsCa, Issuer, KeyPair,
    PublicKeyData, SanType,
};
use zeroize::Zeroizing;

use crate::spec::{DaemonCertSpec, DevInitSpec, SubjectAltName};

#[derive(Debug, Clone)]
pub struct GeneratedPemPair {
    pub cert_pem: String,
    pub key_pem: PrivateKeyPem,
}

pub struct PrivateKeyPem(Zeroizing<String>);

impl PrivateKeyPem {
    pub fn new(value: String) -> Self {
        Self(Zeroizing::new(value))
    }

    pub fn as_str(&self) -> &str {
        self.0.as_str()
    }
}

impl Clone for PrivateKeyPem {
    fn clone(&self) -> Self {
        Self::new(self.as_str().to_string())
    }
}

impl fmt::Debug for PrivateKeyPem {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("PrivateKeyPem(<redacted>)")
    }
}

#[derive(Debug, Clone)]
pub struct GeneratedDevInitBundle {
    pub ca: GeneratedPemPair,
    pub broker: GeneratedPemPair,
    pub daemons: BTreeMap<String, GeneratedPemPair>,
    pub reverse_broker: GeneratedPemPair,
    pub reverse_daemons: BTreeMap<String, GeneratedPemPair>,
}

pub struct CertificateAuthority {
    issuer: Issuer<'static, KeyPair>,
    pem_pair: GeneratedPemPair,
}

impl CertificateAuthority {
    pub fn cert_pem(&self) -> &str {
        &self.pem_pair.cert_pem
    }

    pub fn key_pem(&self) -> &PrivateKeyPem {
        &self.pem_pair.key_pem
    }

    pub fn pem_pair(&self) -> &GeneratedPemPair {
        &self.pem_pair
    }

    pub fn issue_broker_cert(&self, common_name: &str) -> anyhow::Result<GeneratedPemPair> {
        self.issue_broker_cert_with_principal(common_name, None)
    }

    pub fn issue_broker_cert_with_principal(
        &self,
        common_name: &str,
        broker_id: Option<&str>,
    ) -> anyhow::Result<GeneratedPemPair> {
        let key = KeyPair::generate()?;
        let params = broker_params(common_name, broker_id)?;
        let cert = params.signed_by(&key, &self.issuer)?;
        Ok(GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key.serialize_pem()),
        })
    }

    pub fn issue_daemon_cert(&self, daemon: &DaemonCertSpec) -> anyhow::Result<GeneratedPemPair> {
        let key = KeyPair::generate()?;
        let params = daemon_params(daemon)?;
        let cert = params.signed_by(&key, &self.issuer)?;
        Ok(GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key.serialize_pem()),
        })
    }

    pub fn issue_reverse_broker_cert(&self, common_name: &str) -> anyhow::Result<GeneratedPemPair> {
        self.issue_reverse_broker_cert_with_principal(common_name, None)
    }

    pub fn issue_reverse_broker_cert_with_principal(
        &self,
        common_name: &str,
        broker_id: Option<&str>,
    ) -> anyhow::Result<GeneratedPemPair> {
        let key = KeyPair::generate()?;
        let mut params = CertificateParams::new(vec![common_name.to_string()])?;
        params
            .distinguished_name
            .push(DnType::CommonName, common_name);
        params.extended_key_usages = vec![ExtendedKeyUsagePurpose::ServerAuth];
        if let Some(broker_id) = broker_id {
            params.subject_alt_names.push(SanType::URI(
                crate::Principal::broker(broker_id).uri().try_into()?,
            ));
        }
        let cert = params.signed_by(&key, &self.issuer)?;
        Ok(GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key.serialize_pem()),
        })
    }

    pub fn issue_reverse_daemon_cert(&self, target: &str) -> anyhow::Result<GeneratedPemPair> {
        self.issue_reverse_daemon_cert_with_principal(target, target)
    }

    pub fn issue_reverse_daemon_cert_with_principal(
        &self,
        target: &str,
        daemon_id: &str,
    ) -> anyhow::Result<GeneratedPemPair> {
        let key = KeyPair::generate()?;
        let mut params = CertificateParams::new(Vec::new())?;
        params.subject_alt_names.push(SanType::URI(
            crate::Principal::daemon(daemon_id).uri().try_into()?,
        ));
        params.distinguished_name.push(DnType::CommonName, target);
        params.extended_key_usages = vec![ExtendedKeyUsagePurpose::ClientAuth];
        let cert = params.signed_by(&key, &self.issuer)?;
        Ok(GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key.serialize_pem()),
        })
    }
}

impl fmt::Debug for CertificateAuthority {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("CertificateAuthority")
            .field("pem_pair", &self.pem_pair)
            .finish_non_exhaustive()
    }
}

pub fn build_dev_init_bundle(spec: &DevInitSpec) -> anyhow::Result<GeneratedDevInitBundle> {
    let ca = generate_ca(&spec.ca_common_name)?;
    build_dev_init_bundle_from_ca(spec, &ca)
}

pub fn build_dev_init_bundle_from_ca(
    spec: &DevInitSpec,
    ca: &CertificateAuthority,
) -> anyhow::Result<GeneratedDevInitBundle> {
    spec.validate()?;

    let broker =
        ca.issue_broker_cert_with_principal(&spec.broker_common_name, spec.broker_id.as_deref())?;
    let reverse_broker = broker.clone();
    let mut daemons = BTreeMap::new();
    let mut reverse_daemons = BTreeMap::new();

    for daemon in &spec.daemon_specs {
        let pair = ca.issue_daemon_cert(daemon)?;
        daemons.insert(daemon.target.clone(), pair.clone());
        reverse_daemons.insert(daemon.target.clone(), pair);
    }

    Ok(GeneratedDevInitBundle {
        ca: ca.pem_pair.clone(),
        broker,
        daemons,
        reverse_broker,
        reverse_daemons,
    })
}

pub fn generate_ca(common_name: &str) -> anyhow::Result<CertificateAuthority> {
    let mut params = CertificateParams::new(Vec::new())?;
    params
        .distinguished_name
        .push(DnType::CommonName, common_name);
    params.is_ca = IsCa::Ca(BasicConstraints::Constrained(0));

    let key = KeyPair::generate()?;
    let cert = params.self_signed(&key)?;
    let key_pem = key.serialize_pem();
    let issuer: Issuer<'static, KeyPair> = Issuer::new(params, key);
    Ok(CertificateAuthority {
        issuer,
        pem_pair: GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key_pem),
        },
    })
}

pub fn load_ca_from_pem(cert_pem: &str, key_pem: &str) -> anyhow::Result<CertificateAuthority> {
    let key = KeyPair::from_pem(key_pem).context("parsing CA key PEM")?;
    ensure!(
        certificate_public_key_der(cert_pem)? == key.subject_public_key_info(),
        "CA certificate and key do not match"
    );
    let issuer: Issuer<'static, KeyPair> =
        Issuer::from_ca_cert_pem(cert_pem, key).context("parsing CA certificate PEM")?;

    Ok(CertificateAuthority {
        issuer,
        pem_pair: GeneratedPemPair {
            cert_pem: cert_pem.to_string(),
            key_pem: PrivateKeyPem::new(key_pem.to_string()),
        },
    })
}

fn certificate_public_key_der(cert_pem: &str) -> anyhow::Result<Vec<u8>> {
    let mut reader = Cursor::new(cert_pem.as_bytes());
    let cert = rustls_pemfile::certs(&mut reader)
        .next()
        .transpose()
        .context("reading CA certificate PEM")?
        .context("missing CA certificate PEM block")?;
    let (_, parsed) = x509_parser::parse_x509_certificate(cert.as_ref())
        .map_err(|err| anyhow::anyhow!("parsing CA certificate DER: {err}"))?;
    Ok(parsed.public_key().raw.to_vec())
}

fn broker_params(common_name: &str, broker_id: Option<&str>) -> anyhow::Result<CertificateParams> {
    let mut params = CertificateParams::new(vec![common_name.to_string()])?;
    params
        .distinguished_name
        .push(DnType::CommonName, common_name);
    params.extended_key_usages = vec![
        ExtendedKeyUsagePurpose::ClientAuth,
        ExtendedKeyUsagePurpose::ServerAuth,
    ];
    if let Some(broker_id) = broker_id {
        params.subject_alt_names.push(SanType::URI(
            crate::Principal::broker(broker_id).uri().try_into()?,
        ));
    }
    Ok(params)
}

fn daemon_params(daemon: &DaemonCertSpec) -> anyhow::Result<CertificateParams> {
    let dns_names = daemon
        .sans
        .iter()
        .filter_map(|san| match san {
            SubjectAltName::Dns(name) => Some(name.clone()),
            SubjectAltName::Ip(_) => None,
        })
        .collect::<Vec<_>>();

    let mut params = CertificateParams::new(dns_names)?;
    params
        .distinguished_name
        .push(DnType::CommonName, daemon.target.clone());
    params.extended_key_usages = vec![
        ExtendedKeyUsagePurpose::ServerAuth,
        ExtendedKeyUsagePurpose::ClientAuth,
    ];
    params.subject_alt_names.push(SanType::URI(
        crate::Principal::daemon(
            daemon
                .daemon_id
                .as_deref()
                .unwrap_or(daemon.target.as_str()),
        )
        .uri()
        .try_into()?,
    ));

    for san in &daemon.sans {
        if let SubjectAltName::Ip(addr) = san {
            params.subject_alt_names.push(SanType::IpAddress(*addr));
        }
    }

    Ok(params)
}

#[cfg(test)]
mod tests {
    use rcgen::ExtendedKeyUsagePurpose;

    use super::{broker_params, daemon_params};
    use crate::spec::DaemonCertSpec;

    #[test]
    fn broker_params_use_client_and_server_auth_with_dns_san() {
        let params = broker_params("remote-exec-broker", None).expect("broker params");
        assert_eq!(
            params.extended_key_usages,
            vec![
                ExtendedKeyUsagePurpose::ClientAuth,
                ExtendedKeyUsagePurpose::ServerAuth
            ]
        );
        assert!(!params.subject_alt_names.is_empty());
    }

    #[test]
    fn daemon_params_use_server_and_client_auth_and_copy_sans() {
        let params = daemon_params(&DaemonCertSpec::localhost("builder-a")).expect("daemon params");
        assert_eq!(
            params.extended_key_usages,
            vec![
                ExtendedKeyUsagePurpose::ServerAuth,
                ExtendedKeyUsagePurpose::ClientAuth
            ]
        );
        assert!(!params.subject_alt_names.is_empty());
    }
}
