//! Stable principal URI SANs carried by broker and daemon certificates.

use anyhow::Context;
use x509_parser::extensions::GeneralName;

pub const BROKER_URI_PREFIX: &str = "urn:remote-exec:broker:";
pub const DAEMON_URI_PREFIX: &str = "urn:remote-exec:daemon:";

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Principal {
    Broker(String),
    Daemon(String),
}

impl Principal {
    pub fn id(&self) -> &str {
        match self {
            Self::Broker(id) | Self::Daemon(id) => id,
        }
    }

    pub fn broker(id: impl Into<String>) -> Self {
        Self::Broker(id.into())
    }

    pub fn daemon(id: impl Into<String>) -> Self {
        Self::Daemon(id.into())
    }

    pub fn uri(&self) -> String {
        match self {
            Self::Broker(id) => format!("{BROKER_URI_PREFIX}{id}"),
            Self::Daemon(id) => format!("{DAEMON_URI_PREFIX}{id}"),
        }
    }

    pub fn from_uri(uri: &str) -> Option<Self> {
        if let Some(id) = uri.strip_prefix(BROKER_URI_PREFIX) {
            return Some(Self::Broker(id.to_string()));
        }
        if let Some(id) = uri.strip_prefix(DAEMON_URI_PREFIX) {
            return Some(Self::Daemon(id.to_string()));
        }
        None
    }
}

/// Return every remote-exec principal URI SAN in a DER certificate.
pub fn certificate_principals(cert_der: &[u8]) -> anyhow::Result<Vec<Principal>> {
    let (_, certificate) = x509_parser::parse_x509_certificate(cert_der)
        .map_err(|error| anyhow::anyhow!("parsing certificate: {error}"))?;
    let mut principals = Vec::new();
    let sans = certificate
        .tbs_certificate
        .extensions()
        .iter()
        .find_map(|extension| {
            if let x509_parser::extensions::ParsedExtension::SubjectAlternativeName(sans) =
                extension.parsed_extension()
            {
                Some(sans)
            } else {
                None
            }
        });
    let Some(sans) = sans else {
        return Ok(principals);
    };
    for name in sans.general_names.iter() {
        if let GeneralName::URI(uri) = name {
            if let Some(principal) = Principal::from_uri(uri) {
                principals.push(principal);
            }
        }
    }
    Ok(principals)
}

/// Require exactly one principal of the expected role and return its id.
pub fn required_principal_id(
    cert_der: &[u8],
    expected_role: Principal,
    description: &str,
) -> anyhow::Result<String> {
    let principals = certificate_principals(cert_der)
        .with_context(|| format!("reading {description} principal"))?;
    let matches = principals
        .into_iter()
        .filter(|principal| {
            std::mem::discriminant(principal) == std::mem::discriminant(&expected_role)
        })
        .collect::<Vec<_>>();
    match matches.as_slice() {
        [principal] => Ok(principal.id().to_string()),
        [] => anyhow::bail!("{description} certificate is missing a principal URI SAN"),
        _ => anyhow::bail!("{description} certificate has multiple principal URI SANs"),
    }
}

#[cfg(test)]
mod tests {
    use super::{Principal, certificate_principals, required_principal_id};

    #[test]
    fn principal_uris_round_trip() {
        let broker = Principal::broker("00000000-0000-4000-8000-000000000001");
        assert_eq!(Principal::from_uri(&broker.uri()), Some(broker));
        let daemon = Principal::daemon("daemon-a");
        assert_eq!(Principal::from_uri(&daemon.uri()), Some(daemon));
        assert!(Principal::from_uri("urn:example:other").is_none());
    }

    #[test]
    fn generated_broker_certificate_carries_its_principal() {
        let ca = crate::generate_ca("test-ca").unwrap();
        let pair = ca
            .issue_broker_cert_with_principal("broker", Some("broker-id"))
            .unwrap();
        let der = pem_cert_der(&pair.cert_pem);
        let principals = certificate_principals(&der).unwrap();
        assert_eq!(principals, vec![Principal::Broker("broker-id".to_string())]);
        assert_eq!(
            required_principal_id(&der, Principal::Broker(String::new()), "broker").unwrap(),
            "broker-id"
        );
    }

    #[test]
    fn generated_daemon_certificate_carries_its_principal() {
        let ca = crate::generate_ca("test-ca").unwrap();
        let spec = crate::DaemonCertSpec {
            target: "builder-a".to_string(),
            daemon_id: Some("daemon-id".to_string()),
            sans: crate::DaemonCertSpec::localhost("builder-a").sans,
        };
        let pair = ca.issue_daemon_cert(&spec).unwrap();
        let der = pem_cert_der(&pair.cert_pem);
        assert_eq!(
            required_principal_id(&der, Principal::Daemon(String::new()), "daemon").unwrap(),
            "daemon-id"
        );
    }

    fn pem_cert_der(pem: &str) -> Vec<u8> {
        let mut reader = std::io::Cursor::new(pem.as_bytes());
        rustls_pemfile::certs(&mut reader)
            .next()
            .unwrap()
            .unwrap()
            .as_ref()
            .to_vec()
    }
}
