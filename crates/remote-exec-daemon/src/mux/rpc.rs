//! One-request RPC dispatch over a yamux stream.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{RpcOperation, write_error, write_response};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::{
    ExecStartRequest, ExecWriteRequest, FileEditRequest, FileReadRequest, FileWriteRequest,
    ImageReadRequest, PatchApplyRequest, RpcErrorCode,
};
use remote_exec_proto::wire_contract::ExecTerminateRequest;
use serde::Serialize;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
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
    let operation = match RpcOperation::from_request_kind(kind) {
        Some(operation) => operation,
        None => {
            let error = DomainError::new(
                RpcErrorCode::BadRequest,
                format!("unexpected request kind {}", kind.name()),
            );
            let _ = write_error(&mut stream, &error).await;
            return;
        }
    };
    let timeout = request_timeout;
    let dispatch = dispatch(&state, operation, &body, &ownership, &broker_id);
    tokio::pin!(dispatch);
    let mut probe = [0u8; 1];
    let outcome = tokio::time::timeout(timeout, async {
        let mut request_finished = false;
        loop {
            if request_finished {
                tokio::select! {
                    _ = cancel.cancelled() => return None,
                    _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return None,
                    result = &mut dispatch => return Some(result),
                }
            }
            tokio::select! {
                _ = cancel.cancelled() => return None,
                result = &mut dispatch => return Some(result),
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
                }
            }
        }
    })
    .await;

    match outcome {
        Ok(Some(Ok(value))) => {
            let _ = write_response(&mut stream, operation, &value).await;
        }
        Ok(Some(Err(error))) => {
            let _ = write_error(&mut stream, &error).await;
        }
        Ok(None) => return,
        Err(_) => {
            let error = DomainError::new(
                RpcErrorCode::RequestTimeout,
                format!("{operation:?} request exceeded {timeout:?}"),
            );
            let _ = write_error(&mut stream, &error).await;
        }
    }
    let _ = stream.shutdown().await;
}

async fn dispatch(
    state: &Arc<AppState>,
    operation: RpcOperation,
    body: &[u8],
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
) -> Result<serde_json::Value, DomainError> {
    match operation {
        RpcOperation::TargetInfo => to_value(crate::target_info_response(state)),
        RpcOperation::ExecStart => {
            let request = decode(operation, body)?;
            to_value(start_session(state, request, ownership, broker_id).await?)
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
        RpcOperation::ExecTerminate => {
            let request: ExecTerminateRequest = decode(operation, body)?;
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
            to_value(
                remote_exec_host::exec::exec_terminate_local(
                    state.clone(),
                    request.daemon_session_id,
                )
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
) -> Result<remote_exec_proto::rpc::ExecControlResponse, DomainError> {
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
    match remote_exec_host::exec::exec_start_local_for_owner(state.clone(), request, &owner_token)
        .await
    {
        Ok(response) => {
            if let Err(error) = ownership.record_session(broker_id, &response.daemon_session_id) {
                // Expiry can win while OS creation is already in progress.
                // Retire the late result before returning its reservation.
                state
                    .abandon_exec_session(&response.daemon_session_id)
                    .await;
                return Err(error);
            }
            reservation.commit();
            Ok(response)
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
        let Some((session_id, finished)) =
            state.exec_session_eviction_candidate(&owner_token).await
        else {
            return Err(DomainError::new(
                RpcErrorCode::ExecSessionLimitExceeded,
                "exec session capacity is exhausted and this broker has no evictable session",
            ));
        };
        let output = state.session_output(&session_id).await;
        if !finished {
            let terminated = state
                .terminate_exec_session(&session_id)
                .await
                .map_err(|error| {
                    DomainError::internal(RpcErrorCode::Internal, error.to_string())
                })?;
            if !terminated {
                return Err(DomainError::new(
                    RpcErrorCode::RequestTimeout,
                    format!("timed out waiting for exec session `{session_id}` to terminate"),
                ));
            }
        }
        if output
            .as_ref()
            .is_none_or(|output| output.attachment_count() == 0)
        {
            let retired_output = state.take_finished_exec_output(&session_id).await;
            ownership.release_session(&session_id);
            if let Some(output) = retired_output {
                output.cleanup().await;
            }
            force_owner_eviction = false;
            continue;
        }

        let mut attachment_changes = output.as_ref().map(|output| output.subscribe());
        let released = tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                if ownership.session_owner(&session_id).is_none() {
                    return true;
                }
                if output
                    .as_ref()
                    .is_none_or(|output| output.attachment_count() == 0)
                {
                    let retired_output = state.take_finished_exec_output(&session_id).await;
                    ownership.release_session(&session_id);
                    if let Some(output) = retired_output {
                        output.cleanup().await;
                    }
                    return true;
                }
                if let Some(changes) = attachment_changes.as_mut() {
                    if changes.changed().await.is_err() {
                        return false;
                    }
                } else {
                    return false;
                }
            }
        })
        .await
        .unwrap_or(false);
        if !released {
            return Err(DomainError::new(
                RpcErrorCode::RequestTimeout,
                format!(
                    "timed out waiting for exec session `{session_id}` eviction acknowledgement"
                ),
            ));
        }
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
