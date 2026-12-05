use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
/// Yamux connection acceptance and RPC dispatch for the daemon.
mod exec;
mod file;
mod forward;
mod image;
mod registry;
mod reply;
mod rpc;
#[cfg(feature = "transcript-sink")]
mod transcript;
mod transfer;

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{MuxState, read_frame, read_hello, start_server, write_welcome};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    Activate, Activated, ForwardRegister, ForwardRegisterAck, ForwardRemove, ForwardRemoveAck,
    Welcome,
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
    let cancel = connection.shutdown.clone();
    let serving = async {
        if let Err(error) = serve_stream(
            Box::new(connection.stream),
            state,
            registry,
            connection.shutdown.clone(),
            daemon_id,
            request_timeout,
            connection.authenticated_broker_id,
            Some(connection.handshake_deadline),
            || {},
        )
        .await
        {
            if !connection.shutdown.is_cancelled() {
                tracing::warn!(%error, "mux candidate rejected");
            }
        }
    };
    tokio::pin!(serving);
    tokio::select! {
        _ = shutdown.cancelled() => { cancel.cancel(); serving.await; },
        _ = &mut serving => {},
    }
}

#[allow(
    clippy::too_many_arguments,
    reason = "Transport admission carries identity, cancellation and its absolute handshake deadline"
)]
pub(crate) async fn serve_stream(
    io: remote_exec_mux::BoxedIo,
    state: Arc<AppState>,
    registry: Arc<MuxRegistry>,
    shutdown: CancellationToken,
    daemon_id: Option<String>,
    request_timeout: Duration,
    authenticated_broker_id: Option<String>,
    handshake_deadline: Option<tokio::time::Instant>,
    on_activated: impl FnOnce() + Send,
) -> anyhow::Result<()> {
    let (handle, mut inbound, mut connection_state) = start_server(io, mux_config());
    struct TransportOwner(remote_exec_mux::MuxHandle);
    impl Drop for TransportOwner {
        fn drop(&mut self) {
            self.0.close();
        }
    }
    let transport = TransportOwner(handle.clone());
    let result = async {
        let deadline =
            handshake_deadline.unwrap_or_else(|| tokio::time::Instant::now() + Duration::from_secs(10));
        let handshake = async {
            let mut control = inbound
                .recv()
                .await
                .ok_or(remote_exec_mux::MuxError::Closed)?;
            let guard = control.abort_guard();
            let hello = read_hello(&mut control).await?;
            let protocol_minor = remote_exec_proto::handshake::negotiate_minor(&hello)
                .map_err(|error| remote_exec_mux::MuxError::Protocol(error.to_string()))?;
            handle.bind_protocol_minor(protocol_minor).map_err(|previous| {
                remote_exec_mux::MuxError::Protocol(format!(
                    "mux link was already bound to protocol minor {previous}"
                ))
            })?;
            if !remote_exec_proto::identity::is_canonical_uuid(&hello.broker_id)
                || !registry.broker_expected(&hello.broker_id)
                || !registry.broker_allowed(&hello.broker_id)
                || authenticated_broker_id
                    .as_ref()
                    .is_some_and(|id| id != &hello.broker_id)
            {
                return Err(remote_exec_mux::MuxError::Protocol(
                    "invalid protocol or broker identity".into(),
                ));
            }
            let mut control = control;
            // A candidate neither fences an incumbent nor renews its retained owner.
            let observed = registry.current_connection(&hello.broker_id);
            let connection_id = uuid::Uuid::new_v4().to_string();
            let welcome = build_welcome(
                &state,
                &connection_id,
                daemon_id.as_deref(),
                protocol_minor,
            );
            write_welcome(&mut control, &welcome).await?;
            let (kind, body) = read_frame(&mut control).await?;
            if kind != MessageKind::Activate {
                return Err(remote_exec_mux::MuxError::Protocol(
                    "candidate requires Activate before business access".into(),
                ));
            }
            let activate: Activate =
                message_codec::decode::<msg::Activate>(&body, control.protocol_minor())?;
            if activate.connection_id != connection_id {
                return Err(remote_exec_mux::MuxError::Protocol(
                    "activation belongs to another candidate".into(),
                ));
            }
            Ok::<_, remote_exec_mux::MuxError>((control, guard, hello, connection_id, observed))
        };
        let result = tokio::select! {
            _ = shutdown.cancelled() => return Ok(()),
            result = tokio::time::timeout_at(deadline, handshake) => result,
        };
        let (mut control, mut control_guard, hello, connection_id, observed) = match result {
            Ok(Ok(value)) => value,
            Ok(Err(error)) => {
                return Err(error.into());
            }
            Err(error) => {
                return Err(anyhow::Error::new(error).context("mux candidate timed out"));
            }
        };
        if shutdown.is_cancelled() {
            return Ok(());
        }
        if tokio::time::Instant::now() >= deadline {
            anyhow::bail!("mux candidate activation timed out");
        }
        let connection_cancel = CancellationToken::new();
        let ownership = match registry
            .install(
                &hello.broker_id,
                &connection_id,
                observed.as_deref(),
                connection_cancel.clone(),
                &state,
            )
            .await
        {
            Ok(installed) => installed,
            Err(error) => {
                let _ = tokio::time::timeout_at(
                    deadline,
                    reply::send_error(&mut control_guard, &mut control, &error),
                )
                .await;
                return Err(error.into());
            }
        };
        // Commit is irreversible. A missing Activated response closes this new
        // transport; it does not resurrect the already fenced incumbent.
        let acknowledge = async {
            remote_exec_mux::write_message::<msg::Activated>(&mut control,
                &Activated {
                    connection_id: connection_id.clone(),
                },
            )
            .await?;
            control.shutdown().await?;
            Ok::<_, remote_exec_mux::MuxError>(())
        };
        let acknowledged = tokio::select! {
            _ = shutdown.cancelled() => false,
            _ = connection_cancel.cancelled() => false,
            result = tokio::time::timeout_at(deadline, acknowledge) => matches!(result, Ok(Ok(()))),
        };
        if !acknowledged {
            connection_cancel.cancel();
            handle.close();
            registry
                .remove(&hello.broker_id, &connection_id, &state)
                .await;
            anyhow::bail!("mux candidate activation acknowledgement failed");
        }
        control_guard.disarm();
        drop(control);
        on_activated();
        tracing::info!(broker_id = %hello.broker_id, connection_id = %connection_id, "mux connection activated");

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
                    if let Some(Err(error)) = completed {
                        if !error.is_cancelled() { tracing::error!(%error, "mux request task failed before completion"); }
                    }
                }
                stream = inbound.recv() => match stream {
                    Some(stream) => {
                        let mut stream = stream;
                        let state = state.clone();
                        let cancel = connection_cancel.clone();
                        let forwards = forwards.clone();
                        let ownership = ownership.clone();
                        #[cfg(feature = "transcript-sink")]
                        let registry = registry.clone();
                        let broker_id = hello.broker_id.clone();
                        requests.spawn(async move {
                            let mut guard = stream.abort_guard();
                            let frame = tokio::select! {
                                biased;
                                _ = cancel.cancelled() => return,
                                result = tokio::time::timeout(Duration::from_secs(10), read_frame(&mut stream)) => {
                                    match result {
                                        Ok(frame) => frame,
                                        Err(_) => { tracing::debug!("mux request preface timed out"); return; }
                                    }
                                }
                            };
                            if cancel.is_cancelled() { return; }
                            match frame {
                                Ok((kind @ (MessageKind::ForwardRegister | MessageKind::ForwardRemove), body)) => {
                                    let worker_state = state.clone();
                                    state.spawn_background_task("forward-management-stream", async move {
                                        serve_forward(&mut stream, guard, kind, &body, &forwards, &cancel, request_timeout).await;
                                        drop(worker_state);
                                        Ok(())
                                    }).await;
                                }
                                Ok((MessageKind::ForwardDial, body)) => {
                                    match message_codec::decode::<msg::ForwardDial>(&body, stream.protocol_minor()) {
                                        Ok(dial) => { guard.disarm(); forwards.handle_dial(stream, dial).await; },
                                        Err(error) => {
                                            tracing::debug!(%error, "invalid ForwardDial preface");
                                        }
                                    }
                                }
                                #[cfg(feature = "transcript-sink")]
                                Ok((MessageKind::TranscriptOpen, body)) => {
                                    match message_codec::decode::<msg::TranscriptOpen>(&body, stream.protocol_minor()) {
                                        Ok(open) => { registry.start_transcript_maintenance(&state).await; guard.disarm(); transcript::serve(stream, open, state, cancel, ownership, broker_id).await; },
                                        Err(error) => {
                                            reply::reject(&mut guard, &mut stream,
                                                &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                    format!("invalid TranscriptOpen preface: {error}")), &cancel).await;
                                        }
                                    }
                                }
                                #[cfg(not(feature = "transcript-sink"))]
                                Ok((MessageKind::TranscriptOpen, _)) => {
                                    reply::reject(&mut guard, &mut stream,
                                        &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::TranscriptSinkDisabled,
                                            "transcript sink was not compiled into this daemon"), &cancel).await;
                                }
                                Ok((MessageKind::ExecOpen, body)) => {
                                    let decoded = message_codec::decode::<msg::ExecOpen>(&body, stream.protocol_minor());
                                    drop(body);
                                    match decoded {
                                        Ok(open) => {
                                            let worker_state = state.clone();
                                            state.spawn_background_task("exec-output-stream", async move {
                                                guard.disarm();
                                                exec::serve_open(stream, open, worker_state, cancel, ownership, broker_id, request_timeout).await;
                                                Ok(())
                                            }).await;
                                        }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream,
                                            &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                format!("invalid exec open: {error}"))).await; }
                                    }
                                }
                                Ok((MessageKind::ExecRelease, body)) => {
                                    match message_codec::decode::<msg::ExecRelease>(&body, stream.protocol_minor()) {
                                        Ok(release) => {
                                            let worker_state = state.clone();
                                            state.spawn_background_task("exec-release-stream", async move {
                                                guard.disarm();
                                                exec::serve_release(stream, release, worker_state, cancel, ownership, broker_id).await;
                                                Ok(())
                                            }).await;
                                        }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream,
                                            &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                format!("invalid exec release: {error}"))).await; }
                                    }
                                }
                                Ok((MessageKind::ExecWriteStart, body)) => {
                                    match message_codec::decode::<msg::ExecWriteStart>(&body, stream.protocol_minor()) {
                                        Ok(start) => {
                                            let worker_state = state.clone();
                                            state.spawn_background_task("exec-stdin-stream", async move {
                                                guard.disarm();
                                                exec::serve_write(stream, start, worker_state, cancel, ownership, broker_id, request_timeout).await;
                                                Ok(())
                                            }).await;
                                        }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream,
                                            &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                format!("invalid exec input: {error}"))).await; }
                                    }
                                }
                                Ok((MessageKind::ExportOpen, body)) => {
                                    match message_codec::decode::<msg::ExportOpen>(&body, stream.protocol_minor()) {
                                        Ok(open) => { guard.disarm(); transfer::serve_export(stream, open, state, cancel).await; },
                                        Err(error) => {
                                            reply::reject(&mut guard, &mut stream,
                                                &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                    format!("invalid ExportOpen preface: {error}")), &cancel).await;
                                        }
                                    }
                                }
                                Ok((MessageKind::ImportOpen, body)) => {
                                    match message_codec::decode::<msg::ImportOpen>(&body, stream.protocol_minor()) {
                                        Ok(open) => { guard.disarm(); transfer::serve_import(stream, open, state, cancel).await; },
                                        Err(error) => {
                                            reply::reject(&mut guard, &mut stream,
                                                &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                                                    format!("invalid ImportOpen preface: {error}")), &cancel).await;
                                        }
                                    }
                                }
                                Ok((MessageKind::FileReadRequest, body)) => {
                                    match message_codec::decode::<msg::FileReadRequest>(&body, stream.protocol_minor()) {
                                        Ok(request) => { guard.disarm(); file::serve_read(stream, request, state, cancel, request_timeout).await; }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream, &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest, error.to_string())).await; }
                                    }
                                }
                                Ok((MessageKind::ImageReadRequest, body)) => {
                                    match message_codec::decode::<msg::ImageReadRequest>(&body, stream.protocol_minor()) {
                                        Ok(request) => { guard.disarm(); image::serve_read(stream, request, state, cancel, request_timeout).await; }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream, &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest, error.to_string())).await; }
                                    }
                                }
                                Ok((MessageKind::FileWriteStart, body)) => {
                                    match message_codec::decode::<msg::FileWriteStart>(&body, stream.protocol_minor()) {
                                        Ok(request) => { guard.disarm(); file::serve_write(stream, request, state, cancel, request_timeout).await; }
                                        Err(error) => { let _ = reply::send_error(&mut guard, &mut stream, &remote_exec_proto::error::Error::new(remote_exec_proto::rpc::RpcErrorCode::BadRequest, error.to_string())).await; }
                                    }
                                }
                                Ok((kind, body)) => {
                                    guard.disarm();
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

        connection_cancel.cancel();
        // Wake response writers as well as token-aware handlers before joining
        // them. A peer which stopped reading must not hold shutdown open.
        handle.close();
        // File destinations must join accepted physical writes on cancellation.
        // The request handlers observe this same token; aborting their futures
        // would discard that cleanup before Tokio's blocking I/O completes.
        while requests.join_next().await.is_some() {}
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
        Ok(())
    }.await;
    transport.0.close();
    transport.0.wait_closed().await;
    result
}

