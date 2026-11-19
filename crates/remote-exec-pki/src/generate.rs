use std::collections::BTreeMap;
use std::fmt;

use anyhow::{Context, ensure};
use rcgen::{
    BasicConstraints, CertificateParams, DnType, ExtendedKeyUsagePurpose, IsCa, Issuer, KeyPair,
    KeyUsagePurpose, PublicKeyData, SanType,
};
use time::OffsetDateTime;
use zeroize::Zeroizing;

use crate::spec::{DaemonCertSpec, DevInitSpec, SubjectAltName};
use crate::{CertificateOptions, DEFAULT_CA_VALIDITY_DAYS, inspect::certificate_der};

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
    pub broker_sans: Vec<SubjectAltName>,
}

pub struct CertificateAuthority {
    issuer: Issuer<'static, KeyPair>,
    pem_pair: GeneratedPemPair,
    validity: (OffsetDateTime, OffsetDateTime),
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
        self.issue_broker_cert_with_options(
            common_name,
            broker_id,
            &[],
            &CertificateOptions::default(),
        )
    }

    pub fn issue_broker_cert_with_options(
        &self,
        common_name: &str,
        broker_id: Option<&str>,
        sans: &[SubjectAltName],
        options: &CertificateOptions<'_>,
    ) -> anyhow::Result<GeneratedPemPair> {
        let mut params = broker_params(common_name, broker_id)?;
        if !sans.is_empty() {
            // Keep the automatically added principal; replace only endpoint names.
            params
                .subject_alt_names
                .retain(|name| matches!(name, SanType::URI(_)));
            append_endpoint_sans(&mut params, sans)?;
        }
        self.issue(params, options)
    }

    pub fn issue_daemon_cert(&self, daemon: &DaemonCertSpec) -> anyhow::Result<GeneratedPemPair> {
        self.issue_daemon_cert_with_options(daemon, &CertificateOptions::default())
    }

    pub fn issue_daemon_cert_with_options(
        &self,
        daemon: &DaemonCertSpec,
        options: &CertificateOptions<'_>,
    ) -> anyhow::Result<GeneratedPemPair> {
        daemon.validate()?;
        self.issue(daemon_params(daemon)?, options)
    }

    pub fn issue_reverse_broker_cert_with_principal(
        &self,
        common_name: &str,
        broker_id: Option<&str>,
    ) -> anyhow::Result<GeneratedPemPair> {
        let mut params = CertificateParams::new(vec![common_name.to_string()])?;
        params
            .distinguished_name
            .push(DnType::CommonName, common_name);
        params.extended_key_usages = vec![ExtendedKeyUsagePurpose::ServerAuth];
        if let Some(broker_id) = broker_id {
            params.subject_alt_names.push(SanType::URI(
                crate::Principal::broker(broker_id).uri()?.try_into()?,
            ));
        }
        self.issue(params, &CertificateOptions::default())
    }

    pub fn issue_reverse_daemon_cert_with_principal(
        &self,
        target: &str,
        daemon_id: &str,
    ) -> anyhow::Result<GeneratedPemPair> {
        let mut params = CertificateParams::new(Vec::new())?;
        params.subject_alt_names.push(SanType::URI(
            crate::Principal::daemon(daemon_id).uri()?.try_into()?,
        ));
        params.distinguished_name.push(DnType::CommonName, target);
        params.extended_key_usages = vec![ExtendedKeyUsagePurpose::ClientAuth];
        self.issue(params, &CertificateOptions::default())
    }

    fn issue(
        &self,
        mut params: CertificateParams,
        options: &CertificateOptions<'_>,
    ) -> anyhow::Result<GeneratedPemPair> {
        options.prepare(&mut params, Some(self.validity))?;
        let key = options.key_pair()?;
        params.key_usages = vec![KeyUsagePurpose::DigitalSignature];
        if key.algorithm() == &rcgen::PKCS_RSA_SHA256 {
            params.key_usages.push(KeyUsagePurpose::KeyEncipherment);
        }
        params.use_authority_key_identifier_extension = true;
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
    build_dev_init_bundle_from_ca_with_options(spec, ca, &[], &CertificateOptions::default())
}

