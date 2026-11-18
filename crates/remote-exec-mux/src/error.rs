//! Mux transport and RPC errors.

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::wire_contract::Error as WireError;

use crate::frame::FrameError;

/// A failure on the yamux connection itself.
#[derive(Debug, thiserror::Error)]
pub enum MuxError {
    /// The connection or its command loop is closed.
    #[error("mux connection is closed")]
    Closed,
    /// The peer sent an invalid or unexpected control message.
    #[error("mux protocol error: {0}")]
    Protocol(String),
    /// Underlying I/O failed.
    #[error("mux I/O error: {0}")]
    Io(#[from] std::io::Error),
    /// Envelope framing failed.
    #[error("mux frame error: {0}")]
    Frame(#[from] FrameError),
    /// A typed message could not be decoded.
    #[error("mux ID-TLV error: {0}")]
    Codec(#[from] remote_exec_proto::id_tlv::value::CodecError),
    /// Yamux reported a connection failure.
    #[error("yamux error: {0}")]
    Yamux(#[from] yamux::ConnectionError),
}

/// A one-request RPC failure.
#[derive(Debug, thiserror::Error)]
pub enum RpcError {
    /// The connection or stream failed.
    #[error("rpc transport error: {0}")]
    Transport(#[from] MuxError),
    /// The peer returned a structured error.
    #[error("rpc remote error: {0}")]
    Remote(DomainError),
    /// The response did not match the request.
    #[error("rpc protocol error: {0}")]
    Protocol(String),
}

impl From<FrameError> for RpcError {
    fn from(error: FrameError) -> Self {
        Self::Transport(MuxError::Frame(error))
    }
}

/// Convert a rich host error to the transport-neutral wire shape.
pub fn domain_to_wire(error: &DomainError) -> WireError {
    WireError {
        kind: error.kind.as_str().to_string(),
        code: error.code.as_str().to_string(),
        message: error.message.clone(),
        details: error.details.clone(),
        retryable: error.retryable,
        retry_after_ms: error.retry_after_ms,
        target: error.target.clone(),
        instance_id: error.instance_id.clone(),
        operation: error.operation.clone(),
        request_id: error.request_id.clone(),
        system: error.system.clone(),
        quota: error.quota.clone(),
        transfer: error.transfer.clone(),
        forward_cleanup: error.forward_cleanup.clone(),
    }
}

/// Convert a wire error back to the rich host error.
pub fn wire_to_domain(error: &WireError) -> DomainError {
    DomainError::from_wire(error)
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::id_tlv::{
        extensions::ExtensionValue,
        value::{decode, encode},
    };

    #[test]
    fn opaque_error_context_survives_domain_mapping_and_reencoding() {
        let mut wire = domain_to_wire(&DomainError::new(
            remote_exec_proto::rpc::RpcErrorCode::BadRequest,
            "invalid request",
        ));
        let future = ExtensionValue::from_raw(200, &[0, 255, 17]).unwrap();
        wire.details.insert("future-context", future);
        let body = encode(&wire, 0).unwrap();
        let decoded: WireError = decode(&body, 0).unwrap();
        let mapped = domain_to_wire(&wire_to_domain(&decoded));
        assert_eq!(encode(&mapped, 0).unwrap(), body);
    }
}
