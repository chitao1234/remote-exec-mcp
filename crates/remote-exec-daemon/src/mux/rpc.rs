//! One-request RPC dispatch over a yamux stream.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::{RpcOperation, write_error, write_response};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::{
    ExecStartRequest, ExecWriteRequest, FileEditRequest, FileReadRequest, FileWriteRequest,
    ImageReadRequest, PatchApplyRequest, RpcErrorCode,
};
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
            let mut request: ExecStartRequest = decode(operation, body)?;
            let admission = ownership.admit_start(broker_id, request.creation_id.as_deref())?;
            if let Some(existing) = admission.existing_daemon_session_id {
                let write = ExecWriteRequest {
                    daemon_session_id: existing.clone(),
                    chars: String::new(),
                    yield_time_ms: Some(0),
                    max_output_tokens: request.max_output_tokens,
                    pty_size: None,
                };
                let response =
                    remote_exec_host::exec::exec_write_local(state.clone(), write).await?;
                if !response.running() {
                    ownership.release_session(&existing);
                }
                return to_value(response);
            }
            request.creation_id = request.creation_id.take();
            let creation_id = request.creation_id.clone();
            match remote_exec_host::exec::exec_start_local(state.clone(), request).await {
                Ok(response) => {
                    if let Some(daemon_session_id) = response.daemon_session_id() {
                        ownership.record_started_session(
                            broker_id,
                            creation_id.as_deref(),
                            daemon_session_id,
                        );
                        if let Some(reservation) = admission.reservation {
                            reservation.commit();
                        }
                    } else if let Some(creation_id) = creation_id.as_deref() {
                        ownership.abandon_creation(creation_id);
                    }
                    to_value(response)
                }
                Err(error) => {
                    if let Some(creation_id) = creation_id.as_deref() {
                        ownership.abandon_creation(creation_id);
                    }
                    Err(error)
                }
            }
        }
        RpcOperation::ExecWrite => {
            let request: ExecWriteRequest = decode(operation, body)?;
            if state.config().allow_exec
                && ownership
                    .session_owner(&request.daemon_session_id)
                    .is_some()
                && !ownership.check_session(broker_id, &request.daemon_session_id)
            {
                return Err(DomainError::new(
                    RpcErrorCode::Unauthorized,
                    "session belongs to another broker",
                ));
            }
            let session_id = request.daemon_session_id.clone();
            let response = remote_exec_host::exec::exec_write_local(state.clone(), request).await?;
            if !response.running() {
                ownership.release_session(&session_id);
            }
            to_value(response)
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
