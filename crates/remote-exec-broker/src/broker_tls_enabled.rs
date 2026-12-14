use std::sync::{Arc, OnceLock};

use anyhow::Context;
use rustls::RootCertStore;
use rustls::client::WebPkiServerVerifier;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, ServerName, UnixTime};
use rustls::server::ParsedCertificate;
use rustls::{DigitallySignedStruct, SignatureScheme};

use crate::config::TargetConfig;

pub(crate) fn install_crypto_provider() -> anyhow::Result<()> {
    static INIT: OnceLock<Result<(), String>> = OnceLock::new();

    INIT.get_or_init(|| {
        if rustls::crypto::CryptoProvider::get_default().is_some() {
            return Ok(());
        }

        let provider = rustls::crypto::ring::default_provider();
        match provider.install_default() {
            Ok(()) => Ok(()),
            Err(_) if rustls::crypto::CryptoProvider::get_default().is_some() => Ok(()),
            Err(_) => Err("failed to install rustls ring crypto provider".to_string()),
        }
    })
    .as_ref()
    .map(|_| ())
    .map_err(|message| anyhow::anyhow!("{message}"))
}

pub(crate) fn ensure_broker_url_supported(_: &str) -> anyhow::Result<()> {
    Ok(())
}

pub(crate) async fn build_daemon_tls_connector(
    config: &TargetConfig,
    broker_id: &str,
) -> anyhow::Result<tokio_rustls::TlsConnector> {
    let ca_pem = config
        .ca_pem
        .as_ref()
        .context("ca_pem is required for https targets")?;
    let client_cert_pem = config
        .client_cert_pem
        .as_ref()
        .context("client_cert_pem is required for https targets")?;
    let client_key_pem = config
        .client_key_pem
        .as_ref()
        .context("client_key_pem is required for https targets")?;
    let (ca_pem, client_cert_pem, client_key_pem) = tokio::try_join!(
        tokio::fs::read(ca_pem),
        tokio::fs::read(client_cert_pem),
        tokio::fs::read(client_key_pem),
    )?;

    let roots = load_roots(&ca_pem)?;
    let cert_chain = load_certs(&client_cert_pem)?;
    let key = load_key(&client_key_pem)?;
    let certificate_id = remote_exec_pki::required_principal_id(
        cert_chain
            .first()
            .context("broker certificate chain is empty")?
            .as_ref(),
        remote_exec_pki::Principal::Broker(String::new()),
        "local broker",
    )?;
    anyhow::ensure!(
        certificate_id == broker_id,
        "local broker certificate principal `{certificate_id}` does not match broker_id `{broker_id}`"
    );
    let pinned = match &config.pinned_server_cert_pem {
        Some(path) => {
            let certs = load_pinned_certs(&tokio::fs::read(path).await?)?;
            anyhow::ensure!(
                !certs.is_empty(),
                "pinned_server_cert_pem must contain at least one certificate"
            );
            Some(certs)
        }
        None => None,
    };

    let verifier = Arc::new(PinnedServerCertificateVerifier::new(
        roots,
        config.skip_server_name_verification,
        pinned.unwrap_or_default(),
        config.expected_daemon_id.clone(),
    )?);
    let tls = rustls::ClientConfig::builder()
        .dangerous()
        .with_custom_certificate_verifier(verifier)
        .with_client_auth_cert(cert_chain, key)?;
    Ok(tokio_rustls::TlsConnector::from(Arc::new(tls)))
}

#[derive(Debug)]
enum NameVerificationMode {
    Strict(Arc<WebPkiServerVerifier>),
    IgnoreName { roots: Arc<RootCertStore> },
}

struct PinnedServerCertificateVerifier {
    mode: NameVerificationMode,
    signature_algorithms: rustls::crypto::WebPkiSupportedAlgorithms,
    pinned_leaf_certs: Vec<Vec<u8>>,
    expected_daemon_id: Option<String>,
}

impl std::fmt::Debug for PinnedServerCertificateVerifier {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("PinnedServerCertificateVerifier")
            .field("mode", &self.mode)
            .field("pinned_leaf_cert_count", &self.pinned_leaf_certs.len())
            .field("expected_daemon_id", &self.expected_daemon_id)
            .finish()
    }
}

