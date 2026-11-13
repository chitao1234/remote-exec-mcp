//! Daemon-side yamux forwarding.

use std::collections::HashMap;
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};

use remote_exec_mux::{MuxHandle, MuxStream, read_frame, write_frame, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::system_error;
use remote_exec_proto::wire_contract::{
    DatagramHeader, ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::net::{TcpListener, TcpStream, UdpSocket, lookup_host};
use tokio::sync::{Mutex, Semaphore};
use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

pub(crate) struct ForwardManager {
    handle: Arc<MuxHandle>,
    shutdown: CancellationToken,
    broker_id: String,
    ownership: crate::ownership::Ownership,
    forwards: Mutex<HashMap<(String, bool), ForwardEntry>>,
}

struct ForwardEntry {
    role: ForwardRole,
    protocol: ForwardProtocol,
    connect_endpoint: String,
    owner_broker_id: String,
    cancel: CancellationToken,
    _task: Option<JoinHandle<()>>,
}

impl ForwardManager {
    pub(crate) fn new(
        handle: Arc<MuxHandle>,
        shutdown: CancellationToken,
        broker_id: String,
        ownership: crate::ownership::Ownership,
    ) -> Self {
        Self {
            handle,
            shutdown,
            broker_id,
            ownership,
            forwards: Mutex::new(HashMap::new()),
        }
    }

    pub(crate) async fn register(
        &self,
        registration: ForwardRegister,
    ) -> Result<Option<String>, DomainError> {
        let mut forwards = self.forwards.lock().await;
        let key = (
            registration.forward_id.clone(),
            registration.role == ForwardRole::Connect,
        );
        if forwards.contains_key(&key) {
            return Err(DomainError::new(
                RpcErrorCode::PortTunnelAlreadyAttached,
                "forward role is already registered",
            ));
        }
        self.ownership.reserve_forward(&self.broker_id)?;

        let cancel = self.shutdown.child_token();
        let prepared: Result<(Option<String>, Option<JoinHandle<()>>), DomainError> = async {
            match (registration.role, registration.protocol) {
                (ForwardRole::Listen, ForwardProtocol::Tcp) => {
                    let listener = bind_tcp(&registration.listen_endpoint).await?;
                    let bound_endpoint = Some(
                        listener
                            .local_addr()
                            .map_err(|error| {
                                system_error::bind_error(&registration.listen_endpoint, &error)
                            })?
                            .to_string(),
                    );
                    let handle = self.handle.clone();
                    let forward_id = registration.forward_id.clone();
                    let cancel_task = cancel.clone();
                    let limit = usize::try_from(registration.max_streams.unwrap_or(u32::MAX))
                        .unwrap_or(usize::MAX)
                        .max(1);
                    let semaphore = Arc::new(Semaphore::new(limit));
                    let task = tokio::spawn(async move {
                        run_tcp_listener(handle, forward_id, listener, cancel_task, semaphore)
                            .await;
                    });
                    Ok((bound_endpoint, Some(task)))
                }
                (ForwardRole::Listen, ForwardProtocol::Udp) => {
                    let socket = bind_udp(&registration.listen_endpoint).await?;
                    let bound_endpoint = Some(
                        socket
                            .local_addr()
                            .map_err(|error| {
                                system_error::bind_error(&registration.listen_endpoint, &error)
                            })?
                            .to_string(),
                    );
                    let socket = Arc::new(socket);
                    let handle = self.handle.clone();
                    let forward_id = registration.forward_id.clone();
                    let cancel_task = cancel.clone();
                    let task = tokio::spawn(async move {
                        run_udp_listener(handle, forward_id, socket, cancel_task).await;
                    });
                    Ok((bound_endpoint, Some(task)))
                }
                (ForwardRole::Connect, _) => Ok((None, None)),
            }
        }
        .await;

        let (bound_endpoint, task) = match prepared {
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

        forwards.insert(
            key,
            ForwardEntry {
                role: registration.role,
                protocol: registration.protocol,
                connect_endpoint: registration.connect_endpoint,
                owner_broker_id: self.broker_id.clone(),
                cancel,
                _task: task,
            },
        );
        Ok(bound_endpoint)
    }

    pub(crate) async fn remove(&self, forward_id: &str) {
        let removed = {
            let mut forwards = self.forwards.lock().await;
            let keys = forwards
                .keys()
                .filter(|(id, _)| id == forward_id)
                .cloned()
                .collect::<Vec<_>>();
            keys.into_iter()
                .filter_map(|key| forwards.remove(&key))
                .collect::<Vec<_>>()
        };
        for entry in removed {
            entry.cancel.cancel();
            self.ownership.release_forward(&entry.owner_broker_id);
        }
    }

    pub(crate) async fn release_all(&self) {
        let entries = {
            let mut forwards = self.forwards.lock().await;
            forwards.drain().map(|(_, entry)| entry).collect::<Vec<_>>()
        };
        for entry in entries {
            entry.cancel.cancel();
            self.ownership.release_forward(&entry.owner_broker_id);
        }
    }

    pub(crate) async fn handle_dial(&self, mut stream: MuxStream, dial: ForwardDial) {
        let entry = {
            let forwards = self.forwards.lock().await;
            forwards.get(&(dial.forward_id.clone(), true)).map(|entry| {
                (
                    entry.role,
                    entry.protocol,
                    entry.connect_endpoint.clone(),
                    entry.owner_broker_id.clone(),
                    entry.cancel.clone(),
                )
            })
        };
        let Some((role, protocol, connect_endpoint, owner_broker_id, cancel)) = entry else {
            tracing::warn!(forward_id = %dial.forward_id, "forward dial for an unknown forward");
            return;
        };
        if role != ForwardRole::Connect {
            tracing::warn!(forward_id = %dial.forward_id, "listen side received ForwardDial");
            return;
        }
        if owner_broker_id != self.broker_id {
            tracing::warn!(forward_id = %dial.forward_id, "forward dial owner mismatch");
            return;
        }
        match protocol {
            ForwardProtocol::Tcp => {
                if let Err(error) = relay_tcp_connect(&mut stream, &connect_endpoint, cancel).await
                {
                    log_relay_error(&dial.forward_id, "TCP", &error);
                }
            }
            ForwardProtocol::Udp => {
                if let Err(error) = relay_udp_connect(stream, &connect_endpoint, cancel).await {
                    log_relay_error(&dial.forward_id, "UDP", &error);
                }
            }
        }
    }
}

async fn run_tcp_listener(
    handle: Arc<MuxHandle>,
    forward_id: String,
    listener: TcpListener,
    cancel: CancellationToken,
    semaphore: Arc<Semaphore>,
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
        let permit = match semaphore.clone().acquire_owned().await {
            Ok(permit) => permit,
            Err(_) => break,
        };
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
            let _permit = permit;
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
) -> anyhow::Result<()> {
    let mut socket = tokio::select! {
        _ = cancel.cancelled() => return Ok(()),
        socket = TcpStream::connect(connect_endpoint) => socket
            .map_err(|error| anyhow::Error::new(system_error::connect_error(connect_endpoint, &error)))?,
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

    let mut peers: HashMap<String, Arc<UdpSocket>> = HashMap::new();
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
                    Some(socket) => socket.clone(),
                    None => {
                        let socket =
                            Arc::new(UdpSocket::bind("0.0.0.0:0").await.map_err(|error| {
                                anyhow::Error::new(system_error::bind_error("0.0.0.0:0", &error))
                            })?);
                        let reply_tx = reply_tx.clone();
                        let peer_for_reply = peer.clone();
                        let socket_for_read = socket.clone();
                        let read_cancel = cancel.clone();
                        tokio::spawn(async move {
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
                        peers.insert(peer.clone(), socket.clone());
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
