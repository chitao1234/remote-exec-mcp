//! One-request/one-response RPC over a fresh mux stream.

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use tokio::io::AsyncWriteExt;

use crate::error::{MuxError, RpcError, domain_to_wire, wire_to_domain};
use crate::frame::{read_frame, write_message};
use crate::mux::MuxStream;

pub use remote_exec_proto::generated::messages::RpcOperation;
use remote_exec_proto::generated::messages::{Rpc, RpcRequest, RpcResponse, message};
use remote_exec_proto::message_codec;

/// Write a typed ID-TLV request frame.
pub async fn write_request<R: Rpc>(
    stream: &mut MuxStream,
    request: &RpcRequest<R>,
) -> Result<(), MuxError> {
    let guard = stream.abort_guard();
    write_message::<R::RequestMessage>(stream, request).await?;
    guard.disarm();
    Ok(())
}

/// Read a request and its operation.
pub async fn read_request(stream: &mut MuxStream) -> Result<(RpcOperation, Vec<u8>), RpcError> {
    let guard = stream.abort_guard();
    let (kind, body) = read_frame(stream).await?;
    if kind == MessageKind::Error {
        let error = decode_wire_error(&body, stream.protocol_minor())?;
        guard.disarm();
        return Err(RpcError::Remote(error));
    }
    let operation = RpcOperation::from_request_kind(kind)
        .ok_or_else(|| RpcError::Protocol(format!("unexpected request kind {}", kind.name())))?;
    guard.disarm();
    Ok((operation, body))
}

/// Write a typed ID-TLV response frame.
pub async fn write_response<R: Rpc>(
    stream: &mut MuxStream,
    response: &RpcResponse<R>,
) -> Result<(), MuxError> {
    let guard = stream.abort_guard();
    write_message::<R::ResponseMessage>(stream, response).await?;
    stream.shutdown().await?;
    guard.disarm();
    Ok(())
}

/// Read and validate the response frame for the RPC descriptor.
pub async fn read_response<R: Rpc>(stream: &mut MuxStream) -> Result<Vec<u8>, RpcError> {
    let guard = stream.abort_guard();
    let (kind, body) = read_frame(stream).await?;
    if kind == MessageKind::Error {
        let error = decode_wire_error(&body, stream.protocol_minor())?;
        guard.disarm();
        return Err(RpcError::Remote(error));
    }
    if kind != R::OPERATION.response_kind() {
        return Err(RpcError::Protocol(format!(
            "expected {}, received {}",
            R::OPERATION.response_kind().name(),
            kind.name()
        )));
    }
    guard.disarm();
    Ok(body)
}

/// Read and decode the response body for the RPC descriptor.
pub async fn read_response_tlv<R: Rpc>(stream: &mut MuxStream) -> Result<RpcResponse<R>, RpcError> {
    let guard = stream.abort_guard();
    let result = match read_response::<R>(stream).await {
        Ok(body) => message_codec::decode::<R::ResponseMessage>(&body, stream.protocol_minor())
            .map_err(|error| RpcError::Protocol(format!("invalid response body: {error}"))),
        Err(error) => Err(error),
    };
    if matches!(&result, Ok(_) | Err(RpcError::Remote(_))) {
        guard.disarm();
    }
    result
}

/// Write a structured error frame.
pub async fn write_error<W>(stream: &mut W, error: &DomainError) -> Result<(), MuxError>
where
    W: crate::frame::FrameWrite + ?Sized,
{
    let wire = domain_to_wire(error);
    write_message::<message::Error>(stream, &wire).await?;
    Ok(())
}

fn decode_wire_error(body: &[u8], minor: u16) -> Result<DomainError, RpcError> {
    let wire = message_codec::decode::<message::Error>(body, minor)
        .map_err(|error| RpcError::Protocol(format!("invalid error body: {error}")))?;
    Ok(wire_to_domain(&wire))
}
