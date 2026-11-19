use std::future::Future;
use std::sync::Arc;
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, ReverseRegistration, ReverseRegistrationAck,
};
use remote_exec_util::reconnect_log::ReconnectLog;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio_util::sync::CancellationToken;

use crate::AppState;
use crate::config::{DaemonConfig, DaemonTransport, ReverseConnectionConfig};

trait ReverseIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> ReverseIo for T where T: AsyncRead + AsyncWrite + Unpin + Send {}
type BoxIo = Box<dyn ReverseIo>;

pub(crate) async fn serve<F>(
    state: AppState,
    daemon_config: Arc<DaemonConfig>,
    shutdown: F,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    let reverse = daemon_config
        .reverse
        .as_ref()
        .context("reverse configuration is missing")?
        .clone();
    let state = Arc::new(state);
    let cancel = CancellationToken::new();
    let mux_registry = Arc::new(crate::mux::MuxRegistry::new(
        daemon_config.ownership_limits(),
        daemon_config.allowed_brokers.clone(),
        daemon_config.expected_broker_id.clone(),
        daemon_config.liveness,
        std::time::Duration::from_secs(daemon_config.broker_disconnect_ttl_seconds),
    ));
    let worker = spawn_mux_worker(
        state.clone(),
        daemon_config.clone(),
        reverse,
        mux_registry,
        cancel.clone(),
    );

    shutdown.await;
    cancel.cancel();
    let result = worker.await.context("joining reverse connection owner");
    state.join_background_tasks().await;
    result
}

fn spawn_mux_worker(
    state: Arc<AppState>,
    daemon_config: Arc<DaemonConfig>,
    reverse: ReverseConnectionConfig,
    registry: Arc<crate::mux::MuxRegistry>,
    cancel: CancellationToken,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let mut backoff = Duration::from_millis(reverse.reconnect_min_ms);
        let mut diagnostics = ReconnectLog::new(reverse.alternative_addresses.len() + 1);
        loop {
            if cancel.is_cancelled() {
                break;
            }
            let result = run_mux_lane(
                state.clone(),
                daemon_config.clone(),
                &reverse,
                registry.clone(),
                &cancel,
                &mut diagnostics,
            )
            .await;
            if cancel.is_cancelled() {
                break;
            }
            if let Err(error) = result {
                tracing::debug!(target = %daemon_config.target, %error, "reverse mux connection ended");
                tokio::select! {
                    _ = cancel.cancelled() => break,
                    _ = tokio::time::sleep(backoff) => {}
                }
                backoff = backoff
                    .saturating_mul(2)
                    .min(Duration::from_millis(reverse.reconnect_max_ms));
            } else {
                backoff = Duration::from_millis(reverse.reconnect_min_ms);
            }
        }
    })
}

async fn run_mux_lane(
    state: Arc<AppState>,
    daemon_config: Arc<DaemonConfig>,
    reverse: &ReverseConnectionConfig,
    registry: Arc<crate::mux::MuxRegistry>,
    cancel: &CancellationToken,
    diagnostics: &mut ReconnectLog,
) -> anyhow::Result<()> {
    let mut last_error = None;
    for (index, address) in std::iter::once(reverse.broker_addr.as_str())
        .chain(reverse.alternative_addresses.iter().map(String::as_str))
        .enumerate()
    {
        let deadline = tokio::time::Instant::now()
            + Duration::from_millis(
                reverse
                    .connect_timeout_ms
                    .saturating_add(reverse.registration_timeout_ms),
            );
        let candidate = async {
            let (mut io, authenticated_broker_id) = connect_reverse_candidate(
                address,
                reverse,
                daemon_config.expected_broker_id.as_deref(),
                daemon_config.allowed_brokers.as_deref(),
            )
            .await?;
            register_lane(&mut io, &daemon_config, state.daemon_instance_id(), reverse).await?;
            Ok::<_, anyhow::Error>((io, authenticated_broker_id))
        };
        let result = tokio::select! {
            _ = cancel.cancelled() => return Ok(()),
            result = tokio::time::timeout_at(deadline, candidate) => match result {
                Ok(result) => result,
                Err(error) => Err(anyhow::Error::new(error).context("reverse candidate admission timed out")),
            },
        };
        match result {
            Ok((io, authenticated_broker_id)) => {
                tracing::debug!(target = %daemon_config.target, "reverse mux lane registered");
                let result = crate::mux::serve_stream(
                    Box::new(io),
                    state.clone(),
                    registry.clone(),
                    cancel.clone(),
                    daemon_config.daemon_id.clone(),
                    daemon_config.request_timeout(),
                    authenticated_broker_id,
                    Some(deadline),
                    || {
                        let report = diagnostics.connected(index);
                        if report.recovered || report.changed_address {
                            tracing::info!(target = %daemon_config.target, candidate = address, candidate_index = index,
                                recovered = report.recovered,
                                unavailable_for_secs = report.unavailable_for.as_secs(),
                                suppressed_attempts = report.suppressed_attempts,
                                "reverse broker connection ready");
                        } else {
                            tracing::debug!(target = %daemon_config.target, candidate = address, candidate_index = index,
                                "reverse broker connection ready");
                        }
                    },
                )
                .await;
                if cancel.is_cancelled() {
                    return Ok(());
                }
                let Err(error) = result else {
                    return Ok(());
                };
                log_candidate_failure(
                    diagnostics,
                    &daemon_config.target,
                    index,
                    address,
                    &error,
                    true,
                );
                last_error = Some(error);
            }
            Err(error) => {
                log_candidate_failure(
                    diagnostics,
                    &daemon_config.target,
                    index,
                    address,
                    &error,
                    is_peer_rejection(&error),
                );
                last_error = Some(error);
            }
        }
    }
    Err(last_error.unwrap_or_else(|| anyhow::anyhow!("no reverse broker addresses configured")))
}

