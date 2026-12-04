use std::collections::BTreeMap;
use std::net::SocketAddr;
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use anyhow::Context as _;
use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, ReverseRegistration, ReverseRegistrationAck,
};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, ReadBuf};
use tokio::net::TcpListener;
#[cfg(test)]
use tokio::net::TcpStream;
use tokio::sync::Semaphore;
use tokio_util::sync::CancellationToken;

use crate::config::{BrokerConfig, ReverseListenerConfig, ReverseTransport};

pub(crate) trait ReverseIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> ReverseIo for T where T: AsyncRead + AsyncWrite + Unpin + Send {}
type BoxIo = Box<dyn ReverseIo>;

struct ReverseTarget {
    listener: String,
    mux_link: crate::daemon_client::DaemonLinkSlot,
    config: crate::config::TargetConfig,
    identity: crate::daemon_client::TargetIdentityBinding,
}

struct ReverseTransportInner {
    targets: BTreeMap<String, ReverseTarget>,
    broker_id: String,
}

#[derive(Clone)]
pub(crate) struct ReverseTransportManager {
    inner: Arc<ReverseTransportInner>,
    lifetime: Arc<ReverseLifetime>,
}

struct ReverseLifetime {
    cancel: CancellationToken,
    listeners: tokio::sync::Mutex<Vec<ReverseListenerTask>>,
}

impl Drop for ReverseLifetime {
    fn drop(&mut self) {
        self.cancel.cancel();
    }
}

struct ReverseListenerTask {
    accept: Option<tokio::task::JoinHandle<()>>,
    admission: Arc<Semaphore>,
    max_connections: usize,
}

struct BoundReverseListener {
    name: Arc<str>,
    local_addr: SocketAddr,
    socket: TcpListener,
    acceptor: ReverseAcceptor,
    registration_timeout: Duration,
    max_connections: usize,
}

impl BoundReverseListener {
    async fn prepare(
        name: &str,
        config: &ReverseListenerConfig,
        socket: TcpListener,
    ) -> anyhow::Result<Self> {
        let acceptor = build_acceptor(config)
            .await
            .with_context(|| format!("setting up reverse listener `{name}`"))?;
        Ok(Self {
            name: Arc::from(name),
            local_addr: socket.local_addr()?,
            socket,
            acceptor,
            registration_timeout: Duration::from_millis(config.registration_timeout_ms),
            max_connections: config.max_connections,
        })
    }
}

struct AdmittedIo {
    inner: BoxIo,
    _permit: tokio::sync::OwnedSemaphorePermit,
}
impl AsyncRead for AdmittedIo {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.inner).poll_read(cx, buf)
    }
}
impl AsyncWrite for AdmittedIo {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bytes: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut self.inner).poll_write(cx, bytes)
    }
    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.inner).poll_flush(cx)
    }
    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.inner).poll_shutdown(cx)
    }
}

#[derive(Clone)]
pub(crate) struct ReverseTargetConnection {
    mux_link: crate::daemon_client::DaemonLinkSlot,
}

impl ReverseTargetConnection {
    #[cfg(test)]
    pub(crate) fn from_test_link(link: Arc<crate::daemon_link::DaemonLink>) -> Self {
        let mux_link = crate::daemon_client::DaemonLinkSlot::default();
        mux_link.install(link);
        Self { mux_link }
    }

    pub(crate) fn mux_link(&self) -> crate::daemon_client::DaemonLinkSlot {
        self.mux_link.clone()
    }
}

impl ReverseTransportManager {
    pub(crate) async fn start(
        config: &BrokerConfig,
        broker_id: &str,
        bindings: &BTreeMap<String, crate::daemon_client::TargetIdentityBinding>,
    ) -> anyhow::Result<Option<Self>> {
        if !config.targets.values().any(|target| target.is_reverse()) {
            return Ok(None);
        }
        let configs = config.reverse_listener_configs()?;
        let routes = config.reverse_routes(&configs)?;
        let mut listeners = Vec::with_capacity(configs.len());
        for (name, listener) in configs {
            let socket = TcpListener::bind(listener.listen).await.with_context(|| {
                format!("binding reverse listener `{name}` at {}", listener.listen)
            })?;
            listeners.push(BoundReverseListener::prepare(name, listener, socket).await?);
        }
        Ok(Some(Self::start_on_listeners(
            config, broker_id, bindings, routes, listeners,
        )))
    }

