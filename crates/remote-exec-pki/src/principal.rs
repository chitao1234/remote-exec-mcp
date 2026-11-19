//! Stable principal URI SANs carried by broker and daemon certificates.

use anyhow::{Context, ensure};
use x509_parser::extensions::GeneralName;

pub const BROKER_URI_PREFIX: &str = "remote-exec://remote-exec.invalid/broker/";
pub const DAEMON_URI_PREFIX: &str = "remote-exec://remote-exec.invalid/daemon/";

/// Principal IDs occupy one URI path segment, without escaping or normalization.
pub fn validate_principal_id(id: &str) -> anyhow::Result<()> {
    ensure!(
        !id.is_empty()
            && id != "."
            && id != ".."
            && id
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric()
                    || matches!(byte, b'-' | b'_' | b'.' | b'~')),
        "principal ID must be a nonempty URI path segment containing only ASCII letters, digits, '-', '_', '.', or '~', and must not be '.' or '..'"
    );
    Ok(())
}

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

    pub fn uri(&self) -> anyhow::Result<String> {
        validate_principal_id(self.id())?;
        Ok(match self {
            Self::Broker(id) => format!("{BROKER_URI_PREFIX}{id}"),
            Self::Daemon(id) => format!("{DAEMON_URI_PREFIX}{id}"),
        })
    }

    /// Unrelated URIs have no principal; a recognized role with an invalid ID
    /// is an error, including when another SAN carries a valid principal.
    pub fn from_uri(uri: &str) -> anyhow::Result<Option<Self>> {
        let principal = if let Some(id) = uri.strip_prefix(BROKER_URI_PREFIX) {
            Self::Broker(id.to_string())
        } else if let Some(id) = uri.strip_prefix(DAEMON_URI_PREFIX) {
            Self::Daemon(id.to_string())
        } else {
            return Ok(None);
        };
        validate_principal_id(principal.id())?;
        Ok(Some(principal))
    }
}

