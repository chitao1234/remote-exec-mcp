//! One-request RPC dispatch over a yamux stream.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{RpcOperation, write_response};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::{
    ExecStartRequest, ExecWriteRequest, FileEditRequest, FileReadRequest, FileWriteRequest,
    ImageReadRequest, PatchApplyRequest, RpcErrorCode,
};
use remote_exec_proto::wire_contract::ExecStop;
use serde::Serialize;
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
    let dispatch = dispatch(&state, operation, &body, &ownership, &broker_id, &cancel);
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
            if write_response(&mut stream, operation, &value).await.is_ok() {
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
) -> Result<serde_json::Value, DomainError> {
    if cancel.is_cancelled() {
        return Err(DomainError::new(
            RpcErrorCode::DaemonUnavailable,
            "connection lease has ended",
        ));
    }
    match operation {
        RpcOperation::TargetInfo => to_value(crate::target_info_response(state)),
        RpcOperation::ExecOpen | RpcOperation::ExecRelease => Err(DomainError::new(
            RpcErrorCode::BadRequest,
            "exec output/release requires its dedicated stream owner",
        )),
        RpcOperation::ExecActivity => {
            let request: remote_exec_proto::wire_contract::ExecActivity = decode(operation, body)?;
            if super::exec::authorize_source(
                state,
                ownership,
                broker_id,
                &request.daemon_session_id,
            )
            .await?
            .is_none()
            {
                return Err(DomainError::new(
                    RpcErrorCode::UnknownSession,
                    "Unknown daemon session",
                ));
            }
            state.touch_exec_session(&request.daemon_session_id).await;
            to_value(remote_exec_proto::wire_contract::ExecActivityAck {})
        }
        RpcOperation::ExecWrite => {
            let request: ExecWriteRequest = decode(operation, body)?;
            if state.config().allow_exec {
                match ownership.session_owner(&request.daemon_session_id) {
                    None => {
                        return Err(DomainError::new(
                            RpcErrorCode::UnknownSession,
                            "Unknown daemon session",
                        ));
                    }
                    Some(owner) if owner != broker_id => {
                        return Err(DomainError::new(
                            RpcErrorCode::Unauthorized,
                            "session belongs to another broker",
                        ));
                    }
                    Some(_) => {}
                }
            }
            let response = remote_exec_host::exec::exec_write_local(state.clone(), request).await?;
            to_value(response)
        }
        RpcOperation::ExecStop => {
            let request: ExecStop = decode(operation, body)?;
            if super::exec::authorize_source(
                state,
                ownership,
                broker_id,
                &request.daemon_session_id,
            )
            .await?
            .is_none()
            {
                return Err(DomainError::new(
                    RpcErrorCode::UnknownSession,
                    "Unknown daemon session",
                ));
            }
            to_value(
                remote_exec_host::exec::exec_stop_local(state.clone(), request.daemon_session_id)
                    .await?,
            )
        }
        RpcOperation::PatchApply => {
            let request: PatchApplyRequest = decode(operation, body)?;
            to_value(remote_exec_host::patch::apply_patch_local(state.clone(), request).await?)
        }
        RpcOperation::ImageRead => {
            let request: ImageReadRequest = decode(operation, body)?;
            to_value(remote_exec_host::image::read_image_local(state.clone(), request).await?)
        }
        RpcOperation::FileRead => {
            let request: FileReadRequest = decode(operation, body)?;
            to_value(remote_exec_host::file::read_file_local(state.clone(), request).await?)
        }
        RpcOperation::FileWrite => {
            let request: FileWriteRequest = decode(operation, body)?;
            to_value(remote_exec_host::file::write_file_local(state.clone(), request).await?)
        }
        RpcOperation::FileEdit => {
            let request: FileEditRequest = decode(operation, body)?;
            to_value(remote_exec_host::file::edit_file_local(state.clone(), request).await?)
        }
    }
}

