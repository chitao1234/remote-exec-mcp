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
    /// A peer rejected the handshake or activation.
    #[error("{operation} rejected: {error}")]
    PeerRejected {
        operation: &'static str,
        #[source]
        error: Box<DomainError>,
    },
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
    /// The caller stopped collecting a response at its local resource limit.
    #[error("rpc local error: {0}")]
    Local(DomainError),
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
    error.into()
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

    #[test]
    fn wire_mapping_preserves_primary_and_cleanup_diagnostics() {
        use remote_exec_proto::wire_contract::{
            ForwardCleanupContext, ForwardRole, ForwardUnconfirmed,
        };

        let cleanup = DomainError::new(
            remote_exec_proto::rpc::RpcErrorCode::FileWriteFailed,
            "flushing destination failed: native device error",
        );
        let mut error = DomainError::new(
            remote_exec_proto::rpc::RpcErrorCode::TransferFailed,
            "source read failed at offset 1234",
        )
        .with_transfer_unconfirmed(Some(&cleanup));
        error.forward_cleanup = Some(ForwardCleanupContext {
            listen_endpoint: "127.0.0.1:1234".into(),
            connect_endpoint: "127.0.0.1:5678".into(),
            unconfirmed: vec![ForwardUnconfirmed {
                side: "listen".into(),
                roles: vec![ForwardRole::Listen],
                error: cleanup.summary(),
            }],
        });
        let body = encode(&domain_to_wire(&error), 0).unwrap();
        let wire: WireError = decode(&body, 0).unwrap();
        assert_eq!(wire_to_domain(&wire), error);
    }
}
