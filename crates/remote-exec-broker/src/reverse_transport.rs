use std::collections::{BTreeMap, VecDeque};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use anyhow::Context as _;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, REVERSE_PROTOCOL_MAGIC, REVERSE_PROTOCOL_VERSION,
    ReverseConnectionProtocol, ReverseRegistration, ReverseRegistrationAck,
};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Mutex, Notify, Semaphore};
use tokio_util::sync::CancellationToken;

use crate::config::{BrokerConfig, ReverseListenerConfig, ReverseTransport};

pub(crate) trait ReverseIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> ReverseIo for T where T: AsyncRead + AsyncWrite + Unpin + Send {}
type BoxIo = Box<dyn ReverseIo>;

struct ReverseLane {
    io: BoxIo,
    daemon_instance_id: String,
}

const MAX_RETIRED_DAEMON_INSTANCES: usize = 64;

struct LanePoolState {
    lanes: VecDeque<ReverseLane>,
    active_daemon_instance_id: Option<String>,
    retired_daemon_instance_ids: VecDeque<String>,
}

enum LaneInsertOutcome {
    Added,
    Replaced {
        previous_daemon_instance_id: String,
        dropped_lanes: usize,
    },
}

struct LanePool {
    state: Mutex<LanePoolState>,
    notify: Notify,
    closed: AtomicBool,
}

impl LanePool {
    fn new() -> Self {
        Self {
            state: Mutex::new(LanePoolState {
                lanes: VecDeque::new(),
                active_daemon_instance_id: None,
                retired_daemon_instance_ids: VecDeque::new(),
            }),
            notify: Notify::new(),
            closed: AtomicBool::new(false),
        }
    }

    async fn insert(&self, lane: ReverseLane) -> anyhow::Result<LaneInsertOutcome> {
        anyhow::ensure!(
            !self.closed.load(Ordering::Acquire),
            "reverse lane pool is closed"
        );
        let mut state = self.state.lock().await;
        anyhow::ensure!(
            !state
                .retired_daemon_instance_ids
                .contains(&lane.daemon_instance_id),
            "reverse lane belongs to a retired daemon instance"
        );
        let outcome = match state.active_daemon_instance_id.as_deref() {
            Some(active_daemon_instance_id)
                if active_daemon_instance_id != lane.daemon_instance_id =>
            {
                let previous_daemon_instance_id = active_daemon_instance_id.to_string();
                let dropped_lanes = state.lanes.len();
                state.lanes.clear();
                state
                    .retired_daemon_instance_ids
                    .push_back(previous_daemon_instance_id.clone());
                if state.retired_daemon_instance_ids.len() > MAX_RETIRED_DAEMON_INSTANCES {
                    state.retired_daemon_instance_ids.pop_front();
                }
                state.active_daemon_instance_id = Some(lane.daemon_instance_id.clone());
                LaneInsertOutcome::Replaced {
                    previous_daemon_instance_id,
                    dropped_lanes,
                }
            }
            Some(_) => LaneInsertOutcome::Added,
            None => {
                state.active_daemon_instance_id = Some(lane.daemon_instance_id.clone());
                LaneInsertOutcome::Added
            }
        };
        state.lanes.push_back(lane);
        drop(state);
        self.notify.notify_one();
        Ok(outcome)
    }

    async fn reset_idle_connections(&self) -> usize {
        let mut state = self.state.lock().await;
        let dropped_lanes = state.lanes.len();
        state.lanes.clear();
        dropped_lanes
    }

    async fn take(&self, timeout: Duration) -> anyhow::Result<ReverseLane> {
        tokio::time::timeout(timeout, async {
            loop {
                // Create and enable the notification future BEFORE checking the
                // queue.  This ensures any notify_one() that fires between the
                // check and the await is captured rather than lost to another
                // waiter.
                let notified = self.notify.notified();
                tokio::pin!(notified);
                notified.as_mut().enable();
                if let Some(lane) = self.state.lock().await.lanes.pop_front() {
                    return Ok(lane);
                }
                anyhow::ensure!(
                    !self.closed.load(Ordering::Acquire),
                    "reverse lane pool is closed"
                );
                notified.await;
            }
        })
        .await
        .context("timed out waiting for an available reverse lane")?
    }

