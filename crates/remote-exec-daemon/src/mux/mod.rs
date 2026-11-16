/// Yamux connection acceptance and RPC dispatch for the daemon.
mod exec;
mod forward;
mod registry;
mod rpc;
mod transcript;
mod transfer;

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{MuxState, read_frame, read_hello, start_server, write_welcome};
use remote_exec_proto::generated::contract::{MessageKind, PROTOCOL_VERSION};
use remote_exec_proto::wire_contract::{
    ExecOpen, ExecRelease, ExportOpen, ForwardDial, ForwardRegister, ForwardRegisterAck,
    ForwardRemove, ForwardRemoveAck, ImportOpen, TranscriptOpen, Welcome,
};
use tokio::io::AsyncWriteExt;
use tokio::task::JoinSet;
use tokio_util::sync::CancellationToken;
use yamux::Config;

use crate::AppState;
use crate::mux_serve::{AcceptedConnection, MuxAcceptHandler};
use forward::ForwardManager;

pub(crate) use registry::MuxRegistry;

/// Build the listener-side handler for yamux transports.
pub(crate) fn accept_handler(
    state: Arc<AppState>,
    registry: Arc<MuxRegistry>,
    shutdown: CancellationToken,
    daemon_id: Option<String>,
    request_timeout: Duration,
) -> MuxAcceptHandler {
    Arc::new(move |connection| {
        let state = state.clone();
        let registry = registry.clone();
        let shutdown = shutdown.clone();
        let daemon_id = daemon_id.clone();
        Box::pin(async move {
            serve_connection(
                connection,
                state,
                registry,
                shutdown,
                daemon_id,
                request_timeout,
            )
            .await;
        })
    })
}

async fn serve_connection(
    connection: AcceptedConnection,
    state: Arc<AppState>,
    registry: Arc<MuxRegistry>,
    shutdown: CancellationToken,
    daemon_id: Option<String>,
    request_timeout: Duration,
) {
    serve_stream(
        Box::new(connection.stream),
        state,
        registry,
        shutdown,
        daemon_id,
        request_timeout,
        connection.authenticated_broker_id,
    )
    .await;
}