impl PinnedServerCertificateVerifier {
    fn new(
        roots: RootCertStore,
        skip_server_name_verification: bool,
        pinned_leaf_certs: Vec<Vec<u8>>,
        expected_daemon_id: Option<String>,
    ) -> anyhow::Result<Self> {
        let provider = rustls::crypto::CryptoProvider::get_default()
            .context("failed to load rustls crypto provider")?;
        let signature_algorithms = provider.signature_verification_algorithms;
        let mode = if skip_server_name_verification {
            NameVerificationMode::IgnoreName {
                roots: Arc::new(roots),
            }
        } else {
            NameVerificationMode::Strict(
                WebPkiServerVerifier::builder(Arc::new(roots))
                    .build()
                    .context("building strict server certificate verifier")?,
            )
        };

        Ok(Self {
            mode,
            signature_algorithms,
            pinned_leaf_certs,
            expected_daemon_id,
        })
    }
}

impl ServerCertVerifier for PinnedServerCertificateVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        intermediates: &[CertificateDer<'_>],
        server_name: &ServerName<'_>,
        ocsp_response: &[u8],
        now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        match &self.mode {
            NameVerificationMode::Strict(inner) => {
                inner.verify_server_cert(
                    end_entity,
                    intermediates,
                    server_name,
                    ocsp_response,
                    now,
                )?;
            }
            NameVerificationMode::IgnoreName { roots } => {
                let cert = ParsedCertificate::try_from(end_entity)?;
                rustls::client::verify_server_cert_signed_by_trust_anchor(
                    &cert,
                    roots,
                    intermediates,
                    now,
                    self.signature_algorithms.all,
                )?;
            }
        }

        if !self.pinned_leaf_certs.is_empty()
            && !self
                .pinned_leaf_certs
                .iter()
                .any(|pinned| pinned.as_slice() == end_entity.as_ref())
        {
            return Err(rustls::Error::General(
                "pinned server certificate mismatch".to_string(),
            ));
        }
        let actual = remote_exec_pki::required_principal_id(
            end_entity.as_ref(),
            remote_exec_pki::Principal::Daemon(String::new()),
            "server",
        )
        .map_err(|error| rustls::Error::General(error.to_string()))?;
        if let Some(expected_daemon_id) = &self.expected_daemon_id {
            if actual != *expected_daemon_id {
                return Err(rustls::Error::General(format!(
                    "server daemon principal `{actual}` does not match expected `{expected_daemon_id}`"
                )));
            }
        }

        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.signature_algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.signature_algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.signature_algorithms.supported_schemes()
    }
}

pub(crate) fn load_certs(pem_bytes: &[u8]) -> anyhow::Result<Vec<CertificateDer<'static>>> {
    let mut pem = std::io::Cursor::new(pem_bytes);
    Ok(rustls_pemfile::certs(&mut pem).collect::<Result<Vec<_>, _>>()?)
}

pub(crate) fn load_key(pem_bytes: &[u8]) -> anyhow::Result<PrivateKeyDer<'static>> {
    let mut pem = std::io::Cursor::new(pem_bytes);
    rustls_pemfile::private_key(&mut pem)?.context("missing private key")
}

pub(crate) fn load_roots(pem_bytes: &[u8]) -> anyhow::Result<RootCertStore> {
    let mut roots = RootCertStore::empty();
    for cert in load_certs(pem_bytes)? {
        roots.add(cert)?;
    }
    Ok(roots)
}

