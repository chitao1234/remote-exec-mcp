//! Daemon-side yamux forwarding.

use std::collections::HashMap;
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};

use remote_exec_mux::{MuxHandle, MuxStream, read_frame, write_frame, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::system_error;
use remote_exec_proto::wire_contract::{
    DatagramHeader, ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::net::{TcpListener, TcpStream, UdpSocket, lookup_host};
use tokio::sync::Mutex;
use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

pub(crate) struct ForwardRuntimeLimits {
    pub(crate) connect_timeout: std::time::Duration,
    pub(crate) max_active_tcp_streams: usize,
    pub(crate) max_udp_peers: usize,
}

pub(crate) struct ForwardManager {
    handle: Arc<MuxHandle>,
    shutdown: CancellationToken,
    connection_id: String,
    broker_id: String,
    ownership: crate::ownership::Ownership,
    registry: Arc<ForwardRegistry>,
    connect_timeout: std::time::Duration,
    max_active_tcp_streams: usize,
    max_udp_peers: usize,
}

/// Forward state retained across broker connections for a short grace window.
pub(crate) struct ForwardRegistry {
    entries: Mutex<HashMap<(String, String, bool), RetainedForward>>,
    ownership: crate::ownership::Ownership,
    grace: std::time::Duration,
}

struct RetainedForward {
    broker_id: String,
    connection_id: String,
    role: ForwardRole,
    protocol: ForwardProtocol,
    connect_endpoint: String,
    bound_endpoint: Option<String>,
    listener: Option<RetainedListener>,
    active_tcp_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    task: Option<JoinHandle<()>>,
    detached_at: Option<std::time::Instant>,
}

enum RetainedListener {
    Tcp(Arc<TcpListener>),
    Udp(Arc<UdpSocket>),
}

type PreparedListener = (
    Option<String>,
    Option<RetainedListener>,
    Option<JoinHandle<()>>,
);

impl ForwardRegistry {
    pub(crate) fn new(
        ownership: crate::ownership::Ownership,
        grace: std::time::Duration,
    ) -> Arc<Self> {
        let registry = Arc::new(Self {
            entries: Mutex::new(HashMap::new()),
            ownership,
            grace,
        });
        if let Ok(handle) = tokio::runtime::Handle::try_current() {
            let weak = Arc::downgrade(&registry);
            handle.spawn(async move {
                loop {
                    tokio::time::sleep(std::time::Duration::from_secs(1)).await;
                    let Some(registry) = weak.upgrade() else {
                        break;
                    };
                    registry.sweep_expired().await;
                }
            });
        }
        registry
    }

    async fn sweep_expired(&self) {
        let expired = {
            let mut entries = self.entries.lock().await;
            let expired_at = std::time::Instant::now()
                .checked_sub(self.grace)
                .unwrap_or_else(std::time::Instant::now);
            let keys: Vec<_> = entries
                .iter()
                .filter(|(_, entry)| entry.detached_at.is_some_and(|at| at <= expired_at))
                .map(|(key, _)| key.clone())
                .collect();
            keys.into_iter()
                .filter_map(|key| entries.remove(&key))
                .collect::<Vec<_>>()
        };
        let had_expired = !expired.is_empty();
        for entry in expired {
            entry.cancel.cancel();
            self.ownership.release_forward(&entry.broker_id);
        }
        if had_expired {
            tracing::debug!("expired retained forward listeners");
        }
    }
}

impl ForwardManager {
    pub(crate) fn new(
        handle: Arc<MuxHandle>,
        shutdown: CancellationToken,
        connection_id: String,
        broker_id: String,
        ownership: crate::ownership::Ownership,
        registry: Arc<ForwardRegistry>,
        limits: ForwardRuntimeLimits,
    ) -> Self {
        Self {
            handle,
            shutdown,
            connection_id,
            broker_id,
            ownership,
            registry,
            connect_timeout: limits.connect_timeout,
            max_active_tcp_streams: limits.max_active_tcp_streams.max(1),
            max_udp_peers: limits.max_udp_peers.max(1),
        }
    }

    pub(crate) async fn register(
        &self,
        registration: ForwardRegister,
    ) -> Result<Option<String>, DomainError> {
        let key = (
            self.broker_id.clone(),
            registration.forward_id.clone(),
            registration.role == ForwardRole::Connect,
        );
        let mut entries = self.registry.entries.lock().await;
        if let Some(entry) = entries.get_mut(&key) {
            let same_config = entry.role == registration.role
                && entry.protocol == registration.protocol
                && entry.connect_endpoint == registration.connect_endpoint;
            if !same_config {
                return Err(DomainError::new(
                    RpcErrorCode::ForwardAlreadyAttached,
                    "forward role is already registered with different settings",
                ));
            }
            let listener_stopped = entry.listener.is_some()
                && entry.task.as_ref().is_none_or(|task| task.is_finished());
            if entry.detached_at.is_none()
                && entry.connection_id == self.connection_id
                && !listener_stopped
            {
                return Ok(entry.bound_endpoint.clone());
            }
            entry.cancel.cancel();
            entry.connection_id = self.connection_id.clone();
            entry.detached_at = None;
            entry.cancel = self.shutdown.child_token();
            entry.task = entry.listener.as_ref().map(|listener| {
                spawn_listener_task(
                    self.handle.clone(),
                    registration.forward_id.clone(),
                    listener,
                    entry.active_tcp_streams.clone(),
                    entry.cancel.clone(),
                    self.max_active_tcp_streams,
                )
            });
            return Ok(entry.bound_endpoint.clone());
        }

        self.ownership.reserve_forward(&self.broker_id)?;
        let cancel = self.shutdown.child_token();
        let active_tcp_streams = Arc::new(AtomicUsize::new(0));
        let prepared: Result<PreparedListener, DomainError> = async {
            match (registration.role, registration.protocol) {
                (ForwardRole::Listen, ForwardProtocol::Tcp) => {
                    let listener = Arc::new(bind_tcp(&registration.listen_endpoint).await?);
                    let bound_endpoint = Some(
                        listener
                            .local_addr()
                            .map_err(|error| {
                                system_error::bind_error(&registration.listen_endpoint, &error)
                            })?
                            .to_string(),
                    );
                    let retained = RetainedListener::Tcp(listener.clone());
                    let task = spawn_listener_task(
                        self.handle.clone(),
                        registration.forward_id.clone(),
                        &retained,
                        active_tcp_streams.clone(),
                        cancel.clone(),
                        self.max_active_tcp_streams,
                    );
                    Ok((bound_endpoint, Some(retained), Some(task)))
                }
                (ForwardRole::Listen, ForwardProtocol::Udp) => {
                    let socket = Arc::new(bind_udp(&registration.listen_endpoint).await?);
                    let bound_endpoint = Some(
                        socket
                            .local_addr()
                            .map_err(|error| {
                                system_error::bind_error(&registration.listen_endpoint, &error)
                            })?
                            .to_string(),
                    );
                    let retained = RetainedListener::Udp(socket);
                    let task = spawn_listener_task(
                        self.handle.clone(),
                        registration.forward_id.clone(),
                        &retained,
                        active_tcp_streams.clone(),
                        cancel.clone(),
                        self.max_active_tcp_streams,
                    );
                    Ok((bound_endpoint, Some(retained), Some(task)))
                }
                (ForwardRole::Connect, _) => Ok((None, None, None)),
            }
        }
        .await;

        let (bound_endpoint, listener, task) = match prepared {
            Ok(prepared) => prepared,
            Err(error) => {
                if error.code.as_str() == "port_in_use" {
                    tracing::warn!(
                        broker_id = %self.broker_id,
                        endpoint = %registration.listen_endpoint,
                        "port forward bind conflict"
                    );
                }
                self.ownership.release_forward(&self.broker_id);
                return Err(error);
            }
        };

        entries.insert(
            key,
            RetainedForward {
                broker_id: self.broker_id.clone(),
                connection_id: self.connection_id.clone(),
                role: registration.role,
                protocol: registration.protocol,
                connect_endpoint: registration.connect_endpoint,
                bound_endpoint: bound_endpoint.clone(),
                listener,
                active_tcp_streams,
                cancel,
                task,
                detached_at: None,
            },
        );
        Ok(bound_endpoint)
    }

    pub(crate) async fn remove(&self, forward_id: &str) {
        let removed = {
            let mut entries = self.registry.entries.lock().await;
            let keys: Vec<_> = entries
                .iter()
                .filter(|((broker, id, _), entry)| {
                    broker == &self.broker_id
                        && id == forward_id
                        && (entry.detached_at.is_some()
                            || entry.connection_id == self.connection_id)
                })
                .map(|(key, _)| key.clone())
                .collect();
            keys.into_iter()
                .filter_map(|key| entries.remove(&key))
                .collect::<Vec<_>>()
        };
        for entry in removed {
            entry.cancel.cancel();
            self.ownership.release_forward(&entry.broker_id);
        }
    }

    /// Retain listeners for the grace window instead of dropping them with the
    /// connection. A reconnect with the same registration reuses the socket.
    pub(crate) async fn release_all(&self) {
        let mut entries = self.registry.entries.lock().await;
        let now = std::time::Instant::now();
        for entry in entries.values_mut() {
            if entry.broker_id == self.broker_id && entry.connection_id == self.connection_id {
                entry.cancel.cancel();
                entry.task.take();
                entry.detached_at = Some(now);
            }
        }
    }

    pub(crate) async fn handle_dial(&self, mut stream: MuxStream, dial: ForwardDial) {
        let entry = {
            let entries = self.registry.entries.lock().await;
            entries
                .get(&(self.broker_id.clone(), dial.forward_id.clone(), true))
                .filter(|entry| {
                    entry.detached_at.is_none() && entry.connection_id == self.connection_id
                })
                .map(|entry| {
                    (
                        entry.role,
                        entry.protocol,
                        entry.connect_endpoint.clone(),
                        entry.active_tcp_streams.clone(),
                        entry.cancel.clone(),
                    )
                })
        };
        let Some((role, protocol, connect_endpoint, active_tcp_streams, cancel)) = entry else {
            tracing::warn!(forward_id = %dial.forward_id, "forward dial for an unknown forward");
            return;
        };
        if role != ForwardRole::Connect {
            tracing::warn!(forward_id = %dial.forward_id, "listen side received ForwardDial");
            return;
        }
        match protocol {
            ForwardProtocol::Tcp => {
                let mut current = active_tcp_streams.load(Ordering::Acquire);
                loop {
                    if current >= self.max_active_tcp_streams {
                        tracing::debug!(
                            forward_id = %dial.forward_id,
                            limit = self.max_active_tcp_streams,
                            "TCP forward dial rejected at the daemon stream limit"
                        );
                        return;
                    }
                    match active_tcp_streams.compare_exchange_weak(
                        current,
                        current + 1,
                        Ordering::AcqRel,
                        Ordering::Acquire,
                    ) {
                        Ok(_) => break,
                        Err(observed) => current = observed,
                    }
                }
                let _active = ActiveTcpGuard(active_tcp_streams);
                if let Err(error) =
                    relay_tcp_connect(&mut stream, &connect_endpoint, cancel, self.connect_timeout)
                        .await
                {
                    log_relay_error(&dial.forward_id, "TCP", &error);
                }
            }
            ForwardProtocol::Udp => {
                if let Err(error) =
                    relay_udp_connect(stream, &connect_endpoint, self.max_udp_peers, cancel).await
                {
                    log_relay_error(&dial.forward_id, "UDP", &error);
                }
            }
        }
    }
}

fn spawn_listener_task(
    handle: Arc<MuxHandle>,
    forward_id: String,
    listener: &RetainedListener,
    active_tcp_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    max_active_tcp_streams: usize,
) -> JoinHandle<()> {
    match listener {
        RetainedListener::Tcp(listener) => {
            let listener = listener.clone();
            tokio::spawn(async move {
                run_tcp_listener(
                    handle,
                    forward_id,
                    listener,
                    active_tcp_streams,
                    cancel,
                    max_active_tcp_streams,
                )
                .await;
            })
        }
        RetainedListener::Udp(socket) => {
            let socket = socket.clone();
            tokio::spawn(async move {
                run_udp_listener(handle, forward_id, socket, cancel).await;
            })
        }
    }
}

struct ActiveTcpGuard(Arc<AtomicUsize>);

impl Drop for ActiveTcpGuard {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

async fn run_tcp_listener(
    handle: Arc<MuxHandle>,
    forward_id: String,
    listener: Arc<TcpListener>,
    active_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    max_active_tcp_streams: usize,
) {
    let listen_endpoint = listener
        .local_addr()
        .map(|address| address.to_string())
        .unwrap_or_else(|_| "listener".to_string());
    let stream_sequence = AtomicU64::new(1);
    loop {
        let accepted = tokio::select! {
            _ = cancel.cancelled() => break,
            accepted = listener.accept() => accepted,
        };
        let (socket, peer) = match accepted {
            Ok(accepted) => accepted,
            Err(error) => {
                let domain = system_error::accept_error(&listen_endpoint, &error);
                tracing::debug!(
                    forward_id = %forward_id,
                    kind = %domain.kind.as_str(),
                    details = ?domain.details,
                    message = %domain.message,
                    "TCP forward accept failed"
                );
                continue;
            }
        };
        if active_streams.load(Ordering::Acquire) >= max_active_tcp_streams {
            tracing::debug!(
                forward_id = %forward_id,
                limit = max_active_tcp_streams,
                "TCP forward stream rejected at the daemon stream limit"
            );
            drop(socket);
            continue;
        }
        active_streams.fetch_add(1, Ordering::AcqRel);
        let active_guard = ActiveTcpGuard(active_streams.clone());
        let mut stream = match handle.open_stream().await {
            Ok(stream) => stream,
            Err(error) => {
                tracing::debug!(forward_id = %forward_id, %error, "forward stream open failed");
                continue;
            }
        };
        let sequence = stream_sequence.fetch_add(1, Ordering::Relaxed);
        if let Err(error) = write_json(
            &mut stream,
            MessageKind::ForwardAccept,
            &ForwardAccept {
                forward_id: forward_id.clone(),
                stream_seq: sequence,
                peer: peer.to_string(),
            },
        )
        .await
        {
            tracing::debug!(forward_id = %forward_id, %error, "forward accept preface failed");
            continue;
        }
        tokio::spawn(async move {
            let _active = active_guard;
            let mut socket = socket;
            if let Err(error) = tokio::io::copy_bidirectional(&mut stream, &mut socket).await {
                let domain = system_error::read_error(&peer.to_string(), &error);
                tracing::debug!(
                    kind = %domain.kind.as_str(),
                    details = ?domain.details,
                    message = %domain.message,
                    "TCP forward relay failed"
                );
            }
        });
    }
}

async fn relay_tcp_connect(
    stream: &mut MuxStream,
    connect_endpoint: &str,
    cancel: CancellationToken,
    connect_timeout: std::time::Duration,
) -> anyhow::Result<()> {
    let mut socket = tokio::select! {
        _ = cancel.cancelled() => return Ok(()),
        socket = tokio::time::timeout(connect_timeout, TcpStream::connect(connect_endpoint)) => {
            match socket {
                Ok(socket) => socket.map_err(|error| {
                    anyhow::Error::new(system_error::connect_error(connect_endpoint, &error))
                })?,
                Err(_) => {
                    return Err(anyhow::Error::new(system_error::connect_error(
                        connect_endpoint,
                        &std::io::Error::new(std::io::ErrorKind::TimedOut, "connect timed out"),
                    )));
                }
            }
        }
    };
    socket.set_nodelay(true).map_err(|error| {
        anyhow::Error::new(system_error::connect_error(connect_endpoint, &error))
    })?;
    tokio::select! {
        _ = cancel.cancelled() => Ok(()),
        result = tokio::io::copy_bidirectional(stream, &mut socket) => {
            result.map_err(|error| {
                anyhow::Error::new(system_error::read_error(connect_endpoint, &error))
            })?;
            Ok(())
        }
    }
}

async fn run_udp_listener(
    handle: Arc<MuxHandle>,
    forward_id: String,
    socket: Arc<UdpSocket>,
    cancel: CancellationToken,
) {
    let mut stream = match handle.open_stream().await {
        Ok(stream) => stream,
        Err(error) => {
            tracing::debug!(forward_id = %forward_id, %error, "UDP forward stream open failed");
            return;
        }
    };
    if let Err(error) = write_json(
        &mut stream,
        MessageKind::ForwardAccept,
        &ForwardAccept {
            forward_id: forward_id.clone(),
            stream_seq: 0,
            peer: String::new(),
        },
    )
    .await
    {
        tracing::debug!(forward_id = %forward_id, %error, "UDP forward preface failed");
        return;
    }
    let (mut reader, mut writer) = tokio::io::split(stream);
    let read_cancel = cancel.clone();
    let read_socket = socket.clone();
    let read_task = tokio::spawn(async move {
        let mut pending_peer: Option<String> = None;
        loop {
            let frame = tokio::select! {
                _ = read_cancel.cancelled() => break,
                frame = read_frame(&mut reader) => frame,
            };
            match frame {
                Ok((MessageKind::DatagramHeader, body)) => {
                    match serde_json::from_slice::<DatagramHeader>(&body) {
                        Ok(header) => pending_peer = Some(header.peer),
                        Err(_) => break,
                    }
                }
                Ok((MessageKind::RawData, body)) => {
                    if let Some(peer) = pending_peer.take() {
                        if let Ok(peer) = peer.parse::<SocketAddr>() {
                            if let Err(error) = read_socket.send_to(&body, peer).await {
                                let domain = system_error::write_error(&peer.to_string(), &error);
                                tracing::debug!(
                                    kind = %domain.kind.as_str(),
                                    details = ?domain.details,
                                    message = %domain.message,
                                    "UDP forward send failed"
                                );
                                break;
                            }
                        }
                    }
                }
                Ok(_) => break,
                Err(_) => break,
            }
        }
    });
    let write_cancel = cancel.clone();
    let write_task = tokio::spawn(async move {
        let mut buffer = vec![0u8; 65_536];
        loop {
            let received = tokio::select! {
                _ = write_cancel.cancelled() => break,
                received = socket.recv_from(&mut buffer) => received,
            };
            let (length, peer) = match received {
                Ok(received) => received,
                Err(error) => {
                    let domain = system_error::read_error("udp listener", &error);
                    tracing::debug!(
                        kind = %domain.kind.as_str(),
                        details = ?domain.details,
                        message = %domain.message,
                        "UDP forward read failed"
                    );
                    break;
                }
            };
            if write_json(
                &mut writer,
                MessageKind::DatagramHeader,
                &DatagramHeader {
                    peer: peer.to_string(),
                    length: length as u32,
                },
            )
            .await
            .is_err()
            {
                break;
            }
            if write_frame(&mut writer, MessageKind::RawData, &buffer[..length])
                .await
                .is_err()
            {
                break;
            }
        }
    });
    tokio::select! {
        _ = cancel.cancelled() => {}
        _ = read_task => {}
        _ = write_task => {}
    }
}

async fn relay_udp_connect(
    stream: MuxStream,
    connect_endpoint: &str,
    max_udp_peers: usize,
    cancel: CancellationToken,
) -> anyhow::Result<()> {
    let destination = resolve_endpoint(connect_endpoint).await?;
    let (mut reader, mut writer) = tokio::io::split(stream);
    let (reply_tx, mut reply_rx) = tokio::sync::mpsc::channel::<(String, Vec<u8>)>(256);
    let writer_task = tokio::spawn(async move {
        while let Some((peer, bytes)) = reply_rx.recv().await {
            if write_json(
                &mut writer,
                MessageKind::DatagramHeader,
                &DatagramHeader {
                    peer,
                    length: bytes.len() as u32,
                },
            )
            .await
            .is_err()
            {
                break;
            }
            if write_frame(&mut writer, MessageKind::RawData, &bytes)
                .await
                .is_err()
            {
                break;
            }
        }
    });

    let mut peers: HashMap<
        String,
        (
            Arc<UdpSocket>,
            CancellationToken,
            tokio::task::JoinHandle<()>,
        ),
    > = HashMap::new();
    let mut pending_peer: Option<String> = None;
    loop {
        let frame = tokio::select! {
            _ = cancel.cancelled() => break,
            frame = read_frame(&mut reader) => frame,
        };
        let (kind, body) = match frame {
            Ok(frame) => frame,
            Err(_) => break,
        };
        match kind {
            MessageKind::DatagramHeader => match serde_json::from_slice::<DatagramHeader>(&body) {
                Ok(header) => pending_peer = Some(header.peer),
                Err(_) => break,
            },
            MessageKind::RawData => {
                let Some(peer) = pending_peer.take() else {
                    continue;
                };
                let socket = match peers.get(&peer) {
                    Some((socket, _, _)) => socket.clone(),
                    None => {
                        if peers.len() >= max_udp_peers {
                            tracing::debug!(
                                peer = %peer,
                                limit = max_udp_peers,
                                "UDP forward peer rejected at the daemon peer limit"
                            );
                            continue;
                        }
                        let family = if destination.is_ipv6() {
                            "[::]:0"
                        } else {
                            "0.0.0.0:0"
                        };
                        let socket = Arc::new(UdpSocket::bind(family).await.map_err(|error| {
                            anyhow::Error::new(system_error::bind_error(family, &error))
                        })?);
                        let reply_tx = reply_tx.clone();
                        let peer_for_reply = peer.clone();
                        let socket_for_read = socket.clone();
                        let read_cancel = cancel.child_token();
                        let peer_cancel = read_cancel.clone();
                        let task = tokio::spawn(async move {
                            let mut buffer = vec![0u8; 65_536];
                            loop {
                                let received = tokio::select! {
                                    _ = read_cancel.cancelled() => break,
                                    received = socket_for_read.recv_from(&mut buffer) => received,
                                };
                                let (length, _) = match received {
                                    Ok(received) => received,
                                    Err(error) => {
                                        let domain =
                                            system_error::read_error(&peer_for_reply, &error);
                                        tracing::debug!(
                                            kind = %domain.kind.as_str(),
                                            details = ?domain.details,
                                            message = %domain.message,
                                            "UDP forward peer read failed"
                                        );
                                        break;
                                    }
                                };
                                if reply_tx
                                    .send((peer_for_reply.clone(), buffer[..length].to_vec()))
                                    .await
                                    .is_err()
                                {
                                    break;
                                }
                            }
                        });
                        peers.insert(peer.clone(), (socket.clone(), peer_cancel, task));
                        socket
                    }
                };
                if let Err(error) = socket.send_to(&body, destination).await {
                    let domain = system_error::write_error(&destination.to_string(), &error);
                    tracing::debug!(
                        kind = %domain.kind.as_str(),
                        details = ?domain.details,
                        message = %domain.message,
                        "UDP forward send failed"
                    );
                    continue;
                }
            }
            _ => break,
        }
    }
    writer_task.abort();
    for (_, peer_cancel, task) in peers.into_values() {
        peer_cancel.cancel();
        task.abort();
    }
    Ok(())
}

fn log_relay_error(forward_id: &str, protocol: &str, error: &anyhow::Error) {
    if let Some(domain) = error.downcast_ref::<DomainError>() {
        tracing::debug!(
            forward_id = %forward_id,
            protocol = %protocol,
            kind = %domain.kind.as_str(),
            details = ?domain.details,
            message = %domain.message,
            "forward relay ended"
        );
    } else {
        tracing::debug!(
            forward_id = %forward_id,
            protocol = %protocol,
            %error,
            "forward relay ended"
        );
    }
}

async fn bind_tcp(endpoint: &str) -> Result<TcpListener, DomainError> {
    let address = resolve_endpoint(endpoint).await?;
    TcpListener::bind(address)
        .await
        .map_err(|error| system_error::bind_error(endpoint, &error))
}

async fn bind_udp(endpoint: &str) -> Result<UdpSocket, DomainError> {
    let address = resolve_endpoint(endpoint).await?;
    UdpSocket::bind(address)
        .await
        .map_err(|error| system_error::bind_error(endpoint, &error))
}

async fn resolve_endpoint(endpoint: &str) -> Result<SocketAddr, DomainError> {
    lookup_host(endpoint)
        .await
        .map_err(|error| system_error::resolve_error(endpoint, &error))?
        .next()
        .ok_or_else(|| system_error::no_addresses_error(endpoint))
}
