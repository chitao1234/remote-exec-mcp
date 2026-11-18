//! Hello/Welcome handshake helpers.

use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::wire_contract::{Error as WireError, Hello, Welcome};

use crate::error::MuxError;
use crate::frame::{read_frame, write_frame, write_message};
use crate::mux::MuxStream;

/// Send `Hello` as the first frame on the control stream.
pub async fn write_hello(stream: &mut MuxStream, hello: &Hello) -> Result<(), MuxError> {
    let body = remote_exec_proto::handshake::encode_hello(hello)
        .map_err(|error| MuxError::Protocol(error.to_string()))?;
    write_frame(stream, MessageKind::Hello, &body).await?;
    Ok(())
}

/// Read and validate the first `Hello` frame on the control stream.
pub async fn read_hello(stream: &mut MuxStream) -> Result<Hello, MuxError> {
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::Hello => remote_exec_proto::handshake::decode_hello(&body)
            .map_err(|error| MuxError::Protocol(error.to_string())),
        MessageKind::Error => Err(remote_error(
            &body,
            "handshake",
            remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
        )),
        other => Err(MuxError::Protocol(format!(
            "expected Hello, received {}",
            other.name()
        ))),
    }
}

/// Send `Welcome` as the handshake response on the control stream.
pub async fn write_welcome(stream: &mut MuxStream, welcome: &Welcome) -> Result<(), MuxError> {
    let body = remote_exec_proto::handshake::encode_welcome(welcome)
        .map_err(|error| MuxError::Protocol(error.to_string()))?;
    write_frame(stream, MessageKind::Welcome, &body).await?;
    Ok(())
}

/// Read and validate the `Welcome` handshake response.
pub async fn read_welcome(stream: &mut MuxStream) -> Result<Welcome, MuxError> {
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::Welcome => remote_exec_proto::handshake::decode_welcome(&body)
            .map_err(|error| MuxError::Protocol(error.to_string())),
        MessageKind::Error => Err(remote_error(
            &body,
            "handshake",
            remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
        )),
        other => Err(MuxError::Protocol(format!(
            "expected Welcome, received {}",
            other.name()
        ))),
    }
}

pub(crate) fn remote_error(body: &[u8], operation: &str, minor: u16) -> MuxError {
    match value::decode::<WireError>(body, minor) {
        Ok(error) => MuxError::Protocol(format!(
            "{operation} failed: {} ({})",
            error.message, error.code
        )),
        Err(error) => MuxError::Codec(error),
    }
}

/// Commit a validated candidate on its original handshake stream.
pub async fn activate(stream: &mut MuxStream, connection_id: &str) -> Result<(), MuxError> {
    let guard = stream.abort_guard();
    write_message(
        stream,
        MessageKind::Activate,
        &remote_exec_proto::wire_contract::Activate {
            connection_id: connection_id.to_string(),
        },
    )
    .await?;
    let (kind, body) = read_frame(stream).await?;
    if kind == MessageKind::Error {
        return Err(remote_error(&body, "activate", stream.protocol_minor()));
    }
    if kind != MessageKind::Activated {
        return Err(MuxError::Protocol("expected Activated".into()));
    }
    let reply: remote_exec_proto::wire_contract::Activated =
        value::decode(&body, stream.protocol_minor())?;
    if reply.connection_id != connection_id {
        return Err(MuxError::Protocol(
            "activation acknowledgement belongs to another connection".into(),
        ));
    }
    guard.disarm();
    Ok(())
}
