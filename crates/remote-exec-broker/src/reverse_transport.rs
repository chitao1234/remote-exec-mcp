use std::collections::{BTreeMap, BTreeSet};
use std::net::SocketAddr;
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use anyhow::Context as _;
use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::identity::PeerAuthentication;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, ReverseRegistration, ReverseRegistrationAck,
};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, ReadBuf};
use tokio::net::TcpListener;
#[cfg(test)]
use tokio::net::TcpStream;
use tokio::sync::Semaphore;
use tokio_util::sync::CancellationToken;

use crate::config::{BrokerConfig, ReverseListenerConfig, ReverseTransport, TargetTimeoutConfig};
use crate::daemon_client::DaemonClient;
use crate::target::{TargetBackend, TargetHandle, TargetRoutes};

type BoxIo = remote_exec_mux::BoxedIo;

struct ReverseTarget {
    listener: String,
    config: crate::config::TargetConfig,
    identity: crate::daemon_client::TargetIdentityBinding,
}

#[derive(Default)]
struct ReverseTransportInner {
    targets: BTreeMap<String, ReverseTarget>,
    broker_id: String,
    routes: Arc<TargetRoutes>,
    static_names: BTreeSet<String>,
    static_daemon_ids: BTreeSet<String>,
    liveness: crate::config::LivenessConfig,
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
    max_connections: u32,
}

pub(crate) struct BoundReverseListener {
    name: Arc<str>,
    local_addr: SocketAddr,
    socket: TcpListener,
    acceptor: ReverseAcceptor,
    registration_timeout: Duration,
    max_connections: u32,
    dynamic_registration: Option<ReverseTransport>,
}

impl BoundReverseListener {
    async fn prepare(
        name: &str,
        config: &ReverseListenerConfig,
        socket: TcpListener,
        broker_id: &str,
    ) -> anyhow::Result<Self> {
        let acceptor = build_acceptor(config, broker_id)
            .await
            .with_context(|| format!("setting up reverse listener `{name}`"))?;
        Ok(Self {
            name: Arc::from(name),
            local_addr: socket.local_addr()?,
            socket,
            acceptor,
            registration_timeout: Duration::from_millis(config.registration_timeout_ms),
            max_connections: u32::try_from(config.max_connections)
                .context("reverse listener max_connections exceeds u32")?,
            dynamic_registration: config.dynamic_registration.then_some(config.transport),
        })
    }
}

struct AdmittedIo<T> {
    inner: T,
    _permit: tokio::sync::OwnedSemaphorePermit,
}
impl<T: AsyncRead + Unpin> AsyncRead for AdmittedIo<T> {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.inner).poll_read(cx, buf)
    }
}
impl<T: AsyncWrite + Unpin> AsyncWrite for AdmittedIo<T> {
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

impl ReverseTransportManager {
    pub(crate) async fn prepare_listeners(
        configs: BTreeMap<&str, &ReverseListenerConfig>,
        broker_id: &str,
        has_static_routes: bool,
    ) -> anyhow::Result<Vec<BoundReverseListener>> {
        if !has_static_routes
            && !configs
                .values()
                .any(|listener| listener.dynamic_registration)
        {
            return Ok(Vec::new());
        }
        let mut listeners = Vec::with_capacity(configs.len());
        for (name, listener) in configs {
            let socket = TcpListener::bind(listener.listen).await.with_context(|| {
                format!("binding reverse listener `{name}` at {}", listener.listen)
            })?;
            listeners.push(BoundReverseListener::prepare(name, listener, socket, broker_id).await?);
        }
        Ok(listeners)
    }