pub(crate) async fn serve_stream(
    io: remote_exec_mux::BoxedIo,
    state: Arc<AppState>,
    registry: Arc<MuxRegistry>,
    shutdown: CancellationToken,
    daemon_id: Option<String>,
    request_timeout: Duration,
    authenticated_broker_id: Option<String>,
) -> bool {
    let (handle, mut inbound, mut connection_state) = start_server(io, mux_config());
    let handshake = async {
        let mut control = inbound
            .recv()
            .await
            .ok_or(remote_exec_mux::MuxError::Closed)?;
        let hello = read_hello(&mut control).await?;
        Ok::<_, remote_exec_mux::MuxError>((control, hello))
    };
    let result = tokio::select! {
        _ = shutdown.cancelled() => return false,
        result = tokio::time::timeout(Duration::from_secs(10), handshake) => result,
    };
    let (mut control, hello) = match result {
        Ok(Ok(handshake)) => handshake,
        Ok(Err(error)) => {
            tracing::warn!(%error, "mux handshake failed");
            return false;
        }
        Err(error) => {
            tracing::warn!(%error, "mux handshake timed out");
            return false;
        }
    };
    if hello.protocol_version != PROTOCOL_VERSION {
        tracing::warn!(
            received = hello.protocol_version,
            expected = PROTOCOL_VERSION,
            "mux protocol version mismatch"
        );
        return false;
    }
    if hello.broker_id.is_empty() {
        tracing::warn!("mux handshake used an empty broker id");
        return false;
    }
    if !registry.broker_expected(&hello.broker_id) {
        tracing::error!(
            broker_id = %hello.broker_id,
            "mux broker id does not match the configured expected broker"
        );
        return false;
    }
    if !registry.broker_allowed(&hello.broker_id) {
        tracing::warn!(broker_id = %hello.broker_id, "mux handshake broker is not allowlisted");
        return false;
    }
    if let Some(authenticated) = &authenticated_broker_id {
        if hello.broker_id != *authenticated {
            tracing::warn!(
                broker_id = %hello.broker_id,
                authenticated_broker_id = %authenticated,
                "mux handshake broker id does not match the TLS principal"
            );
            return false;
        }
    }

    let connection_id = uuid::Uuid::new_v4().to_string();
    let connection_cancel = CancellationToken::new();
    let (previous, ownership) = registry
        .install(
            &hello.broker_id,
            &connection_id,
            connection_cancel.clone(),
            &state,
        )
        .await;
    if let Some(previous) = previous {
        tracing::error!(
            broker_id = %hello.broker_id,
            "broker opened a new connection while its previous connection was active; fencing the previous connection (same-broker-id contention)"
        );
        previous.cancel();
    }

    let welcome = build_welcome(&state, &connection_id, daemon_id.as_deref());
    if let Err(error) = write_welcome(&mut control, &welcome).await {
        tracing::warn!(%error, "failed to write mux welcome");
        registry
            .remove(&hello.broker_id, &connection_id, &state)
            .await;
        return false;
    }
    tracing::info!(
        broker_id = %hello.broker_id,
        connection_id = %connection_id,
        "mux connection established"
    );

    let handle = Arc::new(handle);
    let forwards = Arc::new(ForwardManager::new(
        handle.clone(),
        connection_cancel.clone(),
        connection_id.clone(),
        ownership
            .owner_token(&hello.broker_id)
            .expect("installed broker owner"),
        ownership.clone(),
        registry.forwards(),
        forward::ForwardRuntimeLimits {
            connect_timeout: Duration::from_millis(
                state.config().port_forward_limits.connect_timeout_ms,
            ),
            max_active_tcp_streams: state.config().port_forward_limits.max_active_tcp_streams,
            max_udp_peers: state.config().port_forward_limits.max_udp_binds,
        },
    ));
    if control.shutdown().await.is_err() {
        registry
            .remove(&hello.broker_id, &connection_id, &state)
            .await;
        return false;
    }
    drop(control);
    let mut requests = JoinSet::new();
    let probe_handle = handle.clone();
    let probe_cancel = connection_cancel.clone();
    let config = registry.liveness;
    let liveness = async move {
        remote_exec_mux::supervise_liveness(&probe_handle, config, &probe_cancel).await;
    };
    tokio::pin!(liveness);
    loop {
        tokio::select! {
            _ = shutdown.cancelled() => break,
            _ = &mut liveness => break,
            _ = connection_cancel.cancelled() => break,
            changed = connection_state.changed() => {
                if changed.is_err() || matches!(&*connection_state.borrow(), MuxState::Closed(_)) {
                    break;
                }
            }
            completed = requests.join_next(), if !requests.is_empty() => {
                if let Some(Err(error)) = completed { tracing::debug!(%error, "mux request task ended"); }
            }
            stream = inbound.recv() => match stream {
                Some(mut stream) => {
                    let state = state.clone();
                    let cancel = connection_cancel.clone();
                    let forwards = forwards.clone();
                    let ownership = ownership.clone();
                    let broker_id = hello.broker_id.clone();
                    requests.spawn(async move {
                        let frame = tokio::select! {
                            _ = cancel.cancelled() => return,
                            result = tokio::time::timeout(Duration::from_secs(10), read_frame(&mut stream)) => {
                                match result {
                                    Ok(frame) => frame,
                                    Err(_) => { tracing::debug!("mux request preface timed out"); return; }
                                }
                            }
                        };
                        match frame {
                            Ok((kind @ (MessageKind::ForwardRegister | MessageKind::ForwardRemove), body)) => {
                                let worker_state = state.clone();
                                state.spawn_background_task("forward-management-stream", async move {
                                    serve_forward(&mut stream, kind, &body, &forwards, &cancel, request_timeout).await;
                                    let _ = stream.shutdown().await;
                                    drop(worker_state);
                                    Ok(())
                                }).await;
                            }
                            Ok((MessageKind::ForwardDial, body)) => {
                                match serde_json::from_slice::<ForwardDial>(&body) {
                                    Ok(dial) => forwards.handle_dial(stream, dial).await,
                                    Err(error) => {
                                        tracing::debug!(%error, "invalid ForwardDial preface");
                                    }
                                }
                            }
                            Ok((MessageKind::TranscriptOpen, body)) => {
                                match serde_json::from_slice::<TranscriptOpen>(&body) {
                                    Ok(open) => transcript::serve(stream, open, state, cancel, ownership, broker_id).await,
                                    Err(error) => {
                                        tracing::debug!(%error, "invalid TranscriptOpen preface");
                                    }
                                }
                            }
                            Ok((MessageKind::ExecOpen, body)) => {
                                match serde_json::from_slice::<ExecOpen>(&body) {
                                    Ok(open) => {
                                        let worker_state = state.clone();
                                        state.spawn_background_task("exec-output-stream", async move {
                                            exec::serve_open(stream, open, worker_state, cancel, ownership, broker_id, request_timeout).await;
                                            Ok(())
                                        }).await;
                                    }
                                    Err(error) => { let _ = remote_exec_mux::write_error(&mut stream,
                                        &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                            format!("invalid exec open: {error}"))).await; }
                                }
                            }
                            Ok((MessageKind::ExecRelease, body)) => {
                                match serde_json::from_slice::<ExecRelease>(&body) {
                                    Ok(release) => {
                                        let worker_state = state.clone();
                                        state.spawn_background_task("exec-release-stream", async move {
                                            exec::serve_release(stream, release, worker_state, cancel, ownership, broker_id).await;
                                            Ok(())
                                        }).await;
                                    }
                                    Err(error) => { let _ = remote_exec_mux::write_error(&mut stream,
                                        &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                            format!("invalid exec release: {error}"))).await; }
                                }
                            }
                            Ok((MessageKind::ExportOpen, body)) => {
                                match serde_json::from_slice::<ExportOpen>(&body) {
                                    Ok(open) => transfer::serve_export(stream, open, state, cancel).await,
                                    Err(error) => {
                                        tracing::debug!(%error, "invalid ExportOpen preface");
                                    }
                                }
                            }
                            Ok((MessageKind::ImportOpen, body)) => {
                                match serde_json::from_slice::<ImportOpen>(&body) {
                                    Ok(open) => transfer::serve_import(stream, open, state, cancel).await,
                                    Err(error) => {
                                        tracing::debug!(%error, "invalid ImportOpen preface");
                                    }
                                }
                            }
                            Ok((kind, body)) => {
                                rpc::handle_frame(
                                    stream,
                                    kind,
                                    body,
                                    state,
                                    cancel,
                                    request_timeout,
                                    ownership,
                                    broker_id,
                                )
                                .await;
                            }
                            Err(error) => {
                                tracing::debug!(%error, "mux request stream read failed");
                            }
                        }
                    });
                }
                None => break,
            },

        }
    }

    requests.abort_all();
    connection_cancel.cancel();
    handle.close();
    registry
        .remove(&hello.broker_id, &connection_id, &state)
        .await;
    forwards.release_all().await;
    drop(handle);
    tracing::info!(
        broker_id = %hello.broker_id,
        connection_id = %connection_id,
        "mux connection closed"
    );
    true
}