/// Return every remote-exec principal URI SAN in a DER certificate.
pub fn certificate_principals(cert_der: &[u8]) -> anyhow::Result<Vec<Principal>> {
    let (_, certificate) = x509_parser::parse_x509_certificate(cert_der)
        .map_err(|error| anyhow::anyhow!("parsing certificate: {error}"))?;
    let mut principals = Vec::new();
    for extension in certificate.tbs_certificate.extensions().iter() {
        if let x509_parser::extensions::ParsedExtension::SubjectAlternativeName(sans) =
            extension.parsed_extension()
        {
            for name in sans.general_names.iter() {
                if let GeneralName::URI(uri) = name {
                    if let Some(principal) = Principal::from_uri(uri)? {
                        principals.push(principal);
                    }
                }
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
        for (principal, uri) in [
            (
                Principal::broker("00000000-0000-4000-8000-000000000001"),
                "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-000000000001",
            ),
            (
                Principal::daemon("Daemon-a_1.2~"),
                "remote-exec://remote-exec.invalid/daemon/Daemon-a_1.2~",
            ),
        ] {
            assert_eq!(principal.uri().unwrap(), uri);
            assert_eq!(Principal::from_uri(uri).unwrap(), Some(principal));
        }
    }

    #[test]
    fn legacy_and_noncanonical_namespaces_are_not_principals() {
        for uri in [
            "urn:remote-exec:broker:broker-a",
            "urn:remote-exec:daemon:daemon-a",
            "https://remote-exec.invalid/broker/broker-a",
            "REMOTE-EXEC://remote-exec.invalid/broker/broker-a",
            "remote-exec://REMOTE-EXEC.invalid/broker/broker-a",
            "remote-exec://remote-exec.invalid.evil/broker/broker-a",
            "remote-exec://other.invalid/broker/broker-a",
            "remote-exec://user@remote-exec.invalid/broker/broker-a",
            "remote-exec://remote-exec.invalid:443/broker/broker-a",
            "remote-exec://remote-exec.invalid./broker/broker-a",
            "remote-exec://remote-exec.invalid/Broker/broker-a",
            "remote-exec://remote-exec.invalid/default/broker/broker-a",
            "urn:example:other",
        ] {
            assert!(Principal::from_uri(uri).unwrap().is_none(), "{uri}");
            let der = certificate_with_uris(&[uri]);
            assert!(
                required_principal_id(&der, Principal::broker(""), "broker").is_err(),
                "{uri}"
            );
        }
    }

    #[test]
    fn invalid_ids_fail_both_issuance_and_certificate_parsing() {
        let ca = crate::generate_ca("test-ca").unwrap();
        for id in [
            "", ".", "..", "a/b", "a/", "a?b", "a#b", "a%2Fb", "%41", "a:b", "a b", "a\0b", "a\nb",
            "a\\b", "\u{00e9}",
        ] {
            for principal in [Principal::broker(id), Principal::daemon(id)] {
                assert!(principal.uri().is_err(), "{principal:?}");
            }
            let spec = crate::DaemonCertSpec {
                daemon_id: Some(id.to_string()),
                ..crate::DaemonCertSpec::localhost("builder-a")
            };
            assert!(ca.issue_daemon_cert(&spec).is_err(), "{id:?}");
            assert!(
                ca.issue_broker_cert_with_principal("broker", Some(id))
                    .is_err(),
                "{id:?}"
            );
            assert!(
                ca.issue_reverse_broker_cert_with_principal("localhost", Some(id))
                    .is_err(),
                "{id:?}"
            );
            assert!(
                ca.issue_reverse_daemon_cert_with_principal("builder-a", id)
                    .is_err(),
                "{id:?}"
            );
            for prefix in [
                "remote-exec://remote-exec.invalid/broker/",
                "remote-exec://remote-exec.invalid/daemon/",
            ] {
                let uri = format!("{prefix}{id}");
                assert!(Principal::from_uri(&uri).is_err(), "{uri:?}");
                // IA5String cannot represent non-ASCII, but the URI parser
                // above must reject it even before certificate construction.
                if uri.is_ascii() {
                    let der = certificate_with_uris(&[&uri]);
                    assert!(certificate_principals(&der).is_err(), "{uri:?}");
                }
            }
        }
    }

    #[test]
    fn required_role_is_unique_and_invalid_companions_are_not_ignored() {
        let broker = "remote-exec://remote-exec.invalid/broker/broker-a";
        let daemon = "remote-exec://remote-exec.invalid/daemon/daemon-a";
        let der = certificate_with_uris(&["https://example.invalid/other", broker, daemon]);
        assert_eq!(
            required_principal_id(&der, Principal::broker(""), "broker").unwrap(),
            "broker-a"
        );
        assert_eq!(
            required_principal_id(&der, Principal::daemon(""), "daemon").unwrap(),
            "daemon-a"
        );
        for uris in [
            vec![broker, broker],
            vec![broker, "remote-exec://remote-exec.invalid/broker/other"],
            vec![broker, "remote-exec://remote-exec.invalid/broker/"],
            vec![broker, "remote-exec://remote-exec.invalid/broker/a/b"],
        ] {
            let der = certificate_with_uris(&uris);
            assert!(required_principal_id(&der, Principal::broker(""), "broker").is_err());
        }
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

    #[test]
    fn reverse_certificates_preserve_ids_and_optional_broker_principal() {
        let ca = crate::generate_ca("test-ca").unwrap();
        let broker = ca
            .issue_reverse_broker_cert_with_principal("localhost", Some("Broker-A"))
            .unwrap();
        assert_eq!(
            required_principal_id(
                &pem_cert_der(&broker.cert_pem),
                Principal::broker(""),
                "broker"
            )
            .unwrap(),
            "Broker-A"
        );
        let daemon = ca
            .issue_reverse_daemon_cert_with_principal("builder-a", "Daemon-A")
            .unwrap();
        assert_eq!(
            required_principal_id(
                &pem_cert_der(&daemon.cert_pem),
                Principal::daemon(""),
                "daemon"
            )
            .unwrap(),
            "Daemon-A"
        );
        for broker in [
            ca.issue_broker_cert("broker").unwrap(),
            ca.issue_reverse_broker_cert_with_principal("localhost", None)
                .unwrap(),
        ] {
            assert!(
                certificate_principals(&pem_cert_der(&broker.cert_pem))
                    .unwrap()
                    .is_empty()
            );
        }
    }

    fn certificate_with_uris(uris: &[&str]) -> Vec<u8> {
        let mut params = rcgen::CertificateParams::new(Vec::new()).unwrap();
        params.subject_alt_names = uris
            .iter()
            .map(|uri| rcgen::SanType::URI((*uri).try_into().unwrap()))
            .collect();
        params
            .self_signed(&rcgen::KeyPair::generate().unwrap())
            .unwrap()
            .der()
            .to_vec()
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
