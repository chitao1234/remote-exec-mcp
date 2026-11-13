use std::collections::BTreeMap;
use std::sync::Arc;
use std::time::Duration;

use anyhow::Context as _;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, REVERSE_PROTOCOL_MAGIC, REVERSE_PROTOCOL_VERSION,
    ReverseConnectionProtocol, ReverseRegistration, ReverseRegistrationAck,
};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::Semaphore;
use tokio_util::sync::CancellationToken;

use crate::config::{BrokerConfig, ReverseListenerConfig, ReverseTransport};

pub(crate) trait ReverseIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> ReverseIo for T where T: AsyncRead + AsyncWrite + Unpin + Send {}
type BoxIo = Box<dyn ReverseIo>;

struct ReverseTarget {
    mux_link: crate::daemon_client::DaemonLinkSlot,
    expected_daemon_id: Option<String>,
}

struct ReverseTransportInner {
    targets: BTreeMap<String, ReverseTarget>,
    broker_id: String,
    tls: bool,
    cancel: CancellationToken,
}

#[derive(Clone)]
pub(crate) struct ReverseTransportManager {
    inner: Arc<ReverseTransportInner>,
}

#[derive(Clone)]
pub(crate) struct ReverseTargetConnection {
    mux_link: crate::daemon_client::DaemonLinkSlot,
}

impl ReverseTargetConnection {
    pub(crate) fn mux_link(&self) -> crate::daemon_client::DaemonLinkSlot {
        self.mux_link.clone()
    }
}

impl Drop for ReverseTransportInner {
    fn drop(&mut self) {
        self.cancel.cancel();
    }
}

impl ReverseTransportManager {
    pub(crate) async fn start(
        config: &BrokerConfig,
        broker_id: &str,
    ) -> anyhow::Result<Option<Self>> {
        let reverse_targets = config
            .targets
            .iter()
            .filter(|(_, target)| target.is_reverse())
            .collect::<Vec<_>>();
        if reverse_targets.is_empty() {
            return Ok(None);
        }
        let listener_config = config
            .reverse
            .as_ref()
            .context("reverse listener configuration is missing")?
            .clone();
        let cancel = CancellationToken::new();
        let mut targets = BTreeMap::new();
        for (name, target) in reverse_targets {
            targets.insert(
                name.clone(),
                ReverseTarget {
                    mux_link: Arc::new(std::sync::RwLock::new(None)),
                    expected_daemon_id: target.expected_daemon_id.clone(),
                },
            );
        }

        let inner = Arc::new(ReverseTransportInner {
            targets,
            broker_id: broker_id.to_string(),
            tls: listener_config.transport == ReverseTransport::Tls,
            cancel,
        });
        let manager = Self { inner };
        manager.spawn_acceptor(listener_config).await?;
        Ok(Some(manager))
    }

    pub(crate) fn uses_tls(&self) -> bool {
        self.inner.tls
    }

    pub(crate) fn target_connection(&self, target: &str) -> Option<ReverseTargetConnection> {
        self.inner
            .targets
            .get(target)
            .map(|target| ReverseTargetConnection {
                mux_link: target.mux_link.clone(),
            })
    }

    async fn spawn_acceptor(&self, config: ReverseListenerConfig) -> anyhow::Result<()> {
        let listener = TcpListener::bind(config.listen).await?;
        let local_addr = listener.local_addr()?;
        tracing::info!(
            listen = %local_addr,
            transport = ?config.transport,
            "broker reverse listener bound"
        );
        let acceptor = build_acceptor(&config).await?;
        let inner = Arc::downgrade(&self.inner);
        let cancel = self.inner.cancel.clone();
        let limit = Arc::new(Semaphore::new(config.max_connections));
        tokio::spawn(async move {
            loop {
                let accepted = tokio::select! {
                    _ = cancel.cancelled() => break,
                    accepted = listener.accept() => accepted,
                };
                let (stream, peer) = match accepted {
                    Ok(value) => value,
                    Err(err) => {
                        tracing::warn!(error = %err, "reverse listener accept failed");
                        continue;
                    }
                };
                let permit = match limit.clone().try_acquire_owned() {
                    Ok(permit) => permit,
                    Err(_) => {
                        tracing::warn!(peer = %peer, "rejecting reverse connection: connection limit reached");
                        continue;
                    }
                };
                let Some(inner) = inner.upgrade() else {
                    break;
                };
                let acceptor = acceptor.clone();
                let timeout = Duration::from_millis(config.registration_timeout_ms);
                tokio::spawn(async move {
                    let _permit = permit;
                    if let Err(err) =
                        accept_reverse_connection(inner, acceptor, stream, timeout).await
                    {
                        tracing::warn!(peer = %peer, error = %err, "reverse registration failed");
                    }
                });
            }
        });
        Ok(())
    }
}

#[derive(Clone)]
enum ReverseAcceptor {
    Plain,
    #[cfg(feature = "broker-tls")]
    Tls(tokio_rustls::TlsAcceptor),
}

async fn build_acceptor(config: &ReverseListenerConfig) -> anyhow::Result<ReverseAcceptor> {
    match config.transport {
        ReverseTransport::Http => Ok(ReverseAcceptor::Plain),
        ReverseTransport::Tls => build_tls_acceptor(config).await,
    }
}