async fn serve_forward(
    stream: &mut remote_exec_mux::MuxStream,
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: &[u8],
    forwards: &Arc<ForwardManager>,
    cancel: &CancellationToken,
    timeout: Duration,
) {
    let deadline = tokio::time::Instant::now() + timeout;
    let result = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = tokio::time::timeout_at(deadline, prepare_forward(kind, body, forwards)) => result,
    };
    match result {
        Ok(Ok((kind, body))) => {
            let _ = tokio::time::timeout_at(
                deadline,
                remote_exec_mux::write_frame(stream, kind, &body),
            )
            .await;
        }
        Ok(Err(error)) => tracing::debug!(%error, "forward management stream ended"),
        Err(_) => {
            let error = remote_exec_proto::error::Error::new(
                remote_exec_proto::rpc::RpcErrorCode::RequestTimeout,
                "forward management request timed out",
            );
            let _ = remote_exec_mux::write_error(stream, &error).await;
        }
    }
}

async fn prepare_forward(
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: &[u8],
    forwards: &Arc<ForwardManager>,
) -> Result<(MessageKind, Vec<u8>), remote_exec_mux::MuxError> {
    use remote_exec_proto::generated::contract::MessageKind;
    match kind {
        MessageKind::ForwardRegister => {
            let registration: ForwardRegister =
                serde_json::from_slice(body).map_err(remote_exec_mux::MuxError::Json)?;
            let forward_id = registration.forward_id.clone();
            let registered = forwards.register(registration).await;
            let (listen_endpoint, error) = match registered {
                Ok(listen_endpoint) => (listen_endpoint, None),
                Err(error) => (None, Some(error)),
            };
            Ok((
                MessageKind::ForwardRegisterAck,
                serde_json::to_vec(&ForwardRegisterAck {
                    forward_id,
                    listen_endpoint,
                    error: error.as_ref().map(remote_exec_mux::domain_to_wire),
                })?,
            ))
        }
        MessageKind::ForwardRemove => {
            let removal: ForwardRemove =
                serde_json::from_slice(body).map_err(remote_exec_mux::MuxError::Json)?;
            forwards.remove(&removal.forward_id).await;
            Ok((
                MessageKind::ForwardRemoveAck,
                serde_json::to_vec(&ForwardRemoveAck {
                    forward_id: removal.forward_id,
                })?,
            ))
        }
        MessageKind::Error => {
            tracing::debug!("broker sent a forward-stream error");
            Err(remote_exec_mux::MuxError::Protocol(
                "unexpected error request".into(),
            ))
        }
        other => Err(remote_exec_mux::MuxError::Protocol(format!(
            "unexpected forward management message {}",
            other.name()
        ))),
    }
}

