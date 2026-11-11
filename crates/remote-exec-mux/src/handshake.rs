//! Hello/Welcome handshake helpers.

use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{Error as WireError, Hello, Welcome};

use crate::error::MuxError;
use crate::frame::{read_frame, write_json};
use crate::mux::MuxStream;

/// Send `Hello` as the first frame on the control stream.
pub async fn write_hello(stream: &mut MuxStream, hello: &Hello) -> Result<(), MuxError> {
    write_json(stream, MessageKind::Hello, hello).await?;
    Ok(())
}

/// Read and validate the first `Hello` frame on the control stream.
pub async fn read_hello(stream: &mut MuxStream) -> Result<Hello, MuxError> {
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::Hello => serde_json::from_slice(&body).map_err(MuxError::Json),
        MessageKind::Error => Err(remote_error(&body, "handshake")),
        other => Err(MuxError::Protocol(format!(
            "expected Hello, received {}",
            other.name()
        ))),
    }
}

/// Send `Welcome` as the handshake response on the control stream.
pub async fn write_welcome(stream: &mut MuxStream, welcome: &Welcome) -> Result<(), MuxError> {
    write_json(stream, MessageKind::Welcome, welcome).await?;
    Ok(())
}

/// Read and validate the `Welcome` handshake response.
pub async fn read_welcome(stream: &mut MuxStream) -> Result<Welcome, MuxError> {
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::Welcome => serde_json::from_slice(&body).map_err(MuxError::Json),
        MessageKind::Error => Err(remote_error(&body, "handshake")),
        other => Err(MuxError::Protocol(format!(
            "expected Welcome, received {}",
            other.name()
        ))),
    }
}

pub(crate) fn remote_error(body: &[u8], operation: &str) -> MuxError {
    match serde_json::from_slice::<WireError>(body) {
        Ok(error) => MuxError::Protocol(format!(
            "{operation} failed: {} ({})",
            error.message, error.code
        )),
        Err(error) => MuxError::Json(error),
    }
}