fn load_pinned_certs(pem_bytes: &[u8]) -> anyhow::Result<Vec<Vec<u8>>> {
    Ok(load_certs(pem_bytes)?
        .into_iter()
        .map(|cert| cert.as_ref().to_vec())
        .collect())
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use rustls::RootCertStore;
    use rustls::client::danger::ServerCertVerifier;
    use rustls::pki_types::{CertificateDer, ServerName, UnixTime};

    use super::{PinnedServerCertificateVerifier, build_daemon_tls_connector};

    #[tokio::test]
    async fn explicitly_configured_server_pin_requires_a_certificate() {
        crate::broker_tls::install_crypto_provider().unwrap();
        let temp = tempfile::tempdir().unwrap();
        let certs = remote_exec_test_support::certs::write_test_certs(temp.path());
        let empty = temp.path().join("empty.pem");
        std::fs::write(&empty, []).unwrap();
        let mut config: crate::config::TargetConfig =
            toml::from_str(r#"base_url = "https://localhost:443""#).unwrap();
        config.ca_pem = Some(certs.ca_cert);
        config.client_cert_pem = Some(certs.client_cert);
        config.client_key_pem = Some(certs.client_key);
        for (skip_name, principal) in [
            (false, None),
            (true, None),
            (false, Some("00000000-0000-4000-8000-0000000000a1")),
            (true, Some("00000000-0000-4000-8000-0000000000a1")),
        ] {
            config.skip_server_name_verification = skip_name;
            config.expected_daemon_id = principal.map(str::to_owned);
            config.pinned_server_cert_pem = Some(empty.clone());
            let Err(error) = build_daemon_tls_connector(
                &config,
                remote_exec_test_support::certs::TEST_BROKER_ID,
            )
            .await
            else {
                panic!("connector accepted an empty pin with {skip_name:?}, {principal:?}");
            };
            assert!(
                error
                    .to_string()
                    .contains("pinned_server_cert_pem must contain at least one certificate")
            );
            config.pinned_server_cert_pem = None;
            assert!(
                build_daemon_tls_connector(
                    &config,
                    remote_exec_test_support::certs::TEST_BROKER_ID
                )
                .await
                .is_ok()
            );
        }
    }

    #[tokio::test]
    async fn tls12_server_pin_rejects_a_different_trusted_leaf() {
        use super::{load_certs, load_key, load_roots};
        use rustls::server::WebPkiClientVerifier;

        crate::broker_tls::install_crypto_provider().unwrap();
        let temp = tempfile::tempdir().unwrap();
        let certs = remote_exec_test_support::certs::write_test_certs(temp.path());
        let ca_pem = std::fs::read_to_string(&certs.ca_cert).unwrap();
        let ca_key = std::fs::read_to_string(
            certs
                .ca_cert
                .with_file_name(remote_exec_pki::CA_KEY_FILENAME),
        )
        .unwrap();
        let ca = remote_exec_pki::load_ca_from_pem(&ca_pem, &ca_key).unwrap();
        let alternate = ca
            .issue_daemon_cert(&remote_exec_pki::DaemonCertSpec::localhost(
                "builder-a",
                "00000000-0000-4000-8000-0000000000b1",
            ))
            .unwrap();
        let other_pin = temp.path().join("other.pem");
        std::fs::write(&other_pin, alternate.cert_pem).unwrap();

        let roots = load_roots(ca_pem.as_bytes()).unwrap();
        let verifier = WebPkiClientVerifier::builder(Arc::new(roots))
            .build()
            .unwrap();
        let server =
            rustls::ServerConfig::builder_with_protocol_versions(&[&rustls::version::TLS12])
                .with_client_cert_verifier(verifier)
                .with_single_cert(
                    load_certs(&std::fs::read(&certs.daemon_cert).unwrap()).unwrap(),
                    load_key(&std::fs::read(&certs.daemon_key).unwrap()).unwrap(),
                )
                .unwrap();
        let acceptor = tokio_rustls::TlsAcceptor::from(Arc::new(server));
        let mut config: crate::config::TargetConfig =
            toml::from_str(r#"base_url = "https://localhost:443""#).unwrap();
        config.ca_pem = Some(certs.ca_cert);
        config.client_cert_pem = Some(certs.client_cert);
        config.client_key_pem = Some(certs.client_key);
        for (pin, matches) in [(other_pin, false), (certs.daemon_cert, true)] {
            config.pinned_server_cert_pem = Some(pin);
            let connector = build_daemon_tls_connector(
                &config,
                remote_exec_test_support::certs::TEST_BROKER_ID,
            )
            .await
            .unwrap();
            let (left, right) = tokio::io::duplex(32 * 1024);
            let (client, server) = tokio::time::timeout(std::time::Duration::from_secs(3), async {
                tokio::join!(
                    connector.connect(ServerName::try_from("localhost").unwrap(), left),
                    acceptor.accept(right)
                )
            })
            .await
            .unwrap();
            if matches {
                let client = client.unwrap();
                assert_eq!(
                    client.get_ref().1.protocol_version(),
                    Some(rustls::ProtocolVersion::TLSv1_2)
                );
                assert!(server.unwrap().get_ref().1.peer_certificates().is_some());
            } else {
                let error = client.unwrap_err();
                assert!(
                    error
                        .to_string()
                        .contains("pinned server certificate mismatch"),
                    "{error}"
                );
                assert!(server.is_err());
            }
        }
    }

    #[tokio::test]
    async fn connector_rejects_missing_malformed_and_mismatched_client_keys() {
        crate::broker_tls::install_crypto_provider().unwrap();
        let temp = tempfile::tempdir().unwrap();
        let certs = remote_exec_test_support::certs::write_test_certs(temp.path());
        let malformed = temp.path().join("bad-key.pem");
        std::fs::write(
            &malformed,
            b"-----BEGIN PRIVATE KEY-----\n!\n-----END PRIVATE KEY-----\n",
        )
        .unwrap();
        let missing = temp.path().join("missing-key.pem");
        let mut config: crate::config::TargetConfig =
            toml::from_str(r#"base_url = "https://localhost:443""#).unwrap();
        config.ca_pem = Some(certs.ca_cert);
        config.client_cert_pem = Some(certs.client_cert.clone());
        config.client_key_pem = Some(certs.client_key);
        assert!(
            build_daemon_tls_connector(&config, remote_exec_test_support::certs::TEST_BROKER_ID)
                .await
                .is_ok()
        );

        for key in [&missing, &malformed, &certs.client_cert, &certs.daemon_key] {
            config.client_key_pem = Some(key.clone());
            let Err(error) = build_daemon_tls_connector(
                &config,
                remote_exec_test_support::certs::TEST_BROKER_ID,
            )
            .await
            else {
                panic!("loaded unusable client key {}", key.display());
            };
            if key == &missing || key == &malformed {
                let expected = if key == &missing {
                    std::io::ErrorKind::NotFound
                } else {
                    std::io::ErrorKind::InvalidData
                };
                assert_eq!(
                    error.downcast_ref::<std::io::Error>().unwrap().kind(),
                    expected
                );
            } else if key == &certs.client_cert {
                assert!(
                    format!("{error:#}").contains("missing private key"),
                    "{error:#}"
                );
            } else {
                assert!(
                    matches!(
                        error.downcast_ref::<rustls::Error>(),
                        Some(rustls::Error::InconsistentKeys(
                            rustls::InconsistentKeys::KeyMismatch
                        ))
                    ),
                    "{error:#}"
                );
            }
        }
    }

    fn daemon_certificate(daemon_id: &str) -> (CertificateDer<'static>, RootCertStore) {
        crate::broker_tls::install_crypto_provider().unwrap();
        let ca = remote_exec_pki::generate_ca("test-ca").unwrap();
        let spec = remote_exec_pki::DaemonCertSpec::localhost("builder-a", daemon_id);
        let pair = ca.issue_daemon_cert(&spec).unwrap();
        let mut reader = std::io::Cursor::new(pair.cert_pem.as_bytes());
        let cert = rustls_pemfile::certs(&mut reader).next().unwrap().unwrap();
        let mut roots = RootCertStore::empty();
        let mut ca_reader = std::io::Cursor::new(ca.cert_pem().as_bytes());
        for root in rustls_pemfile::certs(&mut ca_reader) {
            roots.add(root.unwrap()).unwrap();
        }
        (cert, roots)
    }

    #[test]
    fn expected_daemon_principal_matches_the_certificate_uri_san() {
        let (cert, roots) = daemon_certificate("00000000-0000-4000-8000-0000000000a1");
        let verifier = PinnedServerCertificateVerifier::new(
            roots,
            true,
            Vec::new(),
            Some("00000000-0000-4000-8000-0000000000a1".to_string()),
        )
        .unwrap();
        verifier
            .verify_server_cert(
                &cert,
                &[],
                &ServerName::try_from("localhost").unwrap(),
                &[],
                UnixTime::now(),
            )
            .expect("matching daemon principal should verify");
    }

    #[test]
    fn mismatched_daemon_principal_is_rejected() {
        let (cert, roots) = daemon_certificate("00000000-0000-4000-8000-0000000000a1");
        let verifier = PinnedServerCertificateVerifier::new(
            roots,
            true,
            Vec::new(),
            Some("00000000-0000-4000-8000-0000000000b2".to_string()),
        )
        .unwrap();
        let error = verifier
            .verify_server_cert(
                &cert,
                &[],
                &ServerName::try_from("localhost").unwrap(),
                &[],
                UnixTime::now(),
            )
            .unwrap_err();
        assert!(error.to_string().contains("does not match expected"));
        let _ = Arc::new(verifier);
    }

    #[test]
    fn ca_trust_still_requires_a_daemon_principal_without_an_expected_id() {
        crate::broker_tls::install_crypto_provider().unwrap();
        let ca = remote_exec_pki::generate_ca("test-ca").unwrap();
        for broker_id in [None, Some("00000000-0000-4000-8000-0000000000a1")] {
            let leaf = ca
                .issue_broker_cert_with_principal("localhost", broker_id)
                .unwrap();
            let cert = super::load_certs(leaf.cert_pem.as_bytes())
                .unwrap()
                .remove(0);
            let verifier = PinnedServerCertificateVerifier::new(
                super::load_roots(ca.cert_pem().as_bytes()).unwrap(),
                true,
                Vec::new(),
                None,
            )
            .unwrap();
            let error = verifier
                .verify_server_cert(
                    &cert,
                    &[],
                    &ServerName::try_from("localhost").unwrap(),
                    &[],
                    UnixTime::now(),
                )
                .unwrap_err();
            assert!(error.to_string().contains("principal"), "{error}");
        }
    }

    #[test]
    fn ca_trust_accepts_identity_only_daemon_certificates() {
        crate::broker_tls::install_crypto_provider().unwrap();
        let ca = remote_exec_pki::generate_ca("test-ca").unwrap();
        let leaf = ca
            .issue_daemon_cert(&remote_exec_pki::DaemonCertSpec {
                target: "display-name".into(),
                daemon_id: "00000000-0000-4000-8000-0000000000a1".into(),
                sans: Vec::new(),
            })
            .unwrap();
        let cert = super::load_certs(leaf.cert_pem.as_bytes())
            .unwrap()
            .remove(0);
        for (skip_name, accepted) in [(true, true), (false, false)] {
            let verifier = PinnedServerCertificateVerifier::new(
                super::load_roots(ca.cert_pem().as_bytes()).unwrap(),
                skip_name,
                Vec::new(),
                None,
            )
            .unwrap();
            assert_eq!(
                verifier
                    .verify_server_cert(
                        &cert,
                        &[],
                        &ServerName::try_from("endpoint.example").unwrap(),
                        &[],
                        UnixTime::now(),
                    )
                    .is_ok(),
                accepted
            );
        }
    }

    #[tokio::test]
    async fn broker_certificate_must_match_the_local_uuid() {
        crate::broker_tls::install_crypto_provider().unwrap();
        let temp = tempfile::tempdir().unwrap();
        let certs = remote_exec_test_support::certs::write_test_certs(temp.path());
        let mut config: crate::config::TargetConfig =
            toml::from_str(r#"base_url = "https://localhost:443""#).unwrap();
        config.ca_pem = Some(certs.ca_cert);
        config.client_cert_pem = Some(certs.client_cert);
        config.client_key_pem = Some(certs.client_key);
        let error = build_daemon_tls_connector(&config, "00000000-0000-4000-8000-0000000000a2")
            .await
            .err()
            .unwrap();
        assert!(
            error.to_string().contains("does not match broker_id"),
            "{error}"
        );
    }
}