async fn serve_forward(
    stream: &mut remote_exec_mux::MuxStream,
    mut guard: remote_exec_mux::StreamAbortGuard,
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
        Ok(Ok(message)) => {
            tokio::select! {
                _ = cancel.cancelled() => {},
                result = remote_exec_mux::write_encoded(stream, message) => match result {
                    Ok(()) => reply::finish(&mut guard, stream).await,
                    Err(error) => tracing::debug!(%error, "forward management reply transport failed"),
                },
            }
        }
        Ok(Err(error)) => {
            let code = match error {
                remote_exec_mux::MuxError::Codec(_) | remote_exec_mux::MuxError::Protocol(_) => {
                    remote_exec_proto::rpc::RpcErrorCode::BadRequest
                }
                _ => remote_exec_proto::rpc::RpcErrorCode::Internal,
            };
            reply::reject(
                &mut guard,
                stream,
                &remote_exec_proto::error::Error::new(
                    code,
                    format!("forward management failed: {error}"),
                )
                .with_operation("forward_management"),
                cancel,
            )
            .await;
        }
        Err(_) => {
            reply::reject(
                &mut guard,
                stream,
                &remote_exec_proto::error::Error::new(
                    remote_exec_proto::rpc::RpcErrorCode::RequestTimeout,
                    "forward management request timed out",
                )
                .with_operation("forward_management"),
                cancel,
            )
            .await
        }
    }
}

