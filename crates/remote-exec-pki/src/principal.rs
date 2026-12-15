//! Stable principal URI SANs carried by broker and daemon certificates.

use anyhow::{Context, ensure};
use x509_parser::extensions::GeneralName;

pub const BROKER_URI_PREFIX: &str = "remote-exec://remote-exec.invalid/broker/";
pub const DAEMON_URI_PREFIX: &str = "remote-exec://remote-exec.invalid/daemon/";

/// Principal IDs use the canonical bare UUID spelling in URI SANs.
pub fn validate_principal_id(id: &str) -> anyhow::Result<()> {
    let parsed = uuid::Uuid::parse_str(id).context("principal ID must be a UUID")?;
    ensure!(
        parsed.hyphenated().to_string() == id,
        "principal ID must use the canonical bare UUID format"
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

/// Require exactly one remote-exec principal across both roles, then check its
/// role. Unrelated SANs do not affect the node identity.
pub fn required_principal_id(
    cert_der: &[u8],
    expected_role: Principal,
    description: &str,
) -> anyhow::Result<String> {
    let principals = certificate_principals(cert_der)
        .with_context(|| format!("reading {description} principal"))?;
    match principals.as_slice() {
        [principal] => {
            ensure!(
                std::mem::discriminant(principal) == std::mem::discriminant(&expected_role),
                "{description} certificate principal has the wrong role"
            );
            Ok(principal.id().to_string())
        }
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
                Principal::daemon("00000000-0000-4000-8000-000000000002"),
                "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-000000000002",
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
            "",
            ".",
            "..",
            "a/b",
            "a/",
            "a?b",
            "a#b",
            "a%2Fb",
            "%41",
            "a:b",
            "a b",
            "a\0b",
            "a\nb",
            "a\\b",
            "\u{00e9}",
            "daemon-a",
            "00000000000040008000000000000001",
            "00000000-0000-4000-8000-00000000000A",
            "{00000000-0000-4000-8000-000000000001}",
            "urn:uuid:00000000-0000-4000-8000-000000000001",
            "00000000_0000-4000-8000-000000000001",
            "00000000-0000-4000-8000-00000000000g",
        ] {
            for principal in [Principal::broker(id), Principal::daemon(id)] {
                assert!(principal.uri().is_err(), "{principal:?}");
            }
            let spec = crate::DaemonCertSpec::localhost("builder-a", id);
            assert!(ca.issue_daemon_cert(&spec).is_err(), "{id:?}");
            assert!(
                ca.issue_broker_cert_with_principal("broker", Some(id))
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
    fn certificate_identity_is_unique_across_roles_and_invalid_companions_are_not_ignored() {
        let broker =
            "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-000000000001";
        let daemon =
            "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-000000000002";
        let der = certificate_with_uris(&["https://example.invalid/other", broker]);
        assert_eq!(
            required_principal_id(&der, Principal::broker(""), "broker").unwrap(),
            "00000000-0000-4000-8000-000000000001"
        );
        assert!(required_principal_id(&der, Principal::daemon(""), "daemon").is_err());
        let der = certificate_with_uris(&["https://example.invalid/other", daemon]);
        assert_eq!(
            required_principal_id(&der, Principal::daemon(""), "daemon").unwrap(),
            "00000000-0000-4000-8000-000000000002"
        );
        for uris in [
            vec![broker, broker],
            vec![broker, daemon],
            vec![
                broker,
                "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-000000000003",
            ],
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
        let id = "00000000-0000-4000-8000-000000000001";
        let pair = ca
            .issue_broker_cert_with_principal("broker", Some(id))
            .unwrap();
        let der = pem_cert_der(&pair.cert_pem);
        let principals = certificate_principals(&der).unwrap();
        assert_eq!(principals, vec![Principal::Broker(id.to_string())]);
        assert_eq!(
            required_principal_id(&der, Principal::Broker(String::new()), "broker").unwrap(),
            id
        );
    }

    #[test]
    fn generated_daemon_certificate_carries_its_principal() {
        let ca = crate::generate_ca("test-ca").unwrap();
        let id = "00000000-0000-4000-8000-000000000002";
        let spec = crate::DaemonCertSpec::localhost("builder-a", id);
        let pair = ca.issue_daemon_cert(&spec).unwrap();
        let der = pem_cert_der(&pair.cert_pem);
        assert_eq!(
            required_principal_id(&der, Principal::Daemon(String::new()), "daemon").unwrap(),
            id
        );
    }

    #[test]
    fn broker_and_daemon_certificates_preserve_principals() {
        let ca = crate::generate_ca("test-ca").unwrap();
        let broker_id = "00000000-0000-4000-8000-000000000003";
        let broker = ca
            .issue_broker_cert_with_principal("localhost", Some(broker_id))
            .unwrap();
        assert_eq!(
            required_principal_id(
                &pem_cert_der(&broker.cert_pem),
                Principal::broker(""),
                "broker"
            )
            .unwrap(),
            broker_id
        );
        let daemon_id = "00000000-0000-4000-8000-000000000004";
        let daemon = ca
            .issue_daemon_cert(&crate::DaemonCertSpec::localhost("builder-a", daemon_id))
            .unwrap();
        assert_eq!(
            required_principal_id(
                &pem_cert_der(&daemon.cert_pem),
                Principal::daemon(""),
                "daemon"
            )
            .unwrap(),
            daemon_id
        );
        let broker_without_id = ca.issue_broker_cert("broker").unwrap();
        assert!(
            certificate_principals(&pem_cert_der(&broker_without_id.cert_pem))
                .unwrap()
                .is_empty()
        );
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