fn log_candidate_failure(
    diagnostics: &mut ReconnectLog,
    target: &str,
    index: usize,
    address: &str,
    error: &anyhow::Error,
    rejected: bool,
) {
    let reason = format!("{error:#}");
    let report = diagnostics.failed(index, reason, rejected);
    if report.visible && rejected {
        tracing::error!(target, candidate = address, candidate_index = index,
            error = %format_args!("{error:#}"), suppressed_attempts = report.suppressed_attempts,
            "reverse broker candidate rejected; retry remains enabled");
    } else if report.visible {
        tracing::warn!(target, candidate = address, candidate_index = index,
            error = %format_args!("{error:#}"), suppressed_attempts = report.suppressed_attempts,
            "reverse broker candidate failed; retry remains enabled");
    } else {
        tracing::debug!(target, candidate = address, candidate_index = index,
            error = %format_args!("{error:#}"), "reverse broker candidate retry failed");
    }
}

async fn connect_reverse_candidate(
    address: &str,
    reverse: &ReverseConnectionConfig,
    expected_broker_id: Option<&str>,
    allowed_brokers: Option<&[String]>,
) -> anyhow::Result<(BoxIo, Option<String>)> {
    let connect_timeout = Duration::from_millis(reverse.connect_timeout_ms);
    let stream = tokio::time::timeout(connect_timeout, TcpStream::connect(address))
        .await
        .with_context(|| format!("connecting to reverse broker `{address}` timed out"))??;
    stream.set_nodelay(true)?;
    let transport = tokio::time::timeout(
        connect_timeout,
        connect_transport(stream, reverse, expected_broker_id, allowed_brokers),
    )
    .await
    .with_context(|| format!("reverse broker TLS handshake for `{address}` timed out"))??;
    Ok(transport)
}

fn is_peer_rejection(error: &anyhow::Error) -> bool {
    error.chain().any(|cause| {
        cause
            .downcast_ref::<std::io::Error>()
            .is_some_and(|io_error| io_error.kind() == std::io::ErrorKind::InvalidData)
    })
}

async fn register_lane(
    io: &mut BoxIo,
    daemon_config: &DaemonConfig,
    daemon_instance_id: &str,
    reverse: &ReverseConnectionConfig,
) -> anyhow::Result<()> {
    let registration =
        ReverseRegistration::new(daemon_config.target.clone(), daemon_instance_id.to_string());
    let payload = value::encode(&registration, 0)?;
    anyhow::ensure!(
        payload.len() <= MAX_REVERSE_REGISTRATION_BYTES,
        "reverse registration exceeds size limit"
    );
    let mut magic = [0u8; PREFACE_LEN];
    tokio::time::timeout(
        Duration::from_millis(reverse.registration_timeout_ms),
        async {
            io.write_all(&protocol_preface()).await?;
            io.write_u32(payload.len() as u32).await?;
            io.write_all(&payload).await?;
            io.flush().await?;
            io.read_exact(&mut magic).await?;
            prefaced_body(&magic).map_err(|error| {
                rejected_registration(format!("invalid reverse acknowledgement preface: {error}"))
            })?;
            let length = io.read_u32().await? as usize;
            if length > MAX_REVERSE_REGISTRATION_BYTES {
                return Err(rejected_registration(
                    "reverse acknowledgement exceeds size limit",
                ));
            }
            let mut payload = vec![0u8; length];
            io.read_exact(&mut payload).await?;
            let ack: ReverseRegistrationAck = value::decode(&payload, 0)
                .map_err(|error| rejected_registration(error.to_string()))?;
            if !ack.accepted {
                return Err(rejected_registration(format!(
                    "broker rejected reverse lane: {}",
                    ack.message
                )));
            }
            Ok::<_, anyhow::Error>(())
        },
    )
    .await
    .context("reverse registration timed out")??;
    Ok(())
}

