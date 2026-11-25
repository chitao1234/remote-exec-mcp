//! Typed helpers for protocol behavior tests. JSON codec fixtures live separately.

use remote_exec_mux::{MuxStream, RpcError, read_frame};
use remote_exec_proto::{
    error::Error as DomainError,
    generated::{
        contract::MessageKind,
        messages::{TlvMessage, message},
    },
    message_codec,
};

pub use remote_exec_proto::id_tlv::value::{decode, encode};

/// Read one typed reply without consuming the rest of a streaming protocol.
/// The caller controls takeover, input FIN and subsequent output messages.
pub async fn read_reply<M: TlvMessage>(stream: &mut MuxStream) -> Result<M::Payload, RpcError> {
    let guard = stream.abort_guard();
    let (kind, body) = read_frame(stream).await?;
    let minor = stream.protocol_minor();
    if kind == MessageKind::Error {
        let wire = message_codec::decode::<message::Error>(&body, minor)
            .map_err(|error| RpcError::Protocol(error.to_string()))?;
        guard.disarm();
        return Err(RpcError::Remote(remote_exec_mux::wire_to_domain(&wire)));
    }
    if kind != M::KIND {
        return Err(RpcError::Protocol(format!(
            "expected {}, received {}",
            M::KIND.name(),
            kind.name()
        )));
    }
    let reply = message_codec::decode::<M>(&body, minor)
        .map_err(|error| RpcError::Protocol(error.to_string()))?;
    guard.disarm();
    Ok(reply)
}

/// A transport or malformed-response failure must not satisfy a remote-error assertion.
pub fn remote_error<T>(result: Result<T, RpcError>) -> DomainError {
    match result {
        Err(RpcError::Remote(error)) => error,
        Err(other) => panic!("expected a remote error, got {other}"),
        Ok(_) => panic!("expected a remote error, got success"),
    }
}
