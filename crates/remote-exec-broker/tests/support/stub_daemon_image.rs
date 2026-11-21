use remote_exec_proto::rpc::{ImageReadRequest, ImageReadResponse};

use super::StubDaemonState;
use remote_exec_proto::error::Error as DomainError;

#[derive(Debug, Clone)]
pub enum StubImageReadResponse {
    Success(ImageReadResponse),
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    Error(DomainError),
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    PartialError(DomainError),
}

pub(crate) async fn set_image_read_response(
    state: &StubDaemonState,
    response: StubImageReadResponse,
) {
    *state.image_read_response.lock().await = response;
}

pub(super) async fn image_read(
    state: StubDaemonState,
    req: ImageReadRequest,
) -> Result<ImageReadResponse, DomainError> {
    match state.image_read_response.lock().await.clone() {
        StubImageReadResponse::Success(mut response) => {
            response.detail = req.detail.filter(|value| value == "original");
            Ok(response)
        }
        StubImageReadResponse::Error(error) | StubImageReadResponse::PartialError(error) => {
            Err(error)
        }
    }
}
