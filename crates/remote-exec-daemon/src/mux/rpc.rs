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

const EXEC_RPC_TIMEOUT_MARGIN: Duration = Duration::from_secs(5);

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
    let _ = cancel;
    let timeout = operation_timeout(operation, &body, request_timeout);
    let dispatch = dispatch(&state, operation, &body, &ownership, &broker_id);
    tokio::pin!(dispatch);
    let mut probe = [0u8; 1];
    let outcome = tokio::time::timeout(timeout, async {
        tokio::select! {
            result = &mut dispatch => Some(result),
            read = stream.read(&mut probe) => {
                let _ = read;
                None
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

fn operation_timeout(operation: RpcOperation, body: &[u8], base: Duration) -> Duration {
    if !matches!(operation, RpcOperation::ExecStart | RpcOperation::ExecWrite) {
        return base;
    }
    #[derive(serde::Deserialize)]
    struct YieldTime {
        #[serde(default)]
        yield_time_ms: Option<u64>,
    }
    let Ok(yield_time) = serde_json::from_slice::<YieldTime>(body) else {
        return base;
    };
    let Some(yield_time_ms) = yield_time.yield_time_ms else {
        return base;
    };
    base.max(Duration::from_millis(yield_time_ms).saturating_add(EXEC_RPC_TIMEOUT_MARGIN))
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
            let request: ExecStartRequest = decode(operation, body)?;
            let reservation = loop {
                match ownership.reserve_session(broker_id) {
                    Ok(reservation) => break reservation,
                    Err(error)
                        if error.code.as_str()
                            == RpcErrorCode::ExecSessionLimitExceeded.wire_value() =>
                    {
                        ensure_session_capacity(state, ownership, broker_id, true).await?;
                    }
                    Err(error) => return Err(error),
                }
            };
            ensure_session_capacity(state, ownership, broker_id, false).await?;
            match remote_exec_host::exec::exec_start_local_for_owner(
                state.clone(),
                request,
                broker_id,
            )
            .await
            {
                Ok(response) => {
                    if let Some(daemon_session_id) = response.daemon_session_id() {
                        ownership.record_session(broker_id, daemon_session_id);
                        reservation.commit();
                    }
                    to_value(response)
                }
                Err(mut error) => {
                    if error.code.as_str() == RpcErrorCode::ExecSessionLimitExceeded.wire_value() {
                        let same_owner_sessions = ownership.registered_session_count(broker_id);
                        error.details["same_owner_sessions"] =
                            serde_json::Value::from(same_owner_sessions);
                    }
                    Err(error)
                }
            }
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

async fn ensure_session_capacity(
    state: &Arc<AppState>,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    mut force_owner_eviction: bool,
) -> Result<(), DomainError> {
    loop {
        let (session_count, pending_count, limit) = state.exec_session_capacity().await;
        let global_full = session_count + pending_count >= limit;
        if !global_full && !force_owner_eviction {
            return Ok(());
        }
        let Some((session_id, finished)) = state.exec_session_eviction_candidate(broker_id).await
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
            state.retire_exec_session(&session_id).await;
            ownership.release_session(&session_id);
            force_owner_eviction = false;
            continue;
        }

        let released = tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                if ownership.session_owner(&session_id).is_none() {
                    return true;
                }
                tokio::time::sleep(Duration::from_millis(20)).await;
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

#[cfg(test)]
mod tests {
    use super::{EXEC_RPC_TIMEOUT_MARGIN, operation_timeout};
    use remote_exec_mux::RpcOperation;
    use std::time::Duration;

    #[test]
    fn bounded_rpc_timeout_uses_the_daemon_cap() {
        let body = br#"{"path":"x","limit":1,"max_bytes":1024}"#;
        assert_eq!(
            operation_timeout(RpcOperation::FileRead, body, Duration::from_millis(300_000)),
            Duration::from_millis(300_000)
        );
    }

    #[test]
    fn exec_timeout_extends_for_long_yields() {
        let body = br#"{"cmd":"x","yield_time_ms":600000}"#;
        assert_eq!(
            operation_timeout(
                RpcOperation::ExecStart,
                body,
                Duration::from_millis(300_000)
            ),
            Duration::from_millis(600_000) + EXEC_RPC_TIMEOUT_MARGIN
        );
    }
}