fn rejected_registration(message: impl Into<String>) -> anyhow::Error {
    std::io::Error::new(std::io::ErrorKind::InvalidData, message.into()).into()
}

async fn connect_transport(
    stream: TcpStream,
    reverse: &ReverseConnectionConfig,
    expected_broker_id: Option<&str>,
    allowed_brokers: Option<&[String]>,
) -> anyhow::Result<(BoxIo, Option<String>)> {
    match reverse.transport {
        DaemonTransport::Http => Ok((Box::new(stream), None)),
        DaemonTransport::Tls => {
            connect_tls(stream, reverse, expected_broker_id, allowed_brokers).await
        }
    }
}

#[cfg(feature = "tls")]
async fn connect_tls(
    stream: TcpStream,
    reverse: &ReverseConnectionConfig,
    expected_broker_id: Option<&str>,
    allowed_brokers: Option<&[String]>,
) -> anyhow::Result<(BoxIo, Option<String>)> {
    use rustls::RootCertStore;
    use rustls::pki_types::ServerName;

    let tls = reverse
        .tls
        .as_ref()
        .context("reverse TLS config is missing")?;
    let (cert_pem, key_pem, ca_pem) = tokio::try_join!(
        tokio::fs::read(&tls.cert_pem),
        tokio::fs::read(&tls.key_pem),
        tokio::fs::read(&tls.ca_pem),
    )?;
    let mut cert_reader = cert_pem.as_slice();
    let certs = rustls_pemfile::certs(&mut cert_reader).collect::<Result<Vec<_>, _>>()?;
    let mut key_reader = key_pem.as_slice();
    let key = rustls_pemfile::private_key(&mut key_reader)?.context("missing reverse TLS key")?;
    let mut roots = RootCertStore::empty();
    let mut ca_reader = ca_pem.as_slice();
    for cert in rustls_pemfile::certs(&mut ca_reader) {
        roots.add(cert?)?;
    }
    let require_principal =
        expected_broker_id.is_some() || allowed_brokers.is_some_and(|allowed| !allowed.is_empty());
    let builder = if require_principal {
        let verifier = ExpectedBrokerPrincipalVerifier::new(
            roots,
            expected_broker_id.map(str::to_string),
            allowed_brokers.unwrap_or(&[]).to_vec(),
        )?;
        rustls::ClientConfig::builder()
            .dangerous()
            .with_custom_certificate_verifier(Arc::new(verifier))
            .with_client_auth_cert(certs, key)?
    } else {
        rustls::ClientConfig::builder()
            .with_root_certificates(roots)
            .with_client_auth_cert(certs, key)?
    };
    let server_name = ServerName::try_from(tls.server_name.clone())?;
    let connector = tokio_rustls::TlsConnector::from(Arc::new(builder));
    let stream = connector.connect(server_name, stream).await?;
    let authenticated_broker_id = if require_principal {
        let certificate = stream
            .get_ref()
            .1
            .peer_certificates()
            .and_then(|certificates| certificates.first())
            .ok_or_else(|| anyhow::anyhow!("reverse TLS server did not present a certificate"))?;
        Some(remote_exec_pki::required_principal_id(
            certificate.as_ref(),
            remote_exec_pki::Principal::Broker(String::new()),
            "reverse server",
        )?)
    } else {
        None
    };
    Ok((Box::new(stream), authenticated_broker_id))
}

#[cfg(feature = "tls")]
#[derive(Debug)]
struct ExpectedBrokerPrincipalVerifier {
    inner: std::sync::Arc<rustls::client::WebPkiServerVerifier>,
    expected_broker_id: Option<String>,
    allowed_broker_ids: Vec<String>,
    algorithms: rustls::crypto::WebPkiSupportedAlgorithms,
}