    fn start_on_listeners(
        config: &BrokerConfig,
        broker_id: &str,
        bindings: &BTreeMap<String, crate::daemon_client::TargetIdentityBinding>,
        routes: BTreeMap<&str, &str>,
        listeners: Vec<BoundReverseListener>,
    ) -> Self {
        let mut targets = BTreeMap::new();
        for (name, listener) in routes {
            targets.insert(
                name.to_owned(),
                ReverseTarget {
                    listener: listener.to_owned(),
                    mux_link: crate::daemon_client::DaemonLinkSlot::default(),
                    config: config.targets[name].clone(),
                    identity: bindings[name].clone(),
                },
            );
        }

        let inner = Arc::new(ReverseTransportInner {
            targets,
            broker_id: broker_id.to_string(),
        });
        let cancel = CancellationToken::new();
        let listeners = listeners
            .into_iter()
            .map(|listener| listener.spawn(&inner, cancel.clone()))
            .collect();
        Self {
            lifetime: Arc::new(ReverseLifetime {
                cancel,
                listeners: tokio::sync::Mutex::new(listeners),
            }),
            inner,
        }
    }

    pub(crate) async fn shutdown(&self) {
        self.lifetime.cancel.cancel();
        let mut listeners = self.lifetime.listeners.lock().await;
        // A candidate can install its link until its admission task has joined.
        for listener in listeners.iter_mut() {
            if let Some(accept) = &mut listener.accept {
                let _ = accept.await;
                listener.accept = None;
            }
        }
        let links: Vec<_> = self
            .inner
            .targets
            .values()
            .filter_map(|target| target.mux_link.close_current())
            .collect();
        for link in links {
            link.wait_closed().await;
        }
        while let Some(listener) = listeners.last() {
            listener.wait_transports_released().await;
            listeners.pop();
        }
    }

    pub(crate) fn target_connection(&self, target: &str) -> Option<ReverseTargetConnection> {
        self.inner
            .targets
            .get(target)
            .map(|target| ReverseTargetConnection {
                mux_link: target.mux_link.clone(),
            })
    }
}

impl ReverseListenerTask {
    async fn wait_transports_released(&self) {
        // Cancelled candidate futures may have requested driver shutdown while
        // their AdmittedIo is still owned by that driver. The same admission
        // permits are the actual transport-lifetime completion barrier.
        let mut remaining = self.max_connections;
        let mut returned = Vec::new();
        while remaining != 0 {
            let batch = remaining.min(u32::MAX as usize);
            if let Ok(permit) = self
                .admission
                .clone()
                .acquire_many_owned(batch as u32)
                .await
            {
                returned.push(permit);
            }
            remaining -= batch;
        }
    }
}

impl BoundReverseListener {
    fn spawn(
        self,
        inner: &Arc<ReverseTransportInner>,
        cancel: CancellationToken,
    ) -> ReverseListenerTask {
        let Self {
            name,
            local_addr,
            socket,
            acceptor,
            registration_timeout,
            max_connections,
        } = self;
        tracing::info!(
            listener = %name,
            listen = %local_addr,
            transport = acceptor.transport(),
            "broker reverse listener bound"
        );
        let inner = Arc::downgrade(inner);
        let admission = Arc::new(Semaphore::new(max_connections));
        let limit = admission.clone();
        let accept = tokio::spawn(async move {
            let mut connections = tokio::task::JoinSet::new();
            loop {
                let accepted = tokio::select! {
                    _ = cancel.cancelled() => break,
                    result = connections.join_next(), if !connections.is_empty() => {
                        if let Some(Err(error)) = result {
                            if !error.is_cancelled() {
                                tracing::error!(listener = %name, %error, "reverse connection task failed");
                            }
                        }
                        continue;
                    },
                    accepted = socket.accept() => accepted,
                };
                let (stream, peer) = match accepted {
                    Ok(value) => value,
                    Err(err) => {
                        tracing::warn!(listener = %name, error = %err, "reverse listener accept failed");
                        continue;
                    }
                };
                let permit = match limit.clone().try_acquire_owned() {
                    Ok(permit) => permit,
                    Err(_) => {
                        tracing::warn!(listener = %name, peer = %peer, "rejecting reverse connection: connection limit reached");
                        continue;
                    }
                };
                let Some(inner) = inner.upgrade() else {
                    break;
                };
                let acceptor = acceptor.clone();
                let name = name.clone();
                let cancel = cancel.clone();
                connections.spawn(async move {
                    let deadline = tokio::time::Instant::now() + registration_timeout;
                    let accepted = async {
                        let stream = AdmittedIo {
                            inner: Box::new(stream),
                            _permit: permit,
                        };
                        let (io, principal) = match acceptor {
                            ReverseAcceptor::Plain => (Box::new(stream) as BoxIo, None),
                            #[cfg(feature = "broker-tls")]
                            ReverseAcceptor::Tls(acceptor) => {
                                let stream = acceptor.accept(stream).await?;
                                let principal = reverse_tls_client_identity(&stream)?;
                                (Box::new(stream) as BoxIo, Some(principal))
                            }
                        };
                        accept_reverse_io(inner, &name, io, principal, deadline).await
                    };
                    let result = tokio::select! {
                        biased;
                        _ = cancel.cancelled() => return,
                        result = tokio::time::timeout_at(deadline, accepted) => result,
                    };
                    if let Err(err) = result
                        .context("reverse connection admission timed out")
                        .and_then(|value| value)
                    {
                        tracing::warn!(listener = %name, peer = %peer, error = %format_args!("{err:#}"), "reverse registration failed");
                    }
                });
            }
            while let Some(result) = connections.join_next().await {
                if let Err(error) = result {
                    if !error.is_cancelled() {
                        tracing::error!(listener = %name, %error, "reverse connection task failed during shutdown");
                    }
                }
            }
        });
        ReverseListenerTask {
            accept: Some(accept),
            admission,
            max_connections,
        }
    }
}

