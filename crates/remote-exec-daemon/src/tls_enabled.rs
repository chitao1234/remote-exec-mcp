use std::future::Future;
use std::sync::Arc;
use std::sync::OnceLock;

use anyhow::Context;
use rustls::client::danger::HandshakeSignatureValid;
use rustls::pki_types::{CertificateDer, PrivateKeyDer, UnixTime};
use rustls::server::danger::{ClientCertVerified, ClientCertVerifier};
use rustls::server::{ParsedCertificate, WebPkiClientVerifier};
use rustls::{
    DigitallySignedStruct, DistinguishedName, RootCertStore, ServerConfig, SignatureScheme,
};
use tokio_rustls::TlsAcceptor;

use crate::config::{DaemonConfig, DaemonConnectionMode, DaemonTransport};
use crate::mux_serve::{
    AcceptStream, AcceptedConnection, AcceptedStream, MuxAcceptHandler, serve_mux_connections,
};

pub(crate) const TLS_CONFIG_REQUIRED_MESSAGE: &str =
    "tls config is required when transport = \"tls\"";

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

pub(crate) fn validate_config(config: &DaemonConfig) -> anyhow::Result<()> {
    if matches!(config.connection_mode, DaemonConnectionMode::Listen)
        && matches!(config.transport, DaemonTransport::Tls)
    {
        anyhow::ensure!(config.tls.is_some(), TLS_CONFIG_REQUIRED_MESSAGE);
    }

    Ok(())
}

pub(crate) async fn serve_tls_with_shutdown_on_listener<F>(
    daemon_config: Arc<DaemonConfig>,
    listener: tokio::net::TcpListener,
    shutdown: F,
    mux_handler: MuxAcceptHandler,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    let local_addr = listener.local_addr()?;
    tracing::info!(listen = %local_addr, "daemon tls listener bound");
    let tls = TlsAcceptor::from(Arc::new(server_config(daemon_config.as_ref()).await?));
    let require_principal = daemon_config.allowed_brokers.is_some();
    let accept_stream: AcceptStream = Arc::new(move |stream| {
        let tls = tls.clone();
        Box::pin(async move {
            match tls.accept(stream).await {
                Ok(stream) => {
                    let authenticated_broker_id = if require_principal {
                        let certificate = stream
                            .get_ref()
                            .1
                            .peer_certificates()
                            .and_then(|certificates| certificates.first())
                            .ok_or_else(|| {
                                anyhow::anyhow!("TLS client did not present a certificate")
                            })?;
                        Some(remote_exec_pki::required_principal_id(
                            certificate.as_ref(),
                            remote_exec_pki::Principal::Broker(String::new()),
                            "client",
                        )?)
                    } else {
                        None
                    };
                    Ok(Some(AcceptedConnection {
                        stream: Box::new(stream) as AcceptedStream,
                        authenticated_broker_id,
                        shutdown: tokio_util::sync::CancellationToken::new(),
                        handshake_deadline: tokio::time::Instant::now(),
                    }))
                }
                Err(err) => {
                    tracing::warn!(?err, "tls accept failed");
                    Ok(None)
                }
            }
        })
    });
    serve_mux_connections(
        listener,
        shutdown,
        accept_stream,
        "tls",
        mux_handler,
        daemon_config.max_connections,
    )
    .await
}