#[cfg(feature = "broker-tls")]
async fn build_tls_acceptor(config: &ReverseListenerConfig) -> anyhow::Result<ReverseAcceptor> {
    use rustls::RootCertStore;
    use rustls::server::WebPkiClientVerifier;

    let tls = config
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
    let verifier = WebPkiClientVerifier::builder(Arc::new(roots)).build()?;
    let server = rustls::ServerConfig::builder()
        .with_client_cert_verifier(verifier)
        .with_single_cert(certs, key)?;
    Ok(ReverseAcceptor::Tls(tokio_rustls::TlsAcceptor::from(
        Arc::new(server),
    )))
}

#[cfg(not(feature = "broker-tls"))]
async fn build_tls_acceptor(_: &ReverseListenerConfig) -> anyhow::Result<ReverseAcceptor> {
    anyhow::bail!("TLS reverse listener requires the remote-exec-broker `broker-tls` feature")
}

async fn accept_reverse_connection(
    inner: Arc<ReverseTransportInner>,
    acceptor: ReverseAcceptor,
    stream: TcpStream,
    timeout: Duration,
) -> anyhow::Result<()> {
    let (mut io, authenticated_principal): (BoxIo, Option<(String, String)>) = match acceptor {
        ReverseAcceptor::Plain => (Box::new(stream), None),
        #[cfg(feature = "broker-tls")]
        ReverseAcceptor::Tls(acceptor) => {
            let tls = tokio::time::timeout(timeout, acceptor.accept(stream))
                .await
                .context("timed out waiting for reverse TLS handshake")??;
            let (target, principal) = reverse_tls_client_identity(&tls)?;
            (Box::new(tls), Some((target, principal)))
        }
    };
    let registration = tokio::time::timeout(timeout, read_registration(&mut io)).await??;
    anyhow::ensure!(
        registration.protocol_version == REVERSE_PROTOCOL_VERSION,
        "unsupported reverse protocol version {}",
        registration.protocol_version
    );
    let target = inner
        .targets
        .get(&registration.target)
        .context("reverse connection registered an unknown target")?;
    #[cfg(feature = "broker-tls")]
    if let Some((authenticated_target, daemon_principal)) = &authenticated_principal {
        anyhow::ensure!(
            authenticated_target == &registration.target,
            "reverse TLS client certificate identity does not match registered target"
        );
        if let Some(expected) = &target.expected_daemon_id {
            anyhow::ensure!(
                daemon_principal == expected,
                "reverse TLS daemon principal `{daemon_principal}` does not match expected `{expected}`"
            );
        }
    }
    anyhow::ensure!(
        matches!(registration.protocol, ReverseConnectionProtocol::Mux),
        "reverse connections must use the mux protocol"
    );
    write_ack(
        &mut io,
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".to_string(),
        },
    )
    .await?;
    let io: remote_exec_mux::BoxedIo = Box::new(io);
    let link =
        crate::daemon_link::DaemonLink::connect_io(&registration.target, io, &inner.broker_id)
            .await?;
    if let Some(expected) = &target.expected_daemon_id {
        anyhow::ensure!(
            &link.welcome().daemon_id == expected,
            "reverse daemon `{}` welcomed as `{}` instead of expected `{expected}`",
            registration.target,
            link.welcome().daemon_id
        );
    }
    *target
        .mux_link
        .write()
        .expect("reverse mux link lock poisoned") = Some(Arc::new(link));
    tracing::info!(target = %registration.target, "reverse mux connection established");
    Ok(())
}

#[cfg(feature = "broker-tls")]
fn reverse_tls_client_identity(
    stream: &tokio_rustls::server::TlsStream<TcpStream>,
) -> anyhow::Result<(String, String)> {
    use x509_parser::prelude::FromDer;

    let cert = stream
        .get_ref()
        .1
        .peer_certificates()
        .and_then(|certs| certs.first())
        .context("reverse TLS client did not present a certificate")?;
    let (_, parsed) = x509_parser::certificate::X509Certificate::from_der(cert.as_ref())
        .map_err(|err| anyhow::anyhow!("parsing reverse TLS client certificate: {err}"))?;
    let common_name = parsed
        .subject()
        .iter_common_name()
        .next()
        .context("reverse TLS client certificate is missing a common name")?
        .as_str()
        .map(str::to_string)
        .map_err(anyhow::Error::from)?;
    let daemon_id = remote_exec_pki::required_principal_id(
        cert.as_ref(),
        remote_exec_pki::Principal::Daemon(String::new()),
        "reverse client",
    )?;
    Ok((common_name, daemon_id))
}

async fn read_registration(io: &mut BoxIo) -> anyhow::Result<ReverseRegistration> {
    let mut magic = [0u8; REVERSE_PROTOCOL_MAGIC.len()];
    io.read_exact(&mut magic).await?;
    anyhow::ensure!(
        &magic == REVERSE_PROTOCOL_MAGIC,
        "invalid reverse protocol magic"
    );
    let length = io.read_u32().await? as usize;
    anyhow::ensure!(
        length <= MAX_REVERSE_REGISTRATION_BYTES,
        "reverse registration exceeds size limit"
    );
    let mut payload = vec![0u8; length];
    io.read_exact(&mut payload).await?;
    Ok(serde_json::from_slice(&payload)?)
}

async fn write_ack(io: &mut BoxIo, ack: &ReverseRegistrationAck) -> anyhow::Result<()> {
    let payload = serde_json::to_vec(ack)?;
    io.write_all(REVERSE_PROTOCOL_MAGIC).await?;
    io.write_u32(payload.len() as u32).await?;
    io.write_all(&payload).await?;
    io.flush().await?;
    Ok(())
}
