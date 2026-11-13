use std::future::Future;
use std::sync::Arc;
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, REVERSE_PROTOCOL_MAGIC, ReverseRegistration,
    ReverseRegistrationAck,
};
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
    ));
    spawn_mux_worker(
        state.clone(),
        daemon_config.clone(),
        reverse,
        mux_registry,
        cancel.clone(),
    );

    shutdown.await;
    cancel.cancel();
    state.join_background_tasks().await;
    Ok(())
}

fn spawn_mux_worker(
    state: Arc<AppState>,
    daemon_config: Arc<DaemonConfig>,
    reverse: ReverseConnectionConfig,
    registry: Arc<crate::mux::MuxRegistry>,
    cancel: CancellationToken,
) {
    tokio::spawn(async move {
        let mut backoff = Duration::from_millis(reverse.reconnect_min_ms);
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
    });
}

async fn run_mux_lane(
    state: Arc<AppState>,
    daemon_config: Arc<DaemonConfig>,
    reverse: &ReverseConnectionConfig,
    registry: Arc<crate::mux::MuxRegistry>,
    cancel: &CancellationToken,
) -> anyhow::Result<()> {
    let stream = TcpStream::connect(&reverse.broker_addr).await?;
    stream.set_nodelay(true)?;
    let mut io =
        connect_transport(stream, reverse, daemon_config.expected_broker_id.as_deref()).await?;
    register_lane(&mut io, &daemon_config, state.daemon_instance_id(), reverse).await?;
    tracing::debug!(target = %daemon_config.target, "reverse mux lane registered");
    let io: remote_exec_mux::BoxedIo = Box::new(io);
    crate::mux::serve_stream(
        io,
        state,
        registry,
        cancel.clone(),
        daemon_config.daemon_id.clone(),
        daemon_config.request_timeout(),
        daemon_config.expected_broker_id.clone(),
    )
    .await;
    Ok(())
}

async fn register_lane(
    io: &mut BoxIo,
    daemon_config: &DaemonConfig,
    daemon_instance_id: &str,
    reverse: &ReverseConnectionConfig,
) -> anyhow::Result<()> {
    let registration =
        ReverseRegistration::new(daemon_config.target.clone(), daemon_instance_id.to_string());
    let payload = serde_json::to_vec(&registration)?;
    anyhow::ensure!(
        payload.len() <= MAX_REVERSE_REGISTRATION_BYTES,
        "reverse registration exceeds size limit"
    );
    io.write_all(REVERSE_PROTOCOL_MAGIC).await?;
    io.write_u32(payload.len() as u32).await?;
    io.write_all(&payload).await?;
    io.flush().await?;

    let mut magic = [0u8; REVERSE_PROTOCOL_MAGIC.len()];
    tokio::time::timeout(
        Duration::from_millis(reverse.registration_timeout_ms),
        async {
            io.read_exact(&mut magic).await?;
            anyhow::ensure!(
                &magic == REVERSE_PROTOCOL_MAGIC,
                "invalid reverse acknowledgement magic"
            );
            let length = io.read_u32().await? as usize;
            anyhow::ensure!(
                length <= MAX_REVERSE_REGISTRATION_BYTES,
                "reverse acknowledgement exceeds size limit"
            );
            let mut payload = vec![0u8; length];
            io.read_exact(&mut payload).await?;
            let ack: ReverseRegistrationAck = serde_json::from_slice(&payload)?;
            anyhow::ensure!(
                ack.accepted,
                "broker rejected reverse lane: {}",
                ack.message
            );
            Ok::<_, anyhow::Error>(())
        },
    )
    .await
    .context("reverse registration timed out")??;
    Ok(())
}

async fn connect_transport(
    stream: TcpStream,
    reverse: &ReverseConnectionConfig,
    expected_broker_id: Option<&str>,
) -> anyhow::Result<BoxIo> {
    match reverse.transport {
        DaemonTransport::Http => Ok(Box::new(stream)),
        DaemonTransport::Tls => connect_tls(stream, reverse, expected_broker_id).await,
    }
}

#[cfg(feature = "tls")]
async fn connect_tls(
    stream: TcpStream,
    reverse: &ReverseConnectionConfig,
    expected_broker_id: Option<&str>,
) -> anyhow::Result<BoxIo> {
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
    let builder = if let Some(expected_broker_id) = expected_broker_id {
        let verifier = ExpectedBrokerPrincipalVerifier::new(roots, expected_broker_id.to_string())?;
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
    Ok(Box::new(connector.connect(server_name, stream).await?))
}

#[cfg(feature = "tls")]
#[derive(Debug)]
struct ExpectedBrokerPrincipalVerifier {
    inner: std::sync::Arc<rustls::client::WebPkiServerVerifier>,
    expected_broker_id: String,
    algorithms: rustls::crypto::WebPkiSupportedAlgorithms,
}

#[cfg(feature = "tls")]
impl ExpectedBrokerPrincipalVerifier {
    fn new(roots: rustls::RootCertStore, expected_broker_id: String) -> anyhow::Result<Self> {
        let inner =
            rustls::client::WebPkiServerVerifier::builder(std::sync::Arc::new(roots)).build()?;
        let algorithms = rustls::crypto::CryptoProvider::get_default()
            .context("failed to load rustls crypto provider")?
            .signature_verification_algorithms;
        Ok(Self {
            inner,
            expected_broker_id,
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
        if actual != self.expected_broker_id {
            return Err(rustls::Error::General(format!(
                "server broker principal `{actual}` does not match expected `{}`",
                self.expected_broker_id
            )));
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
) -> anyhow::Result<BoxIo> {
    anyhow::bail!("TLS reverse transport requires the remote-exec-daemon `tls` feature")
}
