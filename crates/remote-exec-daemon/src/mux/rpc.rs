//! One-request RPC dispatch over a yamux stream.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{RpcOperation, write_frame};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::id_tlv::value::{self, Value};
use remote_exec_proto::rpc::{
    ExecStartRequest, ExecWriteRequest, FileEditRequest, FileReadRequest, FileWriteRequest,
    ImageReadRequest, PatchApplyRequest, RpcErrorCode,
};
use remote_exec_proto::wire_contract::ExecStop;
use tokio::io::AsyncReadExt;
use tokio_util::sync::CancellationToken;

use crate::AppState;

#[allow(
    clippy::too_many_arguments,
    reason = "mux request dispatch threads connection identity alongside the stream"
)]
pub(crate) async fn handle_frame(
    mut stream: remote_exec_mux::MuxStream,
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: Vec<u8>,
    state: Arc<AppState>,
    cancel: CancellationToken,
    request_timeout: Duration,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    let operation = match RpcOperation::from_request_kind(kind) {
        Some(operation) => operation,
        None => {
            let error = DomainError::new(
                RpcErrorCode::BadRequest,
                format!("unexpected request kind {}", kind.name()),
            );
            let _ = guard.reject_ref(&mut stream, &error).await;
            return;
        }
    };
    let timeout = request_timeout;
    let dispatch = dispatch(
        &state, operation, &body, &ownership, &broker_id, &cancel, minor,
    );
    tokio::pin!(dispatch);
    let mut probe = [0u8; 1];
    let outcome = tokio::time::timeout(timeout, async {
        let mut request_finished = false;
        loop {
            if request_finished {
                tokio::select! {
                    biased;
                    _ = cancel.cancelled() => return None,
                    _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return None,
                    result = &mut dispatch => return Some(result),
                }
            }
            tokio::select! {
                biased;
                _ = cancel.cancelled() => return None,
                read = stream.read(&mut probe) => {
                    match read {
                        // A complete request followed by FIN only closes its
                        // input half; the peer still receives the RPC response.
                        Ok(0) => {
                            if stream.get_ref().get_ref().is_closed() { return None; }
                            request_finished = true;
                        },
                        // Extra input is not another request on this stream.
                        // A reset/read failure abandons the bounded handler.
                        Ok(_) | Err(_) => return None,
                    }
                },
                result = &mut dispatch => return Some(result),
            }
        }
    })
    .await;

    match outcome {
        Ok(Some(Ok(value))) => {
            if write_frame(&mut stream, operation.response_kind(), &value)
                .await
                .is_ok()
            {
                guard.disarm();
            }
        }
        Ok(Some(Err(error))) => {
            let _ = guard.reject_ref(&mut stream, &error).await;
        }
        Ok(None) => {}
        Err(_) => {
            let error = DomainError::new(
                RpcErrorCode::RequestTimeout,
                format!("{operation:?} request exceeded {timeout:?}"),
            );
            let _ = guard.reject_ref(&mut stream, &error).await;
        }
    }
}

async fn dispatch(
    state: &Arc<AppState>,
    operation: RpcOperation,
    body: &[u8],
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    cancel: &CancellationToken,
    minor: u16,
) -> Result<Vec<u8>, DomainError> {
    if cancel.is_cancelled() {
        return Err(DomainError::new(
            RpcErrorCode::DaemonUnavailable,
            "connection lease has ended",
        ));
    }
    match operation {
        RpcOperation::ExecOpen | RpcOperation::ExecRelease => Err(DomainError::new(
            RpcErrorCode::BadRequest,
            "exec output/release requires its dedicated stream owner",
        )),
        RpcOperation::ExecWrite => {
            let request: ExecWriteRequest = value::decode(body, minor)
                .map_err(|error| DomainError::new(RpcErrorCode::BadRequest, error.to_string()))?;
            let owner = ownership.exec_owner(broker_id)?;
            let response = remote_exec_host::exec::exec_write_for_owner(
                state.clone(),
                request,
                owner,
                cancel.clone(),
            )
            .await?;
            value::encode(&response, minor)
                .map_err(|error| DomainError::internal(RpcErrorCode::Internal, error.to_string()))
        }
        RpcOperation::ExecStop => {
            let request: ExecStop = value::decode(body, minor)
                .map_err(|error| DomainError::new(RpcErrorCode::BadRequest, error.to_string()))?;
            let owner = ownership.exec_owner(broker_id)?;
            let response = remote_exec_host::exec::exec_stop_for_owner(
                state.clone(),
                request.daemon_session_id,
                &owner,
                cancel,
            )
            .await?;
            value::encode(&response, minor)
                .map_err(|error| DomainError::internal(RpcErrorCode::Internal, error.to_string()))
        }
        RpcOperation::PatchApply => {
            let request: PatchApplyRequest = decode(operation, body, minor)?;
            encode(
                remote_exec_host::patch::apply_patch_local(state.clone(), request).await?,
                minor,
            )
        }
        RpcOperation::ImageRead => {
            let request: ImageReadRequest = decode(operation, body, minor)?;
            encode(
                remote_exec_host::image::read_image_local(state.clone(), request).await?,
                minor,
            )
        }
        RpcOperation::FileRead => {
            let request: FileReadRequest = decode(operation, body, minor)?;
            encode(
                remote_exec_host::file::read_file_local(state.clone(), request).await?,
                minor,
            )
        }
        RpcOperation::FileWrite => {
            let request: FileWriteRequest = decode(operation, body, minor)?;
            encode(
                remote_exec_host::file::write_file_local(state.clone(), request).await?,
                minor,
            )
        }
        RpcOperation::FileEdit => {
            let request: FileEditRequest = decode(operation, body, minor)?;
            encode(
                remote_exec_host::file::edit_file_local(state.clone(), request).await?,
                minor,
            )
        }
    }
}

