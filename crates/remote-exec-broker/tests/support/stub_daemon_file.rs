use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse,
};

use super::StubDaemonState;
use remote_exec_proto::error::Error as DomainError;

#[derive(Debug, Clone)]
pub enum StubFileReadResponse {
    Success(FileReadResponse),
    Error(DomainError),
}

#[derive(Debug, Clone)]
pub enum StubFileWriteResponse {
    Success(FileWriteResponse),
    Error(DomainError),
}

#[derive(Debug, Clone)]
pub enum StubFileEditResponse {
    Success(FileEditResponse),
    Error(DomainError),
}

pub(crate) async fn set_file_read_response(
    state: &StubDaemonState,
    response: StubFileReadResponse,
) {
    *state.file_read_response.lock().await = response;
}

pub(crate) async fn set_file_write_response(
    state: &StubDaemonState,
    response: StubFileWriteResponse,
) {
    *state.file_write_response.lock().await = response;
}

pub(crate) async fn set_file_edit_response(
    state: &StubDaemonState,
    response: StubFileEditResponse,
) {
    *state.file_edit_response.lock().await = response;
}

pub(super) async fn file_read(
    state: StubDaemonState,
    req: FileReadRequest,
) -> Result<FileReadResponse, DomainError> {
    *state.last_file_read_request.lock().await = Some(req);
    match state.file_read_response.lock().await.clone() {
        StubFileReadResponse::Success(response) => Ok(response),
        StubFileReadResponse::Error(error) => Err(error),
    }
}

pub(super) async fn file_write(
    state: StubDaemonState,
    req: FileWriteRequest,
) -> Result<FileWriteResponse, DomainError> {
    *state.last_file_write_request.lock().await = Some(req);
    match state.file_write_response.lock().await.clone() {
        StubFileWriteResponse::Success(response) => Ok(response),
        StubFileWriteResponse::Error(error) => Err(error),
    }
}

// Stubs retain logical requests for assertions. Production destinations consume
// each data frame directly instead of collecting this test-only buffer.
pub(super) async fn read_file_write(
    stream: &mut remote_exec_mux::MuxStream,
    start: remote_exec_proto::wire_contract::FileWriteStart,
) -> Result<FileWriteRequest, DomainError> {
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::rpc::RpcErrorCode;
    let invalid = |message: String| DomainError::new(RpcErrorCode::BadRequest, message);
    let mut content = Vec::new();
    loop {
        match remote_exec_mux::read_frame_piece(stream).await {
            Ok(piece) if piece.kind == MessageKind::RawData => {
                if piece.body.len() as u64
                    > start.content_bytes.saturating_sub(content.len() as u64)
                {
                    return Err(invalid("file write exceeds declared length".into()));
                }
                content.extend_from_slice(&piece.body);
            }
            Err(remote_exec_mux::FrameError::Eof) => {
                if content.len() as u64 != start.content_bytes {
                    return Err(invalid("file write ended before declared length".into()));
                }
                return Ok(FileWriteRequest {
                    path: start.path,
                    content: String::from_utf8(content)
                        .map_err(|error| invalid(error.to_string()))?,
                    max_bytes: start.max_bytes,
                });
            }
            Ok(_) => return Err(invalid("unexpected file write frame".into())),
            Err(error) => return Err(invalid(error.to_string())),
        }
    }
}

pub(super) async fn file_edit(
    state: StubDaemonState,
    req: FileEditRequest,
) -> Result<FileEditResponse, DomainError> {
    *state.last_file_edit_request.lock().await = Some(req);
    match state.file_edit_response.lock().await.clone() {
        StubFileEditResponse::Success(response) => Ok(response),
        StubFileEditResponse::Error(error) => Err(error),
    }
}