async fn server_config(daemon_config: &DaemonConfig) -> anyhow::Result<ServerConfig> {
    let tls = daemon_config
        .tls
        .as_ref()
        .context(TLS_CONFIG_REQUIRED_MESSAGE)?;
    let (cert_pem, key_pem, ca_pem) = tokio::try_join!(
        tokio::fs::read(&tls.cert_pem),
        tokio::fs::read(&tls.key_pem),
        tokio::fs::read(&tls.ca_pem),
    )?;
    let certs = load_certs(&cert_pem)?;
    let key = load_key(&key_pem)?;
    let client_roots = Arc::new(load_roots(&ca_pem)?);
    let inner = WebPkiClientVerifier::builder(client_roots).build()?;
    let verifier = if let Some(pinned_client_cert_pem) = &tls.pinned_client_cert_pem {
        let pinned_client_cert_pem = tokio::fs::read(pinned_client_cert_pem).await?;
        Arc::new(PinnedClientCertificateVerifier::new(
            inner,
            load_pinned_certs(&pinned_client_cert_pem)?,
        )?) as Arc<dyn ClientCertVerifier>
    } else {
        inner
    };
    let verifier = Arc::new(PrincipalClientCertificateVerifier::new(
        verifier,
        daemon_config.allowed_brokers.clone(),
    )) as Arc<dyn ClientCertVerifier>;

    Ok(ServerConfig::builder()
        .with_client_cert_verifier(verifier)
        .with_single_cert(certs, key)?)
}

#[derive(Debug)]
struct PrincipalClientCertificateVerifier {
    inner: Arc<dyn ClientCertVerifier>,
    allowed_brokers: Option<Vec<String>>,
}

impl PrincipalClientCertificateVerifier {
    fn new(inner: Arc<dyn ClientCertVerifier>, allowed_brokers: Option<Vec<String>>) -> Self {
        Self {
            inner,
            allowed_brokers,
        }
    }
}

impl ClientCertVerifier for PrincipalClientCertificateVerifier {
    fn offer_client_auth(&self) -> bool {
        self.inner.offer_client_auth()
    }

    fn client_auth_mandatory(&self) -> bool {
        self.inner.client_auth_mandatory()
    }

    fn root_hint_subjects(&self) -> &[DistinguishedName] {
        self.inner.root_hint_subjects()
    }

    fn verify_client_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        intermediates: &[CertificateDer<'_>],
        now: UnixTime,
    ) -> Result<ClientCertVerified, rustls::Error> {
        self.inner
            .verify_client_cert(end_entity, intermediates, now)?;
        let Some(allowed_brokers) = &self.allowed_brokers else {
            return Ok(ClientCertVerified::assertion());
        };
        let broker_id = remote_exec_pki::required_principal_id(
            end_entity.as_ref(),
            remote_exec_pki::Principal::Broker(String::new()),
            "client",
        )
        .map_err(|error| rustls::Error::General(error.to_string()))?;
        if !allowed_brokers.iter().any(|allowed| allowed == &broker_id) {
            return Err(rustls::Error::General(
                "client certificate broker principal is not allowlisted".to_string(),
            ));
        }
        if remote_exec_pki::certificate_principals(end_entity.as_ref())
            .map_err(|error| rustls::Error::General(error.to_string()))?
            .iter()
            .filter(|principal| matches!(principal, remote_exec_pki::Principal::Broker(_)))
            .count()
            != 1
        {
            return Err(rustls::Error::General(
                "client certificate must carry exactly one broker principal".to_string(),
            ));
        }
        Ok(ClientCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        self.inner.verify_tls12_signature(message, cert, dss)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        self.inner.verify_tls13_signature(message, cert, dss)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.inner.supported_verify_schemes()
    }
}

#[derive(Debug)]
struct PinnedClientCertificateVerifier {
    inner: Arc<dyn ClientCertVerifier>,
    pinned_leaf_certs: Vec<Vec<u8>>,
}

impl PinnedClientCertificateVerifier {
    fn new(
        inner: Arc<dyn ClientCertVerifier>,
        pinned_leaf_certs: Vec<Vec<u8>>,
    ) -> anyhow::Result<Self> {
        anyhow::ensure!(
            !pinned_leaf_certs.is_empty(),
            "pinned_client_cert_pem must contain at least one certificate"
        );

        Ok(Self {
            inner,
            pinned_leaf_certs,
        })
    }
}

impl ClientCertVerifier for PinnedClientCertificateVerifier {
    fn offer_client_auth(&self) -> bool {
        self.inner.offer_client_auth()
    }