pub fn build_dev_init_bundle_from_ca_with_options(
    spec: &DevInitSpec,
    ca: &CertificateAuthority,
    broker_sans: &[SubjectAltName],
    options: &CertificateOptions<'_>,
) -> anyhow::Result<GeneratedDevInitBundle> {
    spec.validate()?;
    ensure!(
        options.key_pem.is_none(),
        "dev-init requires independent generated leaf keys"
    );

    let broker = ca.issue_broker_cert_with_options(
        &spec.broker_common_name,
        spec.broker_id.as_deref(),
        broker_sans,
        options,
    )?;
    let reverse_broker = broker.clone();
    let mut daemons = BTreeMap::new();
    let mut reverse_daemons = BTreeMap::new();

    for daemon in &spec.daemon_specs {
        let pair = ca.issue_daemon_cert_with_options(daemon, options)?;
        daemons.insert(daemon.target.clone(), pair.clone());
        reverse_daemons.insert(daemon.target.clone(), pair);
    }

    Ok(GeneratedDevInitBundle {
        ca: ca.pem_pair.clone(),
        broker,
        daemons,
        reverse_broker,
        reverse_daemons,
        broker_sans: if broker_sans.is_empty() {
            vec![match spec.broker_common_name.parse() {
                Ok(ip) => SubjectAltName::Ip(ip),
                Err(_) => SubjectAltName::Dns(spec.broker_common_name.clone()),
            }]
        } else {
            broker_sans.to_vec()
        },
    })
}

pub fn generate_ca(common_name: &str) -> anyhow::Result<CertificateAuthority> {
    generate_ca_with_options(
        common_name,
        &CertificateOptions {
            validity_days: DEFAULT_CA_VALIDITY_DAYS,
            ..Default::default()
        },
    )
}

pub fn generate_ca_with_options(
    common_name: &str,
    options: &CertificateOptions<'_>,
) -> anyhow::Result<CertificateAuthority> {
    ensure!(
        !common_name.trim().is_empty(),
        "CA common name cannot be empty"
    );
    let mut params = CertificateParams::new(Vec::new())?;
    params
        .distinguished_name
        .push(DnType::CommonName, common_name);
    params.is_ca = IsCa::Ca(BasicConstraints::Constrained(0));
    params.key_usages = vec![KeyUsagePurpose::KeyCertSign, KeyUsagePurpose::CrlSign];
    options.prepare(&mut params, None)?;

    let key = options.key_pair()?;
    let cert = params.self_signed(&key)?;
    let key_pem = key.serialize_pem();
    let validity = (params.not_before, params.not_after);
    let issuer: Issuer<'static, KeyPair> = Issuer::new(params, key);
    Ok(CertificateAuthority {
        issuer,
        validity,
        pem_pair: GeneratedPemPair {
            cert_pem: cert.pem(),
            key_pem: PrivateKeyPem::new(key_pem),
        },
    })
}

pub fn load_ca_from_pem(cert_pem: &str, key_pem: &str) -> anyhow::Result<CertificateAuthority> {
    let key = KeyPair::from_pem(key_pem).context("parsing CA key PEM")?;
    let der = certificate_der(cert_pem)?;
    let (_, certificate) = x509_parser::parse_x509_certificate(&der)
        .map_err(|error| anyhow::anyhow!("parsing CA certificate DER: {error}"))?;
    ensure!(
        certificate.public_key().raw == key.subject_public_key_info(),
        "CA certificate and key do not match"
    );
    ensure!(certificate.is_ca(), "issuer certificate is not a CA");
    if let Some(usage) = certificate.key_usage()? {
        ensure!(
            usage.value.key_cert_sign(),
            "CA key usage does not permit certificate signing"
        );
    }
    let validity = (
        certificate.validity().not_before.to_datetime(),
        certificate.validity().not_after.to_datetime(),
    );
    let issuer: Issuer<'static, KeyPair> =
        Issuer::from_ca_cert_pem(cert_pem, key).context("parsing CA certificate PEM")?;

    Ok(CertificateAuthority {
        issuer,
        validity,
        pem_pair: GeneratedPemPair {
            cert_pem: cert_pem.to_string(),
            key_pem: PrivateKeyPem::new(key_pem.to_string()),
        },
    })
}

fn append_endpoint_sans(
    params: &mut CertificateParams,
    sans: &[SubjectAltName],
) -> anyhow::Result<()> {
    for san in sans {
        params.subject_alt_names.push(match san {
            SubjectAltName::Dns(name) => {
                ensure!(!name.trim().is_empty(), "DNS SAN cannot be empty");
                SanType::DnsName(name.clone().try_into()?)
            }
            SubjectAltName::Ip(ip) => SanType::IpAddress(*ip),
        });
    }
    Ok(())
}

fn broker_params(common_name: &str, broker_id: Option<&str>) -> anyhow::Result<CertificateParams> {
    ensure!(
        !common_name.trim().is_empty(),
        "broker common name cannot be empty"
    );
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
            crate::Principal::broker(broker_id).uri()?.try_into()?,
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
        .uri()?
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