    pub(crate) fn start_on_listeners(
        config: &BrokerConfig,
        broker_id: &str,
        bindings: &BTreeMap<String, crate::daemon_client::TargetIdentityBinding>,
        routes: BTreeMap<&str, &str>,
        listeners: Vec<BoundReverseListener>,
        target_routes: Arc<TargetRoutes>,
    ) -> Self {
        let mut targets = BTreeMap::new();
        for (name, listener) in routes {
            targets.insert(
                name.to_owned(),
                ReverseTarget {
                    listener: listener.to_owned(),
                    config: config.targets[name].clone(),
                    identity: bindings[name].clone(),
                },
            );
        }

        let inner = Arc::new(ReverseTransportInner {
            targets,
            broker_id: broker_id.to_string(),
            routes: target_routes,
            static_names: config.targets.keys().cloned().collect(),
            static_daemon_ids: config
                .targets
                .values()
                .filter_map(|target| target.expected_daemon_id.clone())
                .collect(),
            liveness: config.liveness,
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
        let mut links: Vec<_> = self
            .inner
            .targets
            .values()
            .filter_map(|target| target.identity.slot().close_current())
            .collect();
        links.extend(self.inner.routes.snapshot().values().filter_map(|target| {
            target.dynamic_reverse()?;
            target
                .backend()
                .remote_client()?
                .identity()
                .slot()
                .close_current()
        }));
        for link in links {
            link.wait_closed().await;
        }
        while let Some(listener) = listeners.last() {
            listener.wait_transports_released().await;
            listeners.pop();
        }
    }
}

impl ReverseListenerTask {
    async fn wait_transports_released(&self) {
        // Cancelled candidate futures may have requested driver shutdown while
        // their AdmittedIo is still owned by that driver. The same admission
        // permits are the actual transport-lifetime completion barrier.
        let _all_permits = self
            .admission
            .clone()
            .acquire_many_owned(self.max_connections)
            .await;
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
            dynamic_registration,
        } = self;
        tracing::info!(
            listener = %name,
            listen = %local_addr,
            transport = acceptor.transport(),
            "broker reverse listener bound"
        );
        let inner = Arc::downgrade(inner);
        let admission = Arc::new(Semaphore::new(max_connections as usize));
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
                            inner: stream,
                            _permit: permit,
                        };
                        let (io, authentication, leaf_der) = match acceptor {
                            ReverseAcceptor::Plain => (
                                Box::new(stream) as BoxIo,
                                PeerAuthentication::Plaintext,
                                Vec::new(),
                            ),
                            #[cfg(feature = "broker-tls")]
                            ReverseAcceptor::Tls(acceptor) => {
                                let stream = acceptor.accept(stream).await?;
                                let (authentication, leaf_der) = reverse_tls_client_identity(&stream)?;
                                (Box::new(stream) as BoxIo, authentication, leaf_der)
                            }
                        };
                        accept_reverse_io(&inner, &name, io, authentication, &leaf_der, deadline, dynamic_registration).await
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

async fn build_acceptor(
    config: &ReverseListenerConfig,
    broker_id: &str,
) -> anyhow::Result<ReverseAcceptor> {
    match config.transport {
        ReverseTransport::Http => Ok(ReverseAcceptor::Plain),
        ReverseTransport::Tls => build_tls_acceptor(config, broker_id).await,
    }
}

#[cfg(feature = "broker-tls")]
async fn build_tls_acceptor(
    config: &ReverseListenerConfig,
    broker_id: &str,
) -> anyhow::Result<ReverseAcceptor> {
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
    let certs = crate::broker_tls::load_certs(&cert_pem)?;
    let certificate_id = remote_exec_pki::required_principal_id(
        certs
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
    let key = crate::broker_tls::load_key(&key_pem)?;
    let roots = crate::broker_tls::load_roots(&ca_pem)?;
    let verifier = WebPkiClientVerifier::builder(Arc::new(roots)).build()?;
    let server = rustls::ServerConfig::builder()
        .with_client_cert_verifier(verifier)
        .with_single_cert(certs, key)?;
    Ok(ReverseAcceptor::Tls(tokio_rustls::TlsAcceptor::from(
        Arc::new(server),
    )))
}

#[cfg(not(feature = "broker-tls"))]
async fn build_tls_acceptor(_: &ReverseListenerConfig, _: &str) -> anyhow::Result<ReverseAcceptor> {
    anyhow::bail!("TLS reverse listener requires the remote-exec-broker `broker-tls` feature")
}

async fn accept_reverse_io(
    inner: &ReverseTransportInner,
    listener: &str,
    mut io: BoxIo,
    authentication: PeerAuthentication,
    leaf_der: &[u8],
    deadline: tokio::time::Instant,
    dynamic_transport: Option<ReverseTransport>,
) -> anyhow::Result<()> {
    let registration = read_registration(&mut io).await?;
    let route = &registration.target;
    let configured = inner.targets.get(route);
    let pending = if let Some(target) = configured {
        check_static_admission(target, route, listener, &authentication, leaf_der).await?;
        None
    } else {
        let transport =
            dynamic_transport.context("reverse connection registered an unknown target")?;
        anyhow::ensure!(
            !inner.static_names.contains(route) && route != crate::local::TARGET_NAME,
            "reverse route `{route}` is reserved for a configured target"
        );
        anyhow::ensure!(
            !route.is_empty()
                && route.trim() == route
                && !route.contains([':', '/', '\\'])
                && !route.chars().any(char::is_control),
            "invalid dynamic reverse route"
        );
        Some((transport, inner.routes.reserve_dynamic(route, transport)?))
    };
    write_ack(
        &mut io,
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".to_string(),
        },
    )
    .await?;
    let link = crate::daemon_link::DaemonLink::connect_authenticated_io_until(
        route,
        io,
        &inner.broker_id,
        deadline,
        authentication,
    )
    .await?;
    if let Some((transport, pending)) = pending {
        anyhow::ensure!(
            registration.daemon_instance_id == link.info().daemon_instance_id,
            "reverse registration instance differs from Welcome"
        );
        anyhow::ensure!(
            !inner.static_daemon_ids.contains(link.daemon_id()),
            "daemon identity `{}` is reserved for a configured target",
            link.daemon_id(),
        );
        if let Some(target) = &pending.existing {
            link.initialize_metadata(route, None, target.expected_daemon_id())?;
            target
                .backend()
                .remote_client()
                .expect("dynamic reverse target has a remote client")
                .identity()
                .activate(link)
                .await?;
        } else {
            let identity = inner
                .routes
                .identities
                .target_with_transport(route, Some(transport));
            let timeouts = TargetTimeoutConfig::default();
            let client = DaemonClient::new_reverse(
                route.clone(),
                timeouts.request_timeout(),
                timeouts.connect_timeout() + timeouts.startup_probe_timeout(),
                inner.liveness,
                identity.clone(),
            );
            let daemon_id = link.daemon_id().to_owned();
            let handle = TargetHandle::unavailable(TargetBackend::remote(client), Some(daemon_id));
            identity
                .activate_and_publish(link, || pending.publish(handle))
                .await?;
        }
    } else if let Some(target) = configured {
        link.initialize(route, &target.config).await?;
        target.identity.activate(link).await?;
    }
    tracing::info!(%listener, target = %route, "reverse mux connection established");
    Ok(())
}

async fn check_static_admission(
    target: &ReverseTarget,
    route: &str,
    listener: &str,
    authentication: &PeerAuthentication,
    leaf_der: &[u8],
) -> anyhow::Result<()> {
    anyhow::ensure!(
        target.listener == listener,
        "reverse target `{route}` is assigned to listener `{}`",
        target.listener
    );
    if let PeerAuthentication::MutualTls { peer_id } = authentication {
        if let Some(expected) = &target.config.expected_daemon_id {
            anyhow::ensure!(
                peer_id == expected,
                "reverse TLS daemon principal `{peer_id}` does not match expected `{expected}`"
            );
        }
        #[cfg(feature = "broker-tls")]
        if let Some(path) = &target.config.pinned_server_cert_pem {
            let pins = crate::broker_tls::load_certs(&tokio::fs::read(path).await?)?;
            anyhow::ensure!(
                !pins.is_empty(),
                "pinned_server_cert_pem must contain at least one certificate"
            );
            anyhow::ensure!(
                pins.iter().any(|pin| pin.as_ref() == leaf_der),
                "pinned reverse daemon certificate mismatch"
            );
        }
    } else {
        anyhow::ensure!(
            target.config.pinned_server_cert_pem.is_none(),
            "certificate pins require a TLS reverse listener"
        );
    }
    #[cfg(not(feature = "broker-tls"))]
    let _ = leaf_der;
    Ok(())
}

#[cfg(feature = "broker-tls")]
fn reverse_tls_client_identity<S>(
    stream: &tokio_rustls::server::TlsStream<S>,
) -> anyhow::Result<(PeerAuthentication, Vec<u8>)> {
    let cert = stream
        .get_ref()
        .1
        .peer_certificates()
        .and_then(|certs| certs.first())
        .context("reverse TLS client did not present a certificate")?;
    let daemon_id = remote_exec_pki::required_principal_id(
        cert.as_ref(),
        remote_exec_pki::Principal::Daemon(String::new()),
        "reverse client",
    )?;
    Ok((
        PeerAuthentication::MutualTls { peer_id: daemon_id },
        cert.as_ref().to_vec(),
    ))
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
    async fn dynamic_route_is_published_after_activation_and_holds_admission_until_closed() {
        use remote_exec_proto::generated::contract::{MIN_PROTOCOL_MINOR, MessageKind};
        use remote_exec_proto::wire_contract::{Activate, Activated, InstanceId, Welcome};
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let config: BrokerConfig = toml::from_str(&format!(
            "[reverse]\nlisten = \"{addr}\"\ntransport = \"http\"\nallow_insecure_http = true\ndynamic_registration = true\nregistration_timeout_ms = 5000\nmax_connections = 1\n"
        )).unwrap();
        let configs = config.reverse_listener_configs().unwrap();
        let routes = config.reverse_routes(&configs).unwrap();
        let listener =
            BoundReverseListener::prepare("default", configs["default"], listener, "broker")
                .await
                .unwrap();
        let manager = ReverseTransportManager::start_on_listeners(
            &config,
            "broker",
            &BTreeMap::new(),
            routes,
            vec![listener],
            Default::default(),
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
        assert!(manager.inner.routes.get("reverse-target").is_none());
        let mut changes = manager.inner.routes.identities.subscribe();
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
        tokio::time::timeout(Duration::from_secs(1), changes.changed())
            .await
            .expect("activation must publish the dynamic route")
            .unwrap();
        let target = manager.inner.routes.get("reverse-target").unwrap();
        assert!(target.daemon_link().is_some());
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
        let daemon_id = target.cached_daemon_info().unwrap().daemon_id.clone();
        let cutoff = tokio::time::Instant::now();
        manager
            .inner
            .routes
            .expire_dynamic(&[(ReverseTransport::Http, daemon_id)].into(), cutoff);
        assert!(manager.inner.routes.get("reverse-target").is_some());
        manager
            .inner
            .routes
            .expire_dynamic(&Default::default(), cutoff);
        assert!(manager.inner.routes.get("reverse-target").is_none());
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
        let registration = ReverseRegistration::new(
            "reverse-target".into(),
            "inst_01010101010101010101010101010101".into(),
        );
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
        let identity =
            crate::daemon_client::DaemonIdentityDirectory::default().target("reverse-target");
        let slot = identity.slot();
        let config = toml::from_str("base_url = \"reverse://reverse-target\"").unwrap();
        let inner = Arc::new(ReverseTransportInner {
            targets: BTreeMap::from([(
                "reverse-target".into(),
                ReverseTarget {
                    listener: "default".into(),
                    config,
                    identity,
                },
            )]),
            broker_id: "broker-test".into(),
            ..Default::default()
        });
        for cut in 0..wire.len() {
            let mut peer = TcpStream::connect(listener.local_addr().unwrap())
                .await
                .unwrap();
            let (stream, _) = listener.accept().await.unwrap();
            peer.write_all(&wire[..cut]).await.unwrap();
            peer.shutdown().await.unwrap();
            let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
            let result = tokio::time::timeout_at(
                deadline,
                accept_reverse_io(
                    &inner,
                    "default",
                    Box::new(stream),
                    PeerAuthentication::Plaintext,
                    &[],
                    deadline,
                    None,
                ),
            )
            .await
            .unwrap();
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
        let identity =
            crate::daemon_client::DaemonIdentityDirectory::default().target("reverse-target");
        let slot = identity.slot();
        let inner = Arc::new(ReverseTransportInner {
            targets: BTreeMap::from([(
                "reverse-target".into(),
                ReverseTarget {
                    listener: "default".into(),
                    config: toml::from_str("base_url = \"reverse://reverse-target\"").unwrap(),
                    identity,
                },
            )]),
            broker_id: "broker-test".into(),
            ..Default::default()
        });
        let deadline = tokio::time::Instant::now();
        assert!(
            tokio::time::timeout_at(
                deadline,
                accept_reverse_io(
                    &inner,
                    "default",
                    Box::new(stream),
                    PeerAuthentication::Plaintext,
                    &[],
                    deadline,
                    None,
                ),
            )
            .await
            .is_err()
        );
        assert!(slot.snapshot().link.is_none());
        let mut reply = Vec::new();
        let read_result = peer.read_to_end(&mut reply).await;
        assert!(reply.is_empty());
        assert!(
            read_result.is_ok()
                || read_result
                    .is_err_and(|error| { error.kind() == std::io::ErrorKind::ConnectionReset })
        );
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