    fn close(&self) {
        self.closed.store(true, Ordering::Release);
        self.notify.notify_waiters();
    }
}

struct ReverseTarget {
    pool: Arc<LanePool>,
    mux_link: crate::daemon_client::DaemonLinkSlot,
    bearer_token: Option<String>,
    base_url: String,
}

struct ReverseTransportInner {
    targets: BTreeMap<String, ReverseTarget>,
    broker_id: String,
    cancel: CancellationToken,
}

#[derive(Clone)]
pub(crate) struct ReverseTransportManager {
    inner: Arc<ReverseTransportInner>,
}

#[derive(Clone)]
pub(crate) struct ReverseTargetConnection {
    base_url: String,
    pool: Arc<LanePool>,
    mux_link: crate::daemon_client::DaemonLinkSlot,
}

impl ReverseTargetConnection {
    pub(crate) fn base_url(&self) -> &str {
        &self.base_url
    }

    pub(crate) fn mux_link(&self) -> crate::daemon_client::DaemonLinkSlot {
        self.mux_link.clone()
    }

    pub(crate) async fn reset_idle_connections(&self) -> usize {
        self.pool.reset_idle_connections().await
    }
}

impl Drop for ReverseTransportInner {
    fn drop(&mut self) {
        self.cancel.cancel();
        for target in self.targets.values() {
            target.pool.close();
        }
    }
}

impl ReverseTransportManager {
    pub(crate) async fn start(config: &BrokerConfig) -> anyhow::Result<Option<Self>> {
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

        for (name, target_config) in reverse_targets {
            let pool = Arc::new(LanePool::new());
            let mux_link = Arc::new(std::sync::RwLock::new(None));
            let listener = TcpListener::bind("127.0.0.1:0").await?;
            let addr = listener.local_addr()?;
            let lane_timeout = Duration::from_millis(listener_config.lane_wait_timeout_ms);
            let key = name.clone();
            tokio::spawn(serve_bridge(
                key.clone(),
                listener,
                pool.clone(),
                lane_timeout,
                cancel.clone(),
            ));
            targets.insert(
                key,
                ReverseTarget {
                    pool,
                    mux_link,
                    // One-time setup: clone the bearer token from config for runtime auth checks.
                    bearer_token: target_config
                        .http_auth
                        .as_ref()
                        .map(|auth| auth.bearer_token.clone()),
                    base_url: format!("http://{addr}"),
                },
            );
        }

        let inner = Arc::new(ReverseTransportInner {
            targets,
            broker_id: config.broker_id.clone(),
            cancel,
        });
        let manager = Self { inner };
        manager.spawn_acceptor(listener_config).await?;
        Ok(Some(manager))
    }

    pub(crate) fn target_connection(&self, target: &str) -> Option<ReverseTargetConnection> {
        self.inner
            .targets
            .get(target)
            .map(|target| ReverseTargetConnection {
                base_url: target.base_url.clone(),
                pool: target.pool.clone(),
                mux_link: target.mux_link.clone(),
            })
    }

    async fn spawn_acceptor(&self, config: ReverseListenerConfig) -> anyhow::Result<()> {
        let listener = TcpListener::bind(config.listen).await?;
        let local_addr = listener.local_addr()?;
        tracing::info!(listen = %local_addr, transport = ?config.transport, "broker reverse listener bound");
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
                        tracing::warn!(peer = %peer, "rejecting reverse lane: connection limit reached");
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
                    if let Err(err) = accept_reverse_lane(inner, acceptor, stream, timeout).await {
                        tracing::warn!(peer = %peer, error = %err, "reverse lane registration failed");
                    }
                });
            }
        });
        Ok(())
    }
}