#[cfg(feature = "tls")]
impl ExpectedBrokerPrincipalVerifier {
    fn new(
        roots: rustls::RootCertStore,
        expected_broker_id: Option<String>,
        allowed_broker_ids: Vec<String>,
    ) -> anyhow::Result<Self> {
        let inner =
            rustls::client::WebPkiServerVerifier::builder(std::sync::Arc::new(roots)).build()?;
        let algorithms = rustls::crypto::CryptoProvider::get_default()
            .context("failed to load rustls crypto provider")?
            .signature_verification_algorithms;
        Ok(Self {
            inner,
            expected_broker_id,
            allowed_broker_ids,
            algorithms,
        })
    }
}

#[cfg(feature = "tls")]
impl rustls::client::danger::ServerCertVerifier for ExpectedBrokerPrincipalVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &rustls::pki_types::CertificateDer<'_>,
        intermediates: &[rustls::pki_types::CertificateDer<'_>],
        server_name: &rustls::pki_types::ServerName<'_>,
        ocsp_response: &[u8],
        now: rustls::pki_types::UnixTime,
    ) -> Result<rustls::client::danger::ServerCertVerified, rustls::Error> {
        self.inner.verify_server_cert(
            end_entity,
            intermediates,
            server_name,
            ocsp_response,
            now,
        )?;
        let actual = remote_exec_pki::required_principal_id(
            end_entity.as_ref(),
            remote_exec_pki::Principal::Broker(String::new()),
            "server",
        )
        .map_err(|error| rustls::Error::General(error.to_string()))?;
        if let Some(expected) = &self.expected_broker_id {
            if actual != *expected {
                return Err(rustls::Error::General(format!(
                    "server broker principal `{actual}` does not match expected `{expected}`"
                )));
            }
        }
        if !self.allowed_broker_ids.is_empty()
            && !self
                .allowed_broker_ids
                .iter()
                .any(|allowed| allowed == &actual)
        {
            return Err(rustls::Error::General(
                "server broker principal is not allowlisted".to_string(),
            ));
        }
        Ok(rustls::client::danger::ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &rustls::pki_types::CertificateDer<'_>,
        dss: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.algorithms.supported_schemes()
    }
}

#[cfg(not(feature = "tls"))]
async fn connect_tls(
    _: TcpStream,
    _: &ReverseConnectionConfig,
    _: Option<&str>,
    _: Option<&[String]>,
) -> anyhow::Result<(BoxIo, Option<String>)> {
    anyhow::bail!("TLS reverse transport requires the remote-exec-daemon `tls` feature")
}

#[cfg(test)]
mod tests {
    use std::future::Future;
    use std::pin::Pin;
    use std::task::{Context, Poll};

    use futures_util::task::noop_waker_ref;

    use super::*;

    fn poll_once<F: Future>(future: Pin<&mut F>) -> Poll<F::Output> {
        // Manual polls must observe transport readiness rather than Tokio's
        // cooperative scheduling budget, whose wakeups this helper does not run.
        let mut future = std::pin::pin!(tokio::task::unconstrained(future));
        future
            .as_mut()
            .poll(&mut Context::from_waker(noop_waker_ref()))
    }

    fn configuration() -> (DaemonConfig, ReverseConnectionConfig) {
        let daemon =
            toml::from_str("target = \"reverse-target\"\ndefault_workdir = \".\"").unwrap();
        let reverse =
            toml::from_str("broker_addr = \"unused\"\nregistration_timeout_ms = 60000").unwrap();
        (daemon, reverse)
    }

    fn registration_wire() -> Vec<u8> {
        let payload = value::encode(
            &ReverseRegistration::new("reverse-target".into(), "daemon-instance".into()),
            0,
        )
        .unwrap();
        [
            protocol_preface().as_slice(),
            &(payload.len() as u32).to_be_bytes(),
            &payload,
        ]
        .concat()
    }

    fn ack_wire() -> Vec<u8> {
        let payload = value::encode(
            &ReverseRegistrationAck {
                accepted: true,
                message: "accepted".into(),
            },
            0,
        )
        .unwrap();
        [
            protocol_preface().as_slice(),
            &(payload.len() as u32).to_be_bytes(),
            &payload,
        ]
        .concat()
    }