pub(crate) async fn start_session(
    state: &Arc<AppState>,
    request: ExecStartRequest,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
) -> Result<
    (
        remote_exec_proto::rpc::ExecControlResponse,
        remote_exec_host::exec::session::SessionCreationInterest,
    ),
    DomainError,
> {
    let prepared = remote_exec_host::exec::prepare_exec_start(state, &request)?;
    let owner_token = ownership.owner_token(broker_id)?;
    let reservation = loop {
        match ownership.reserve_session(broker_id) {
            Ok(reservation) => break reservation,
            Err(error)
                if error.code.as_str() == RpcErrorCode::ExecSessionLimitExceeded.wire_value() =>
            {
                ensure_session_capacity(state, ownership, broker_id, true).await?;
            }
            Err(error) => return Err(error),
        }
    };
    ensure_session_capacity(state, ownership, broker_id, false).await?;
    match remote_exec_host::exec::exec_start_prepared_local_for_owner(
        state.clone(),
        prepared,
        &owner_token,
    )
    .await
    {
        Ok((response, creation)) => {
            if let Err(error) = ownership.record_session(broker_id, &response.daemon_session_id) {
                // Expiry can win while OS creation is already in progress.
                // Retire the late result before returning its reservation.
                state
                    .abandon_exec_session(&response.daemon_session_id)
                    .await;
                return Err(error);
            }
            reservation.commit();
            Ok((response, creation))
        }
        Err(mut error) => {
            if error.code.as_str() == RpcErrorCode::ExecSessionLimitExceeded.wire_value() {
                let same_owner_sessions = ownership.registered_session_count(broker_id);
                error.details["same_owner_sessions"] = serde_json::Value::from(same_owner_sessions);
            }
            Err(error)
        }
    }
}

async fn ensure_session_capacity(
    state: &Arc<AppState>,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    mut force_owner_eviction: bool,
) -> Result<(), DomainError> {
    let owner_token = ownership.owner_token(broker_id)?;
    loop {
        ownership.owner_token(broker_id)?;
        let (session_count, pending_count, limit) = state.exec_session_capacity().await;
        let global_full = session_count + pending_count >= limit;
        if !global_full && !force_owner_eviction {
            return Ok(());
        }
        let retired_ownership = ownership.clone();
        let Some(retirement) = state
            .begin_exec_capacity_retirement(&owner_token, move |session_id| {
                // This callback belongs to the accepted retirement owner, not its
                // incoming request waiter. Source capacity has actually been freed.
                retired_ownership.release_session(session_id);
            })
            .await
        else {
            return Err(DomainError::new(
                RpcErrorCode::ExecSessionLimitExceeded,
                "exec session capacity is exhausted and this broker has no evictable session",
            ));
        };
        tokio::time::timeout(Duration::from_secs(10), retirement.wait()).await.map_err(|_| {
            DomainError::new(RpcErrorCode::RequestTimeout,
                format!("timed out waiting for exec session `{}` eviction acknowledgement; cleanup continues", retirement.session_id()))
        })?;
        force_owner_eviction = false;
    }
}

fn decode<T: serde::de::DeserializeOwned>(
    operation: RpcOperation,
    body: &[u8],
) -> Result<T, DomainError> {
    serde_json::from_slice(body).map_err(|error| {
        DomainError::new(
            RpcErrorCode::BadRequest,
            format!("invalid {operation:?} request body: {error}"),
        )
    })
}

fn to_value<T: Serialize>(value: T) -> Result<serde_json::Value, DomainError> {
    serde_json::to_value(value).map_err(|error| {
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
                serde_json::to_vec(&FileWriteRequest {
                    path: path.to_string_lossy().into_owned(),
                    content: "stale connection overwrite".into(),
                    max_bytes: 1024,
                })
                .unwrap()
            } else {
                serde_json::to_vec(&TranscriptOpen {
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
                    serde_json::from_slice(&body).unwrap(),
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
