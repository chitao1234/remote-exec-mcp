//! One-request RPC dispatch over a yamux stream.

use std::sync::Arc;

use remote_exec_mux::{RpcOperation, write_error, write_response};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::{
    ExecStartRequest, ExecWriteRequest, FileEditRequest, FileReadRequest, FileWriteRequest,
    ImageReadRequest, PatchApplyRequest, RpcErrorCode,
};
use serde::Serialize;
use tokio::io::AsyncWriteExt;
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(crate) async fn handle_frame(
    mut stream: remote_exec_mux::MuxStream,
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: Vec<u8>,
    state: Arc<AppState>,
    cancel: CancellationToken,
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
    match dispatch(&state, operation, &body).await {
        Ok(value) => {
            let _ = write_response(&mut stream, operation, &value).await;
        }
        Err(error) => {
            let _ = write_error(&mut stream, &error).await;
        }
    }
    let _ = stream.shutdown().await;
}

async fn dispatch(
    state: &Arc<AppState>,
    operation: RpcOperation,
    body: &[u8],
) -> Result<serde_json::Value, DomainError> {
    match operation {
        RpcOperation::TargetInfo => to_value(crate::target_info_response(state)),
        RpcOperation::ExecStart => {
            let request: ExecStartRequest = decode(operation, body)?;
            to_value(remote_exec_host::exec::exec_start_local(state.clone(), request).await?)
        }
        RpcOperation::ExecWrite => {
            let request: ExecWriteRequest = decode(operation, body)?;
            to_value(remote_exec_host::exec::exec_write_local(state.clone(), request).await?)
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