    fn client_auth_mandatory(&self) -> bool {
        self.inner.client_auth_mandatory()
    }

    fn root_hint_subjects(&self) -> &[DistinguishedName] {
        self.inner.root_hint_subjects()
    }

    fn verify_client_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        intermediates: &[CertificateDer<'_>],
        now: UnixTime,
    ) -> Result<ClientCertVerified, rustls::Error> {
        let _ = ParsedCertificate::try_from(end_entity)?;
        self.inner
            .verify_client_cert(end_entity, intermediates, now)?;

        if !self
            .pinned_leaf_certs
            .iter()
            .any(|pinned| pinned.as_slice() == end_entity.as_ref())
        {
            return Err(rustls::Error::General(
                "pinned client certificate mismatch".to_string(),
            ));
        }

        Ok(ClientCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        self.inner.verify_tls12_signature(message, cert, dss)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        self.inner.verify_tls13_signature(message, cert, dss)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.inner.supported_verify_schemes()
    }
}

fn load_certs(pem_bytes: &[u8]) -> anyhow::Result<Vec<CertificateDer<'static>>> {
    let mut pem = std::io::Cursor::new(pem_bytes);
    Ok(rustls_pemfile::certs(&mut pem).collect::<Result<Vec<_>, _>>()?)
}

fn load_key(pem_bytes: &[u8]) -> anyhow::Result<PrivateKeyDer<'static>> {
    let mut pem = std::io::Cursor::new(pem_bytes);
    rustls_pemfile::private_key(&mut pem)?.context("missing private key")
}