fn build_welcome(state: &AppState, connection_id: &str, daemon_id: Option<&str>) -> Welcome {
    let daemon_id = daemon_id
        .map(str::to_string)
        .unwrap_or_else(|| state.config().target.clone());
    Welcome {
        protocol_version: PROTOCOL_VERSION,
        daemon_id,
        instance_id: remote_exec_proto::wire_contract::InstanceId(parse_instance_id(
            state.daemon_instance_id(),
        )),
        connection_id: connection_id.to_string(),
        capabilities: capabilities(state),
    }
}

fn capabilities(state: &AppState) -> Vec<String> {
    let config = state.config();
    let mut capabilities = vec!["mux".to_string(), "file".to_string(), "forward".to_string()];
    if config.allow_exec {
        capabilities.push("exec".to_string());
        capabilities.push("exec_stream".to_string());
    }
    if config.allow_apply_patch {
        capabilities.push("apply_patch".to_string());
    }
    if state.supports_pty() {
        capabilities.push("pty".to_string());
    }
    if config.allow_exec {
        capabilities.push("image".to_string());
    }
    if state.has_transcript_config() {
        capabilities.push("transcript_sink".to_string());
    }
    capabilities.push("transfer".to_string());
    if config.enable_transfer_compression {
        capabilities.push("transfer_zstd".to_string());
    }
    capabilities
}

fn parse_instance_id(value: &str) -> [u8; 16] {
    let mut bytes = [0u8; 16];
    let raw = value.strip_prefix("inst_").unwrap_or(value).as_bytes();
    for (index, byte) in bytes.iter_mut().enumerate() {
        let high = hex_digit(raw.get(index * 2).copied().unwrap_or(b'0'));
        let low = hex_digit(raw.get(index * 2 + 1).copied().unwrap_or(b'0'));
        *byte = (high << 4) | low;
    }
    bytes
}

fn hex_digit(value: u8) -> u8 {
    match value {
        b'0'..=b'9' => value - b'0',
        b'a'..=b'f' => value - b'a' + 10,
        b'A'..=b'F' => value - b'A' + 10,
        _ => 0,
    }
}

fn mux_config() -> Config {
    let mut config = Config::default();
    config.set_max_num_streams(512);
    config
}

#[cfg(test)]
mod tests {
    use super::parse_instance_id;

    #[test]
    fn instance_id_parsing_skips_the_prefix() {
        assert_eq!(
            parse_instance_id("inst_0123456789abcdef0123456789abcdef"),
            [
                0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                0xcd, 0xef
            ]
        );
    }
}

#[cfg(test)]
mod management_tests {
    use super::*;
    use crate::ownership::{Ownership, OwnershipLimits};
    use remote_exec_proto::wire_contract::{ForwardProtocol, ForwardRole};

    #[tokio::test]
    async fn reset_before_delayed_dispatch_cannot_recreate_a_removed_forward() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _client_inbound, _) =
            remote_exec_mux::start_client(Box::new(client_io), mux_config());
        let (server, mut inbound, _) = start_server(Box::new(server_io), mux_config());
        let ownership = Ownership::new(OwnershipLimits {
            max_forward_streams_per_broker: 1,
            ..Default::default()
        });
        let forwards = Arc::new(ForwardManager::new(
            Arc::new(server),
            CancellationToken::new(),
            "connection".into(),
            "broker".into(),
            ownership.clone(),
            forward::ForwardRegistry::new(Duration::from_secs(10)),
            forward::ForwardRuntimeLimits {
                connect_timeout: Duration::from_secs(1),
                max_active_tcp_streams: 1,
                max_udp_peers: 1,
            },
        ));
        let reservation = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let endpoint = reservation.local_addr().unwrap();
        drop(reservation);
        let mut request = client.open_stream().await.unwrap();
        remote_exec_mux::write_json(
            &mut request,
            MessageKind::ForwardRegister,
            &ForwardRegister {
                forward_id: "cancelled".into(),
                role: ForwardRole::Listen,
                protocol: ForwardProtocol::Tcp,
                listen_endpoint: endpoint.to_string(),
                connect_endpoint: "127.0.0.1:9".into(),
            },
        )
        .await
        .unwrap();
        let mut delayed = inbound.recv().await.unwrap();
        let (kind, body) = read_frame(&mut delayed).await.unwrap();
        // Delay dispatch after parsing. Reset and cleanup can then overtake
        // this request through a separate management stream.
        drop(request);
        client.ping(Duration::from_secs(1)).await.unwrap();
        assert!(delayed.get_ref().get_ref().is_closed());
        forwards.remove("cancelled").await;
        serve_forward(
            &mut delayed,
            kind,
            &body,
            &forwards,
            &CancellationToken::new(),
            Duration::from_secs(1),
        )
        .await;
        let _listener = std::net::TcpListener::bind(endpoint)
            .expect("late dispatch must not reopen the listener");
        ownership
            .reserve_forward("broker")
            .expect("late dispatch must not consume quota");
        ownership.release_forward("broker");
    }
}
