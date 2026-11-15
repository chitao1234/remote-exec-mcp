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