fn load_roots(pem_bytes: &[u8]) -> anyhow::Result<RootCertStore> {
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

    use rustls::DigitallySignedStruct;
    use rustls::pki_types::{CertificateDer, UnixTime};
    use rustls::server::danger::{ClientCertVerified, ClientCertVerifier};
    use rustls::{DistinguishedName, SignatureScheme};

    use super::PrincipalClientCertificateVerifier;

    #[derive(Debug)]
    struct AcceptAny;

    impl ClientCertVerifier for AcceptAny {
        fn offer_client_auth(&self) -> bool {
            true
        }

        fn client_auth_mandatory(&self) -> bool {
            true
        }

        fn root_hint_subjects(&self) -> &[DistinguishedName] {
            &[]
        }

        fn verify_client_cert(
            &self,
            _: &CertificateDer<'_>,
            _: &[CertificateDer<'_>],
            _: UnixTime,
        ) -> Result<ClientCertVerified, rustls::Error> {
            Ok(ClientCertVerified::assertion())
        }

        fn verify_tls12_signature(
            &self,
            _: &[u8],
            _: &CertificateDer<'_>,
            _: &DigitallySignedStruct,
        ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
            Ok(rustls::client::danger::HandshakeSignatureValid::assertion())
        }

        fn verify_tls13_signature(
            &self,
            _: &[u8],
            _: &CertificateDer<'_>,
            _: &DigitallySignedStruct,
        ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
            Ok(rustls::client::danger::HandshakeSignatureValid::assertion())
        }

        fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
            Vec::new()
        }
    }

    fn broker_certificate(broker_id: &str) -> CertificateDer<'static> {
        crate::tls::install_crypto_provider().unwrap();
        let ca = remote_exec_pki::generate_ca("test-ca").unwrap();
        let pair = ca
            .issue_broker_cert_with_principal("broker", Some(broker_id))
            .unwrap();
        let mut reader = std::io::Cursor::new(pair.cert_pem.as_bytes());
        rustls_pemfile::certs(&mut reader).next().unwrap().unwrap()
    }

    #[test]
    fn allowlisted_broker_principal_is_accepted() {
        let verifier = PrincipalClientCertificateVerifier::new(
            Arc::new(AcceptAny),
            Some(vec!["00000000-0000-4000-8000-0000000000a1".to_string()]),
        );
        verifier
            .verify_client_cert(
                &broker_certificate("00000000-0000-4000-8000-0000000000a1"),
                &[],
                UnixTime::now(),
            )
            .expect("allowlisted broker should verify");
    }

    #[test]
    fn unlisted_broker_principal_is_rejected() {
        let verifier = PrincipalClientCertificateVerifier::new(
            Arc::new(AcceptAny),
            Some(vec!["00000000-0000-4000-8000-0000000000a1".to_string()]),
        );
        let error = verifier
            .verify_client_cert(
                &broker_certificate("00000000-0000-4000-8000-0000000000b2"),
                &[],
                UnixTime::now(),
            )
            .unwrap_err();
        assert!(error.to_string().contains("not allowlisted"));
    }

    #[tokio::test]
    async fn tls12_checks_client_pin_and_rejects_multiple_broker_principals() {
        use rustls::pki_types::ServerName;
        use std::time::Duration;

        crate::tls::install_crypto_provider().unwrap();
        let temp = tempfile::tempdir().unwrap();
        let broker_id = "00000000-0000-4000-8000-0000000000a1";
        let certs = remote_exec_test_support::certs::write_test_certs_for_spec(
            temp.path(),
            &remote_exec_pki::DevInitSpec {
                broker_id: Some(broker_id.into()),
                ca_common_name: "test-ca".into(),
                broker_common_name: "test-broker".into(),
                daemon_specs: vec![remote_exec_pki::DaemonCertSpec::localhost(
                    "builder-a",
                    "00000000-0000-4000-8000-0000000000b1",
                )],
            },
        );
        let valid = std::fs::read(&certs.client_cert).unwrap();
        remote_exec_test_support::certs::replace_broker_uri_sans(
            &certs,
            &[
                "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a1",
                "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a2",
            ],
        );
        let ambiguous = std::fs::read(&certs.client_cert).unwrap();
        let pin = temp.path().join("pinned-clients.pem");
        std::fs::write(&pin, [&valid[..], &ambiguous[..]].concat()).unwrap();
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "builder-a", "default_workdir": temp.path(),
            "transport": "tls", "allowed_brokers": [broker_id],
            "tls": {
                "cert_pem": certs.daemon_cert, "key_pem": certs.daemon_key,
                "ca_pem": certs.ca_cert, "pinned_client_cert_pem": pin,
            }
        }))
        .unwrap();
        let acceptor =
            tokio_rustls::TlsAcceptor::from(Arc::new(super::server_config(&config).await.unwrap()));
        let roots = super::load_roots(&std::fs::read(&certs.ca_cert).unwrap()).unwrap();
        let key = std::fs::read(&certs.client_key).unwrap();
        for (certificate, expected) in [(ambiguous, false), (valid, true)] {
            let config =
                rustls::ClientConfig::builder_with_protocol_versions(&[&rustls::version::TLS12])
                    .with_root_certificates(roots.clone())
                    .with_client_auth_cert(
                        super::load_certs(&certificate).unwrap(),
                        super::load_key(&key).unwrap(),
                    )
                    .unwrap();
            let connector = tokio_rustls::TlsConnector::from(Arc::new(config));
            let (left, right) = tokio::io::duplex(32 * 1024);
            let (client, server) = tokio::time::timeout(Duration::from_secs(3), async {
                tokio::join!(
                    connector.connect(ServerName::try_from("localhost").unwrap(), left),
                    acceptor.accept(right)
                )
            })
            .await
            .unwrap();
            if expected {
                let server = server.unwrap();
                assert_eq!(
                    server.get_ref().1.protocol_version(),
                    Some(rustls::ProtocolVersion::TLSv1_2)
                );
                assert!(client.is_ok());
            } else {
                let error = server.unwrap_err();
                assert!(
                    error.to_string().contains("multiple principal URI SANs"),
                    "{error}"
                );
                assert!(client.is_err());
            }
        }
    }
}