#[derive(Clone)]
enum ReverseAcceptor {
    Plain,
    #[cfg(feature = "broker-tls")]
    Tls(tokio_rustls::TlsAcceptor),
}

impl ReverseAcceptor {
    fn transport(&self) -> &'static str {
        match self {
            Self::Plain => "http",
            #[cfg(feature = "broker-tls")]
            Self::Tls(_) => "tls",
        }
    }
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

#[cfg(test)]
async fn accept_reverse_connection(
    inner: Arc<ReverseTransportInner>,
    listener: &str,
    acceptor: ReverseAcceptor,
    stream: TcpStream,
    timeout: Duration,
) -> anyhow::Result<()> {
    let deadline = tokio::time::Instant::now() + timeout;
    let (io, authenticated_principal): (BoxIo, Option<(String, String)>) = match acceptor {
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
    tokio::time::timeout_at(
        deadline,
        accept_reverse_io(inner, listener, io, authenticated_principal, deadline),
    )
    .await?
}

async fn accept_reverse_io(
    inner: Arc<ReverseTransportInner>,
    listener: &str,
    mut io: BoxIo,
    _authenticated_principal: Option<(String, String)>,
    deadline: tokio::time::Instant,
) -> anyhow::Result<()> {
    let registration = read_registration(&mut io).await?;
    let target = inner
        .targets
        .get(&registration.target)
        .context("reverse connection registered an unknown target")?;
    anyhow::ensure!(
        target.listener == listener,
        "reverse target `{}` is assigned to listener `{}`",
        registration.target,
        target.listener
    );
    #[cfg(feature = "broker-tls")]
    if let Some((authenticated_target, daemon_principal)) = &_authenticated_principal {
        anyhow::ensure!(
            authenticated_target == &registration.target,
            "reverse TLS client certificate identity does not match registered target"
        );
        if let Some(expected) = &target.config.expected_daemon_id {
            anyhow::ensure!(
                daemon_principal == expected,
                "reverse TLS daemon principal `{daemon_principal}` does not match expected `{expected}`"
            );
        }
    }
    write_ack(
        &mut io,
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".to_string(),
        },
    )
    .await?;
    let io: remote_exec_mux::BoxedIo = Box::new(io);
    let mut link = crate::daemon_link::DaemonLink::connect_io_until(
        &registration.target,
        io,
        &inner.broker_id,
        deadline,
    )
    .await?;
    if let Some(expected) = &target.config.expected_daemon_id {
        anyhow::ensure!(
            link.daemon_id() == expected,
            "reverse daemon `{}` welcomed as `{}` instead of expected `{expected}`",
            registration.target,
            link.daemon_id()
        );
    }
    link.initialize(&registration.target, &target.config)
        .await?;
    let claim = target.identity.claim(link.daemon_id())?;
    link.activate().await?;
    claim.commit();
    target.mux_link.install(Arc::new(link));
    tracing::info!(%listener, target = %registration.target, "reverse mux connection established");
    Ok(())
}