async fn serve_bridge(
    target: String,
    listener: TcpListener,
    pool: Arc<LanePool>,
    lane_timeout: Duration,
    cancel: CancellationToken,
) {
    loop {
        let accepted = tokio::select! {
            _ = cancel.cancelled() => break,
            accepted = listener.accept() => accepted,
        };
        let (mut local, _) = match accepted {
            Ok(value) => value,
            Err(err) => {
                tracing::warn!(target = %target, error = %err, "reverse bridge accept failed");
                continue;
            }
        };
        let pool = pool.clone();
        let target = target.clone();
        tokio::spawn(async move {
            match pool.take(lane_timeout).await {
                Ok(mut lane) => {
                    tracing::debug!(target = %target, daemon_instance_id = %lane.daemon_instance_id, "paired reverse lane");
                    if let Err(err) = tokio::io::copy_bidirectional(&mut local, &mut lane.io).await
                    {
                        tracing::debug!(target = %target, error = %err, "reverse bridge connection ended with error");
                    }
                }
                Err(err) => {
                    tracing::warn!(target = %target, error = %err, "reverse bridge could not acquire lane")
                }
            }
        });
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

async fn accept_reverse_lane(
    inner: Arc<ReverseTransportInner>,
    acceptor: ReverseAcceptor,
    stream: TcpStream,
    timeout: Duration,
) -> anyhow::Result<()> {
    let (mut io, authenticated_target): (BoxIo, Option<String>) = match acceptor {
        ReverseAcceptor::Plain => (Box::new(stream), None),
        #[cfg(feature = "broker-tls")]
        ReverseAcceptor::Tls(acceptor) => {
            let tls = tokio::time::timeout(timeout, acceptor.accept(stream))
                .await
                .context("timed out waiting for reverse TLS handshake")??;
            let target = reverse_tls_client_common_name(&tls)?;
            (Box::new(tls), Some(target))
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
        .context("reverse lane registered an unknown target")?;
    if let Some(authenticated_target) = authenticated_target {
        anyhow::ensure!(
            authenticated_target == registration.target,
            "reverse TLS client certificate identity does not match registered target"
        );
    }
    anyhow::ensure!(
        target.bearer_token == registration.bearer_token,
        "reverse lane authentication failed"
    );
    write_ack(
        &mut io,
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".to_string(),
        },
    )
    .await?;
    if registration.protocol == ReverseConnectionProtocol::Mux {
        let io: remote_exec_mux::BoxedIo = Box::new(io);
        let link =
            crate::daemon_link::DaemonLink::connect_io(&registration.target, io, &inner.broker_id)
                .await?;
        *target
            .mux_link
            .write()
            .expect("reverse mux link lock poisoned") = Some(Arc::new(link));
        tracing::info!(target = %registration.target, "reverse mux connection established");
        return Ok(());
    }
    let outcome = target
        .pool
        .insert(ReverseLane {
            io,
            daemon_instance_id: registration.daemon_instance_id.clone(),
        })
        .await?;
    if let LaneInsertOutcome::Replaced {
        previous_daemon_instance_id,
        dropped_lanes,
    } = outcome
    {
        tracing::info!(
            target = %registration.target,
            previous_daemon_instance_id,
            daemon_instance_id = %registration.daemon_instance_id,
            dropped_lanes,
            "replaced reverse daemon instance"
        );
    }
    Ok(())
}

#[cfg(feature = "broker-tls")]
fn reverse_tls_client_common_name(
    stream: &tokio_rustls::server::TlsStream<TcpStream>,
) -> anyhow::Result<String> {
    use x509_parser::prelude::FromDer;

    let cert = stream
        .get_ref()
        .1
        .peer_certificates()
        .and_then(|certs| certs.first())
        .context("reverse TLS client did not present a certificate")?;
    let (_, parsed) = x509_parser::certificate::X509Certificate::from_der(cert.as_ref())
        .map_err(|err| anyhow::anyhow!("parsing reverse TLS client certificate: {err}"))?;
    parsed
        .subject()
        .iter_common_name()
        .next()
        .context("reverse TLS client certificate is missing a common name")?
        .as_str()
        .map(str::to_string)
        .map_err(anyhow::Error::from)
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{TargetConfig, TargetTimeoutConfig};

    fn lane(daemon_instance_id: &str) -> ReverseLane {
        let (io, _) = tokio::io::duplex(64);
        ReverseLane {
            io: Box::new(io),
            daemon_instance_id: daemon_instance_id.to_string(),
        }
    }

    #[tokio::test]
    async fn new_daemon_instance_replaces_queued_lanes() {
        let pool = LanePool::new();
        pool.insert(lane("old-instance")).await.unwrap();
        pool.insert(lane("old-instance")).await.unwrap();
        pool.insert(lane("new-instance")).await.unwrap();

        let lane = pool.take(Duration::from_millis(10)).await.unwrap();
        assert_eq!(lane.daemon_instance_id, "new-instance");
    }

    #[tokio::test]
    async fn retired_daemon_instance_cannot_reclaim_pool() {
        let pool = LanePool::new();
        pool.insert(lane("old-instance")).await.unwrap();
        pool.insert(lane("new-instance")).await.unwrap();

        let err = match pool.insert(lane("old-instance")).await {
            Ok(_) => panic!("retired daemon instance should be rejected"),
            Err(err) => err,
        };
        assert!(
            err.to_string().contains("retired daemon instance"),
            "unexpected error: {err:#}"
        );
        let lane = pool.take(Duration::from_millis(10)).await.unwrap();
        assert_eq!(lane.daemon_instance_id, "new-instance");
    }

    #[tokio::test]
    async fn connection_reset_drops_queued_but_preserves_checked_out_lanes() {
        let pool = LanePool::new();
        let (active_io, mut active_peer) = tokio::io::duplex(64);
        pool.insert(ReverseLane {
            io: Box::new(active_io),
            daemon_instance_id: "instance".to_string(),
        })
        .await
        .unwrap();
        pool.insert(lane("instance")).await.unwrap();
        let mut checked_out = pool.take(Duration::from_millis(10)).await.unwrap();

        assert_eq!(pool.reset_idle_connections().await, 1);
        assert!(
            pool.take(Duration::from_millis(10)).await.is_err(),
            "queued lanes should be discarded after reset"
        );
        active_peer.write_all(b"ok").await.unwrap();
        let mut received = [0u8; 2];
        checked_out.io.read_exact(&mut received).await.unwrap();
        assert_eq!(&received, b"ok");
    }

    #[tokio::test]
    async fn reverse_mux_waits_for_welcome_without_using_http() {
        use remote_exec_mux::{read_hello, start_server, write_welcome};
        use remote_exec_proto::rpc::{ExecStartRequest, ExecWriteRequest};
        use remote_exec_proto::wire_contract::{InstanceId, Welcome};

        let pool = Arc::new(LanePool::new());
        pool.insert(lane("instance")).await.unwrap();
        let mux_link = Arc::new(std::sync::RwLock::new(None));
        let inner = Arc::new(ReverseTransportInner {
            targets: BTreeMap::from([(
                "reverse-target".to_string(),
                ReverseTarget {
                    pool: pool.clone(),
                    mux_link: mux_link.clone(),
                    bearer_token: None,
                    base_url: "http://127.0.0.1:9".to_string(),
                },
            )]),
            broker_id: "broker".to_string(),
            cancel: CancellationToken::new(),
        });
        let config: TargetConfig = toml::from_str("base_url = 'reverse://'\nmux = true").unwrap();
        let client = crate::daemon_client::DaemonClient::new(
            "reverse-target",
            &config,
            Some(ReverseTargetConnection {
                base_url: "http://127.0.0.1:9".to_string(),
                pool: pool.clone(),
                mux_link: mux_link.clone(),
            }),
            "broker",
        )
        .await
        .unwrap();

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let registration = tokio::spawn(async move {
            let (stream, _) = listener.accept().await.unwrap();
            accept_reverse_lane(
                inner,
                ReverseAcceptor::Plain,
                stream,
                Duration::from_secs(5),
            )
            .await
        });
        let mut daemon = TcpStream::connect(addr).await.unwrap();
        let payload = serde_json::to_vec(&ReverseRegistration::new_mux(
            "reverse-target".to_string(),
            "instance".to_string(),
            None,
        ))
        .unwrap();
        daemon.write_all(REVERSE_PROTOCOL_MAGIC).await.unwrap();
        daemon.write_u32(payload.len() as u32).await.unwrap();
        daemon.write_all(&payload).await.unwrap();
        let mut magic = [0; REVERSE_PROTOCOL_MAGIC.len()];
        daemon.read_exact(&mut magic).await.unwrap();
        assert_eq!(&magic, REVERSE_PROTOCOL_MAGIC);
        let length = daemon.read_u32().await.unwrap();
        let mut payload = vec![0; length as usize];
        daemon.read_exact(&mut payload).await.unwrap();
        assert!(
            serde_json::from_slice::<ReverseRegistrationAck>(&payload)
                .unwrap()
                .accepted
        );

        let (daemon_mux, mut inbound, _) = start_server(Box::new(daemon), yamux::Config::default());
        let mut control = tokio::time::timeout(Duration::from_secs(5), inbound.recv())
            .await
            .unwrap()
            .unwrap();
        let hello = read_hello(&mut control).await.unwrap();
        assert_eq!(hello.broker_id, "broker");
        assert!(client.daemon_link().is_none());

        // The HTTP lane exists, but a mux target must stay unavailable until
        // Welcome has arrived instead of probing or executing over HTTP.
        let info = client.target_info().await.unwrap_err();
        assert!(
            info.to_string().contains("mux connection is reconnecting"),
            "{info}"
        );
        let start = client
            .exec_start(&ExecStartRequest {
                cmd: "echo should-not-run".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(1),
                max_output_tokens: None,
                login: None,
            })
            .await
            .unwrap_err();
        assert!(
            start.to_string().contains("mux connection is reconnecting"),
            "{start}"
        );
        let write = client
            .exec_write(&ExecWriteRequest {
                daemon_session_id: "session".to_string(),
                chars: String::new(),
                yield_time_ms: Some(1),
                max_output_tokens: None,
                pty_size: None,
            })
            .await
            .unwrap_err();
        assert!(
            write.to_string().contains("mux connection is reconnecting"),
            "{write}"
        );
        assert_eq!(pool.state.lock().await.lanes.len(), 1);

        write_welcome(
            &mut control,
            &Welcome {
                protocol_version: remote_exec_proto::generated::contract::PROTOCOL_VERSION,
                daemon_id: "reverse-target".to_string(),
                instance_id: InstanceId([7; 16]),
                connection_id: "connection".to_string(),
                capabilities: vec!["rpc".to_string()],
                max_sessions: 8,
                max_forward_streams: 8,
                max_streams_per_forward: 4,
                max_forward_queued_bytes: 1024,
            },
        )
        .await
        .unwrap();
        tokio::time::timeout(Duration::from_secs(5), registration)
            .await
            .expect("delayed Welcome must wake the broker")
            .unwrap()
            .unwrap();
        assert!(client.daemon_link().is_some());
        let mut state = client.daemon_link().unwrap().state();
        drop(control);
        drop(daemon_mux);
        tokio::time::timeout(Duration::from_secs(5), async {
            while !matches!(
                &*state.borrow_and_update(),
                remote_exec_mux::MuxState::Closed(_)
            ) {
                state.changed().await.unwrap();
            }
        })
        .await
        .expect("closed reverse mux must be observed");
        assert!(client.daemon_link().is_none());
        let health = client.health().await.unwrap_err();
        assert!(
            health
                .to_string()
                .contains("mux connection is reconnecting"),
            "{health}"
        );
    }

    #[tokio::test]
    async fn reverse_connection_reset_requires_consecutive_timeouts() {
        let pool = Arc::new(LanePool::new());
        pool.insert(lane("instance")).await.unwrap();
        pool.insert(lane("instance")).await.unwrap();
        let _checked_out = pool.take(Duration::from_millis(10)).await.unwrap();
        let reverse_connection = ReverseTargetConnection {
            base_url: "http://127.0.0.1:9".to_string(),
            pool: pool.clone(),
            mux_link: Arc::new(std::sync::RwLock::new(None)),
        };
        let client = crate::daemon_client::DaemonClient::new(
            "reverse-target",
            &TargetConfig {
                base_url: "reverse://".to_string(),
                http_auth: None,
                timeouts: TargetTimeoutConfig::default(),
                ca_pem: None,
                client_cert_pem: None,
                client_key_pem: None,
                allow_insecure_http: false,
                skip_server_name_verification: false,
                pinned_server_cert_pem: None,
                expected_daemon_name: Some("reverse-target".to_string()),
                mux: false,
            },
            Some(reverse_connection),
            "broker",
        )
        .await
        .unwrap();

        let first = client
            .recover_connection_after_timeout("test request", None)
            .await;
        assert!(first.contains("connection was retained"));

        let second = client
            .recover_connection_after_timeout("test request", None)
            .await;
        assert!(second.contains("connection was reset"));
        assert!(
            pool.take(Duration::from_millis(10)).await.is_err(),
            "queued reverse lanes should be discarded after escalation"
        );
    }
}