    #[tokio::test]
    async fn reverse_registration_short_writes_and_fragmented_ack_preserve_wire_boundaries() {
        let (daemon, reverse) = configuration();
        let expected = registration_wire();
        let ack = ack_wire();
        let (stream, mut peer) = tokio::io::duplex(1);
        let mut io: BoxIo = Box::new(stream);
        let mut registering =
            Box::pin(register_lane(&mut io, &daemon, "daemon-instance", &reverse));
        let mut request = Vec::new();
        for _ in 0..expected.len() {
            assert!(poll_once(registering.as_mut()).is_pending());
            request.push(peer.read_u8().await.unwrap());
        }
        assert_eq!(request, expected);
        assert!(poll_once(registering.as_mut()).is_pending());
        for (index, byte) in ack.iter().enumerate() {
            peer.write_all(&[*byte]).await.unwrap();
            let result = poll_once(registering.as_mut());
            if index + 1 == ack.len() {
                assert!(matches!(result, Poll::Ready(Ok(()))));
            } else {
                assert!(
                    result.is_pending(),
                    "accepted ACK truncated at byte {}",
                    index + 1
                );
            }
        }
    }

    #[tokio::test]
    async fn ack_truncated_at_any_byte_never_accepts_a_reverse_lane() {
        let (daemon, reverse) = configuration();
        let ack = ack_wire();
        for cut in 0..ack.len() {
            let (stream, mut peer) = tokio::io::duplex(1024);
            let mut io: BoxIo = Box::new(stream);
            let mut registering =
                Box::pin(register_lane(&mut io, &daemon, "daemon-instance", &reverse));
            assert!(poll_once(registering.as_mut()).is_pending());
            let mut sent = vec![0; registration_wire().len()];
            peer.read_exact(&mut sent).await.unwrap();
            assert_eq!(sent, registration_wire());
            peer.write_all(&ack[..cut]).await.unwrap();
            peer.shutdown().await.unwrap();
            match registering.await {
                Err(error) => {
                    assert!(
                        !is_peer_rejection(&error),
                        "EOF is a transport failure, not a permanent registration rejection"
                    );
                    assert!(error.chain().any(|cause| {
                        cause
                            .downcast_ref::<std::io::Error>()
                            .is_some_and(|error| error.kind() == std::io::ErrorKind::UnexpectedEof)
                    }));
                }
                Ok(()) => panic!("ACK truncated at {cut} was accepted"),
            }
        }
    }

    #[tokio::test]
    async fn malformed_ack_and_wrong_major_reject_only_the_current_candidate() {
        let (daemon, reverse) = configuration();
        let mut wrong_major = ack_wire();
        wrong_major[8] ^= 1;
        let mut oversized = protocol_preface().to_vec();
        oversized.extend_from_slice(&((MAX_REVERSE_REGISTRATION_BYTES + 1) as u32).to_be_bytes());
        let mut cases = vec![wrong_major, oversized];
        for payload in [
            vec![],
            vec![1, 1, 2, 2, 0],
            vec![1, 1, 1, 1, 1, 1, 2, 0],
            vec![1, 1, 1],
            br#"{"accepted":true}"#.to_vec(),
        ] {
            let mut wire = protocol_preface().to_vec();
            wire.extend_from_slice(&(payload.len() as u32).to_be_bytes());
            wire.extend_from_slice(&payload);
            cases.push(wire);
        }
        for ack in cases {
            let (stream, mut peer) = tokio::io::duplex(1024);
            let mut io: BoxIo = Box::new(stream);
            peer.write_all(&ack).await.unwrap();
            let error = register_lane(&mut io, &daemon, "daemon-instance", &reverse)
                .await
                .unwrap_err();
            assert!(is_peer_rejection(&error), "{error:#}");
        }
        // A fresh candidate remains usable after every prior rejection.
        let (stream, mut peer) = tokio::io::duplex(1024);
        let mut io: BoxIo = Box::new(stream);
        peer.write_all(&ack_wire()).await.unwrap();
        register_lane(&mut io, &daemon, "daemon-instance", &reverse)
            .await
            .unwrap();
    }

    #[tokio::test]
    async fn complete_ack_does_not_consume_following_yamux_bytes() {
        let (daemon, reverse) = configuration();
        let (stream, mut peer) = tokio::io::duplex(1024);
        let mut io: BoxIo = Box::new(stream);
        let mut registering =
            Box::pin(register_lane(&mut io, &daemon, "daemon-instance", &reverse));
        assert!(poll_once(registering.as_mut()).is_pending());
        let mut ack = ack_wire();
        ack.extend_from_slice(b"next-yamux-bytes");
        peer.write_all(&ack).await.unwrap();
        assert!(matches!(
            poll_once(registering.as_mut()),
            Poll::Ready(Ok(()))
        ));
        drop(registering);
        let mut next = [0; 16];
        io.read_exact(&mut next).await.unwrap();
        assert_eq!(&next, b"next-yamux-bytes");
    }
}