#[cfg(feature = "broker-tls")]
fn reverse_tls_client_identity<S>(
    stream: &tokio_rustls::server::TlsStream<S>,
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
    let mut magic = [0u8; PREFACE_LEN];
    io.read_exact(&mut magic).await?;
    prefaced_body(&magic).context("invalid reverse protocol preface")?;
    let length = io.read_u32().await? as usize;
    anyhow::ensure!(
        length <= MAX_REVERSE_REGISTRATION_BYTES,
        "reverse registration exceeds size limit"
    );
    let mut payload = vec![0u8; length];
    io.read_exact(&mut payload).await?;
    Ok(value::decode(&payload, 0)?)
}

async fn write_ack(io: &mut BoxIo, ack: &ReverseRegistrationAck) -> anyhow::Result<()> {
    let payload = value::encode(ack, 0)?;
    io.write_all(&protocol_preface()).await?;
    io.write_u32(payload.len() as u32).await?;
    io.write_all(&payload).await?;
    io.flush().await?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::future::Future;
    use std::pin::Pin;
    use std::task::{Context, Poll};

    use futures_util::task::noop_waker_ref;

    use super::*;

    #[tokio::test]
    async fn admitted_transport_keeps_its_permit_until_the_actual_driver_exits() {
        let limit = Arc::new(Semaphore::new(1));
        let permit = limit.clone().try_acquire_owned().unwrap();
        let (io, _peer) = tokio::io::duplex(1024);
        let (handle, _inbound, _state) = remote_exec_mux::start_client(
            Box::new(AdmittedIo {
                inner: Box::new(io),
                _permit: permit,
            }),
            yamux::Config::default(),
        );
        let retained = handle.clone();
        assert!(limit.clone().try_acquire_owned().is_err());
        handle.close();
        handle.wait_closed().await;
        assert_eq!(limit.available_permits(), 1);
        assert!(
            retained.is_closed(),
            "retained handles do not retain a released transport permit"
        );
    }

    #[tokio::test]
    async fn one_live_reverse_transport_exhausts_admission_and_shutdown_joins_it() {
        use remote_exec_proto::generated::contract::{MIN_PROTOCOL_MINOR, MessageKind};
        use remote_exec_proto::wire_contract::{Activate, Activated, InstanceId, Welcome};
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let config: BrokerConfig = toml::from_str(&format!(
            "[reverse]\nlisten = \"{addr}\"\ntransport = \"http\"\nallow_insecure_http = true\nregistration_timeout_ms = 1000\nmax_connections = 1\n[targets.reverse-target]\nbase_url = \"reverse://\"\n"
        )).unwrap();
        let bindings = BTreeMap::from([(
            "reverse-target".into(),
            crate::daemon_client::DaemonIdentityDirectory::default().target("reverse-target"),
        )]);
        let configs = config.reverse_listener_configs().unwrap();
        let routes = config.reverse_routes(&configs).unwrap();
        let listener = BoundReverseListener::prepare("default", configs["default"], listener)
            .await
            .unwrap();
        let manager = ReverseTransportManager::start_on_listeners(
            &config,
            "broker",
            &bindings,
            routes,
            vec![listener],
        );
        let admission = manager.lifetime.listeners.lock().await[0].admission.clone();
        let mut peer = TcpStream::connect(addr).await.unwrap();
        let (_, registration) = registration_wire();
        peer.write_all(&registration).await.unwrap();
        let mut magic = [0u8; PREFACE_LEN];
        peer.read_exact(&mut magic).await.unwrap();
        assert_eq!(&magic, &protocol_preface());
        let size = peer.read_u32().await.unwrap() as usize;
        let mut payload = vec![0; size];
        peer.read_exact(&mut payload).await.unwrap();
        let ack: ReverseRegistrationAck = value::decode(&payload, 0).unwrap();
        assert!(ack.accepted);
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(peer), yamux::Config::default());
        let mut control = inbound.recv().await.unwrap();
        remote_exec_mux::read_hello(&mut control).await.unwrap();
        remote_exec_mux::write_welcome(
            &mut control,
            &Welcome {
                protocol_minor: MIN_PROTOCOL_MINOR,
                daemon_id: crate::daemon_link::test_identity_id("daemon"),
                instance_id: InstanceId([1; 16]),
                connection_id: "permit-test".into(),
                metadata: crate::daemon_link::test_metadata(
                    "daemon",
                    "inst_01010101010101010101010101010101",
                ),
            },
        )
        .await
        .unwrap();
        let (kind, body) = remote_exec_mux::read_frame(&mut control).await.unwrap();
        assert_eq!(kind, MessageKind::Activate);
        let activate: Activate = remote_exec_proto::message_codec::decode::<
            remote_exec_proto::generated::messages::message::Activate,
        >(&body, control.protocol_minor())
        .unwrap();
        remote_exec_mux::write_message::<remote_exec_proto::generated::messages::message::Activated>(&mut control,
            &Activated {
                connection_id: activate.connection_id,
            },
        )
        .await
        .unwrap();
        control.shutdown().await.unwrap();
        let slot = &manager.inner.targets["reverse-target"].mux_link;
        let mut installed = slot.subscribe();
        while installed.borrow_and_update().link.is_none() {
            installed.changed().await.unwrap();
        }
        assert_eq!(admission.available_permits(), 0);
        let mut rejected = TcpStream::connect(addr).await.unwrap();
        let mut byte = [0; 1];
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(1), rejected.read(&mut byte))
                .await
                .unwrap()
                .unwrap(),
            0
        );
        assert!(
            !server.is_closed(),
            "rejecting a second candidate must preserve the live transport"
        );
        tokio::time::timeout(Duration::from_secs(1), manager.shutdown())
            .await
            .expect("reverse shutdown must join actual transports");
        assert_eq!(admission.available_permits(), 1);
        server.wait_closed().await;
    }

    fn poll_once<F: Future>(future: Pin<&mut F>) -> Poll<F::Output> {
        // Manual polls must observe transport readiness rather than Tokio's
        // cooperative scheduling budget, whose wakeups this helper does not run.
        let mut future = std::pin::pin!(tokio::task::unconstrained(future));
        future
            .as_mut()
            .poll(&mut Context::from_waker(noop_waker_ref()))
    }

    fn registration_wire() -> (ReverseRegistration, Vec<u8>) {
        let registration =
            ReverseRegistration::new("reverse-target".into(), "daemon-instance".into());
        let payload = value::encode(&registration, 0).unwrap();
        let mut bytes = protocol_preface().to_vec();
        bytes.extend_from_slice(&(payload.len() as u32).to_be_bytes());
        bytes.extend_from_slice(&payload);
        (registration, bytes)
    }

    #[tokio::test]
    async fn reverse_bootstrap_rejects_wrong_major_and_malformed_tlv_before_ack() {
        let (_, valid) = registration_wire();
        let mut wrong_major = valid.clone();
        wrong_major[8] ^= 1;
        let mut oversized = protocol_preface().to_vec();
        oversized.extend_from_slice(&((MAX_REVERSE_REGISTRATION_BYTES + 1) as u32).to_be_bytes());
        let mut cases = vec![wrong_major, oversized, b"REXREV1\n".to_vec()];
        // Empty, missing required field, duplicate known field, malformed field,
        // and the removed JSON protocol are all rejected without guessing.
        for payload in [
            vec![],
            vec![1, 1, b'x'],
            vec![1, 1, b'x', 1, 1, b'y', 2, 0],
            vec![1, 2, b'x'],
            br#"{"target":"reverse-target"}"#.to_vec(),
        ] {
            let mut wire = protocol_preface().to_vec();
            wire.extend_from_slice(&(payload.len() as u32).to_be_bytes());
            wire.extend_from_slice(&payload);
            cases.push(wire);
        }
        for wire in cases {
            let (stream, mut peer) = tokio::io::duplex(1024);
            let mut io: BoxIo = Box::new(stream);
            peer.write_all(&wire).await.unwrap();
            peer.shutdown().await.unwrap();
            assert!(read_registration(&mut io).await.is_err());
            drop(io);
            let mut ack = Vec::new();
            peer.read_to_end(&mut ack).await.unwrap();
            assert!(ack.is_empty());
        }
    }

    #[tokio::test]
    async fn reverse_registration_waits_through_every_byte_fragment_and_preserves_mux_bytes() {
        let (registration, wire) = registration_wire();
        let (stream, mut peer) = tokio::io::duplex(wire.len() + 16);
        let mut io: BoxIo = Box::new(stream);
        let mut receiving = Box::pin(read_registration(&mut io));
        assert!(poll_once(receiving.as_mut()).is_pending());
        for (index, byte) in wire.iter().enumerate() {
            peer.write_all(&[*byte]).await.unwrap();
            if index + 1 == wire.len() {
                peer.write_all(b"next-yamux-bytes").await.unwrap();
                match poll_once(receiving.as_mut()) {
                    Poll::Ready(Ok(value)) => assert_eq!(value, registration),
                    other => panic!("complete registration did not finish: {other:?}"),
                }
            } else {
                assert!(
                    poll_once(receiving.as_mut()).is_pending(),
                    "accepted prefix ending at byte {}",
                    index + 1
                );
            }
        }
        drop(receiving);
        let mut next = [0; 16];
        io.read_exact(&mut next).await.unwrap();
        assert_eq!(&next, b"next-yamux-bytes");
    }

    #[tokio::test]
    async fn truncated_reverse_registration_never_acknowledges_or_installs_a_link() {
        let (_, wire) = registration_wire();
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let slot = crate::daemon_client::DaemonLinkSlot::default();
        let config = toml::from_str("base_url = \"reverse://reverse-target\"").unwrap();
        let inner = Arc::new(ReverseTransportInner {
            targets: BTreeMap::from([(
                "reverse-target".into(),
                ReverseTarget {
                    listener: "default".into(),
                    mux_link: slot.clone(),
                    config,
                    identity: crate::daemon_client::DaemonIdentityDirectory::default()
                        .target("reverse-target"),
                },
            )]),
            broker_id: "broker-test".into(),
        });
        for cut in 0..wire.len() {
            let mut peer = TcpStream::connect(listener.local_addr().unwrap())
                .await
                .unwrap();
            let (stream, _) = listener.accept().await.unwrap();
            peer.write_all(&wire[..cut]).await.unwrap();
            peer.shutdown().await.unwrap();
            let result = accept_reverse_connection(
                inner.clone(),
                "default",
                ReverseAcceptor::Plain,
                stream,
                Duration::from_secs(5),
            )
            .await;
            assert!(
                result.is_err(),
                "accepted registration truncated at byte {cut}"
            );
            assert!(slot.snapshot().link.is_none());
            let mut reply = Vec::new();
            peer.read_to_end(&mut reply).await.unwrap();
            assert!(
                reply.is_empty(),
                "sent an ACK before complete registration at byte {cut}"
            );
        }
    }

    #[tokio::test]
    async fn registration_timeout_drops_partial_connection_without_ack_or_install() {
        let (_, wire) = registration_wire();
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let mut peer = TcpStream::connect(listener.local_addr().unwrap())
            .await
            .unwrap();
        let (stream, _) = listener.accept().await.unwrap();
        peer.write_all(&wire[..wire.len() - 1]).await.unwrap();
        let slot = crate::daemon_client::DaemonLinkSlot::default();
        let inner = Arc::new(ReverseTransportInner {
            targets: BTreeMap::from([(
                "reverse-target".into(),
                ReverseTarget {
                    listener: "default".into(),
                    mux_link: slot.clone(),
                    config: toml::from_str("base_url = \"reverse://reverse-target\"").unwrap(),
                    identity: crate::daemon_client::DaemonIdentityDirectory::default()
                        .target("reverse-target"),
                },
            )]),
            broker_id: "broker-test".into(),
        });
        assert!(
            accept_reverse_connection(
                inner,
                "default",
                ReverseAcceptor::Plain,
                stream,
                Duration::ZERO
            )
            .await
            .is_err()
        );
        assert!(slot.snapshot().link.is_none());
        let mut reply = Vec::new();
        peer.read_to_end(&mut reply).await.unwrap();
        assert!(reply.is_empty());
    }

    #[tokio::test]
    async fn reverse_ack_short_writes_keep_preface_length_and_tlv_in_order() {
        let ack = ReverseRegistrationAck {
            accepted: true,
            message: "accepted".into(),
        };
        let payload = value::encode(&ack, 0).unwrap();
        let expected = [
            protocol_preface().as_slice(),
            &(payload.len() as u32).to_be_bytes(),
            &payload,
        ]
        .concat();
        let (stream, mut peer) = tokio::io::duplex(1);
        let mut io: BoxIo = Box::new(stream);
        let mut sending = Box::pin(write_ack(&mut io, &ack));
        let mut received = Vec::new();
        for index in 0..expected.len() {
            let result = poll_once(sending.as_mut());
            if index + 1 == expected.len() {
                assert!(matches!(result, Poll::Ready(Ok(()))));
            } else {
                assert!(result.is_pending());
            }
            received.push(peer.read_u8().await.unwrap());
        }
        assert_eq!(received, expected);
    }
}