pub(crate) async fn start_session(
    state: &Arc<AppState>,
    request: ExecStartRequest,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    cancel: &CancellationToken,
) -> Result<
    (
        remote_exec_proto::rpc::ExecControlResponse,
        remote_exec_host::exec::session::SessionCreationInterest,
    ),
    DomainError,
> {
    let prepared = remote_exec_host::exec::prepare_exec_start(state, &request)?;
    let owner = ownership.exec_owner(broker_id)?;
    remote_exec_host::exec::exec_start_prepared_local_for_owner(
        state.clone(),
        prepared,
        &owner,
        cancel,
    )
    .await
}

fn decode<T: Value>(operation: RpcOperation, body: &[u8], minor: u16) -> Result<T, DomainError> {
    value::decode(body, minor).map_err(|error| {
        DomainError::new(
            RpcErrorCode::BadRequest,
            format!("invalid {operation:?} request body: {error}"),
        )
    })
}

fn encode<T: Value>(response: T, minor: u16) -> Result<Vec<u8>, DomainError> {
    value::encode(&response, minor).map_err(|error| {
        DomainError::internal(
            RpcErrorCode::Internal,
            format!("failed to encode RPC response: {error}"),
        )
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::TranscriptOpen;

    #[cfg(unix)]
    #[tokio::test]
    async fn ended_connection_cannot_retire_a_source_during_capacity_admission() {
        let dir = tempfile::tempdir().unwrap();
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "lease-test", "daemon_id": "lease-test",
            "default_workdir": dir.path(), "max_open_sessions": 1,
            "exec_replay": { "dir": dir.path().join("replay") },
        }))
        .unwrap();
        let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
        let ownership = crate::ownership::Ownership::new(Default::default());
        let request = || ExecStartRequest {
            cmd: "sleep 30".into(),
            workdir: None,
            shell: None,
            tty: false,
            login: Some(false),
        };
        let active = CancellationToken::new();
        let (source, creation) = start_session(&state, request(), &ownership, "broker", &active)
            .await
            .unwrap();
        drop(creation);
        let output = state
            .session_output(&source.daemon_session_id)
            .await
            .unwrap();
        let stale_connection = CancellationToken::new();
        stale_connection.cancel();
        let error =
            match start_session(&state, request(), &ownership, "broker", &stale_connection).await {
                Ok(_) => panic!("stale connection started a source"),
                Err(error) => error,
            };
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::DaemonUnavailable.wire_value()
        );
        let mut changes = output.subscribe();
        assert!(
            tokio::time::timeout(Duration::from_millis(100), changes.changed())
                .await
                .is_err(),
            "failed stale admission must not stop or retire the existing source"
        );
        assert!(
            state
                .session_output(&source.daemon_session_id)
                .await
                .is_some()
        );
        state
            .evict_exec_session(&source.daemon_session_id)
            .await
            .unwrap();
        state.join_background_tasks().await;
    }

    #[tokio::test]
    async fn ended_connection_lease_cannot_start_file_or_transcript_work() {
        let dir = tempfile::tempdir().unwrap();
        let output_dir = dir.path().join("transcripts");
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "lease-test",
            "daemon_id": "lease-test",
            "default_workdir": dir.path(),
            "exec_replay": { "dir": dir.path().join("replay") },
            "exec_output": { "dir": output_dir },
        }))
        .unwrap();
        let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
        state.set_transcript_config(config.exec_output);
        let path = dir.path().join("replacement-data.txt");
        std::fs::write(&path, "current connection data").unwrap();
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _client_inbound, _) =
            remote_exec_mux::start_client(Box::new(client_io), yamux::Config::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), yamux::Config::default());
        let cancel = CancellationToken::new();
        cancel.cancel();
        let ownership = crate::ownership::Ownership::new(Default::default());
        for kind in [MessageKind::FileWriteRequest, MessageKind::TranscriptOpen] {
            let mut request = client.open_stream().await.unwrap();
            let body = if kind == MessageKind::FileWriteRequest {
                remote_exec_test_support::wire_fixture::encode(&FileWriteRequest {
                    path: path.to_string_lossy().into_owned(),
                    content: "stale connection overwrite".into(),
                    max_bytes: 1024,
                })
                .unwrap()
            } else {
                remote_exec_test_support::wire_fixture::encode(&TranscriptOpen {
                    public_session_id: "stale-transcript".into(),
                })
                .unwrap()
            };
            remote_exec_mux::write_frame(&mut request, kind, &body)
                .await
                .unwrap();
            let mut delayed = inbound.recv().await.unwrap();
            let (kind, body) = remote_exec_mux::read_frame(&mut delayed).await.unwrap();
            if kind == MessageKind::FileWriteRequest {
                handle_frame(
                    delayed,
                    kind,
                    body,
                    state.clone(),
                    cancel.clone(),
                    Duration::from_secs(1),
                    ownership.clone(),
                    "broker".into(),
                )
                .await;
            } else {
                super::super::transcript::serve(
                    delayed,
                    remote_exec_test_support::wire_fixture::decode(&body).unwrap(),
                    state.clone(),
                    cancel.clone(),
                    ownership.clone(),
                    "broker".into(),
                )
                .await;
            }
        }
        assert_eq!(
            std::fs::read_to_string(path).unwrap(),
            "current connection data"
        );
        assert!(
            !output_dir.exists(),
            "an expired connection must not initialize the transcript store"
        );
        client.close();
        server.close();
        client.wait_closed().await;
        server.wait_closed().await;
    }
}