async fn prepare_forward(
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: &[u8],
    forwards: &Arc<ForwardManager>,
) -> Result<message_codec::EncodedMessage, remote_exec_mux::MuxError> {
    use remote_exec_proto::generated::contract::MessageKind;
    let minor = forwards.protocol_minor();
    match kind {
        MessageKind::ForwardRegister => {
            let registration: ForwardRegister =
                message_codec::decode::<msg::ForwardRegister>(body, minor)
                    .map_err(remote_exec_mux::MuxError::Codec)?;
            let forward_id = registration.forward_id.clone();
            let registered = forwards.register(registration).await;
            let (listen_endpoint, error) = match registered {
                Ok(listen_endpoint) => (listen_endpoint, None),
                Err(error) => (None, Some(error)),
            };
            Ok(message_codec::encode::<msg::ForwardRegisterAck>(
                &ForwardRegisterAck {
                    forward_id,
                    listen_endpoint,
                    error: error.as_ref().map(remote_exec_mux::domain_to_wire),
                },
                minor,
            )?)
        }
        MessageKind::ForwardRemove => {
            let removal: ForwardRemove = message_codec::decode::<msg::ForwardRemove>(body, minor)
                .map_err(remote_exec_mux::MuxError::Codec)?;
            forwards.remove(&removal.forward_id).await;
            Ok(message_codec::encode::<msg::ForwardRemoveAck>(
                &ForwardRemoveAck {
                    forward_id: removal.forward_id,
                },
                minor,
            )?)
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

fn build_welcome(
    state: &AppState,
    connection_id: &str,
    daemon_id: Option<&str>,
    protocol_minor: u16,
) -> Welcome {
    let daemon_id = daemon_id
        .map(str::to_string)
        .unwrap_or_else(|| state.config().target.clone());
    let mut metadata = crate::target_info_response(state);
    metadata.daemon_id = daemon_id.clone();
    Welcome {
        protocol_minor,
        daemon_id,
        instance_id: remote_exec_proto::wire_contract::InstanceId(parse_instance_id(
            state.daemon_instance_id(),
        )),
        connection_id: connection_id.to_string(),
        metadata,
    }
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
        remote_exec_mux::write_message::<
            remote_exec_proto::generated::messages::message::ForwardRegister,
        >(
            &mut request,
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
        let guard = delayed.abort_guard();
        serve_forward(
            &mut delayed,
            guard,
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
