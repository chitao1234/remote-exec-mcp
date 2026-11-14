/// Yamux connection acceptance and RPC dispatch for the daemon.
mod exec;
mod forward;
mod registry;
mod rpc;
mod transcript;
mod transfer;

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{MuxState, read_frame, read_hello, start_server, write_json, write_welcome};
use remote_exec_proto::generated::contract::{MessageKind, PROTOCOL_VERSION};
use remote_exec_proto::wire_contract::{
    ExecAttach, ExportOpen, ForwardDial, ForwardRegister, ForwardRegisterAck, ForwardRemove,
    ForwardRemoveAck, ImportOpen, TranscriptOpen, Welcome,
};
use tokio::io::WriteHalf;
use tokio::sync::mpsc;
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
    if let Some(previous) =
        registry.install(&hello.broker_id, &connection_id, connection_cancel.clone())
    {
        tracing::error!(
            broker_id = %hello.broker_id,
            "broker opened a new connection while its previous connection was active; fencing the previous connection (same-broker-id contention)"
        );
        previous.cancel();
    }

    let welcome = build_welcome(&state, &connection_id, daemon_id.as_deref());
    if let Err(error) = write_welcome(&mut control, &welcome).await {
        tracing::warn!(%error, "failed to write mux welcome");
        registry.remove(&hello.broker_id, &connection_id);
        return false;
    }
    tracing::info!(
        broker_id = %hello.broker_id,
        connection_id = %connection_id,
        "mux connection established"
    );

    let handle = Arc::new(handle);
    let ownership = registry.ownership().clone();
    let forwards = Arc::new(ForwardManager::new(
        handle.clone(),
        connection_cancel.clone(),
        connection_id.clone(),
        hello.broker_id.clone(),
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
    let (mut control_reader, mut control_writer) = tokio::io::split(control);
    let (control_tx, mut control_rx) = mpsc::channel(16);
    let control_reader_task = tokio::spawn(async move {
        loop {
            let frame = remote_exec_mux::read_frame(&mut control_reader).await;
            let ended = frame.is_err();
            if control_tx.send(frame).await.is_err() || ended {
                break;
            }
        }
    });
    let mut requests = JoinSet::new();
    loop {
        tokio::select! {
            _ = shutdown.cancelled() => break,
            _ = connection_cancel.cancelled() => break,
            changed = connection_state.changed() => {
                if changed.is_err() || matches!(&*connection_state.borrow(), MuxState::Closed(_)) {
                    break;
                }
            }
            stream = inbound.recv() => match stream {
                Some(mut stream) => {
                    let state = state.clone();
                    let cancel = connection_cancel.clone();
                    let forwards = forwards.clone();
                    let ownership = ownership.clone();
                    let broker_id = hello.broker_id.clone();
                    requests.spawn(async move {
                        match read_frame(&mut stream).await {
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
                            Ok((MessageKind::ExecAttach, body)) => {
                                match serde_json::from_slice::<ExecAttach>(&body) {
                                    Ok(attach) => exec::serve_attach(stream, attach, state, cancel, ownership, broker_id).await,
                                    Err(error) => {
                                        tracing::debug!(%error, "invalid ExecAttach preface");
                                    }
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
            frame = control_rx.recv() => {
                match frame {
                    Some(Ok((kind, body))) => {
                        if let Err(error) =
                            handle_control(&mut control_writer, kind, &body, &forwards).await
                        {
                            tracing::debug!(%error, "mux control stream ended");
                            break;
                        }
                    }
                    Some(Err(error)) => {
                        tracing::debug!(%error, "mux control stream read failed");
                        break;
                    }
                    None => break,
                }
            }
        }
    }

    control_reader_task.abort();
    requests.abort_all();
    connection_cancel.cancel();
    forwards.release_all().await;
    drop(handle);
    registry.remove(&hello.broker_id, &connection_id);
    tracing::info!(
        broker_id = %hello.broker_id,
        connection_id = %connection_id,
        "mux connection closed"
    );
    true
}

async fn handle_control(
    control: &mut WriteHalf<remote_exec_mux::MuxStream>,
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: &[u8],
    forwards: &ForwardManager,
) -> Result<(), remote_exec_mux::MuxError> {
    use remote_exec_proto::generated::contract::MessageKind;
    match kind {
        MessageKind::Ping => {
            let ping: remote_exec_proto::wire_contract::ControlPing =
                serde_json::from_slice(body).map_err(remote_exec_mux::MuxError::Json)?;
            write_json(control, MessageKind::Pong, &ping).await?;
        }
        MessageKind::Pong => {}
        MessageKind::ForwardRegister => {
            let registration: ForwardRegister =
                serde_json::from_slice(body).map_err(remote_exec_mux::MuxError::Json)?;
            let forward_id = registration.forward_id.clone();
            let registered = forwards.register(registration).await;
            let (listen_endpoint, error) = match registered {
                Ok(listen_endpoint) => (listen_endpoint, None),
                Err(error) => (None, Some(error)),
            };
            write_json(
                control,
                MessageKind::ForwardRegisterAck,
                &ForwardRegisterAck {
                    forward_id,
                    listen_endpoint,
                    error: error.as_ref().map(remote_exec_mux::domain_to_wire),
                },
            )
            .await?;
        }
        MessageKind::ForwardRemove => {
            let removal: ForwardRemove =
                serde_json::from_slice(body).map_err(remote_exec_mux::MuxError::Json)?;
            forwards.remove(&removal.forward_id).await;
            write_json(
                control,
                MessageKind::ForwardRemoveAck,
                &ForwardRemoveAck {
                    forward_id: removal.forward_id,
                },
            )
            .await?;
        }
        MessageKind::Error => {
            tracing::debug!("broker sent a control-stream error");
        }
        other => {
            return Err(remote_exec_mux::MuxError::Protocol(format!(
                "unexpected control message {}",
                other.name()
            )));
        }
    }
    Ok(())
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
