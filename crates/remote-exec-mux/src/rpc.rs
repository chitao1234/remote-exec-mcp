//! One-request/one-response RPC over a fresh mux stream.

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::value::{self, Value};
use remote_exec_proto::wire_contract::Error as WireError;
use tokio::io::AsyncWriteExt;

use crate::error::{MuxError, RpcError, domain_to_wire, wire_to_domain};
use crate::frame::{read_frame, write_message, write_tlv};
use crate::mux::MuxStream;

/// Operations that use one request and one response stream.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RpcOperation {
    /// Start or poll an exec session.
    ExecOpen,
    /// Write stdin or poll an exec session.
    ExecWrite,
    /// Terminate an owned exec session and wait for output capture to finish.
    ExecStop,
    ExecRelease,
    /// Apply a patch.
    PatchApply,
    /// Read an image.
    ImageRead,
    /// Read a text file.
    FileRead,
    /// Write a text file.
    FileWrite,
    /// Edit a text file.
    FileEdit,
}

impl RpcOperation {
    /// Request message kind.
    pub fn request_kind(self) -> MessageKind {
        match self {
            Self::ExecOpen => MessageKind::ExecOpen,
            Self::ExecWrite => MessageKind::ExecWriteRequest,
            Self::ExecStop => MessageKind::ExecStop,
            Self::ExecRelease => MessageKind::ExecRelease,
            Self::PatchApply => MessageKind::PatchApplyRequest,
            Self::ImageRead => MessageKind::ImageReadRequest,
            Self::FileRead => MessageKind::FileReadRequest,
            Self::FileWrite => MessageKind::FileWriteRequest,
            Self::FileEdit => MessageKind::FileEditRequest,
        }
    }

    /// Expected response message kind.
    pub fn response_kind(self) -> MessageKind {
        match self {
            Self::ExecOpen => MessageKind::ExecOpened,
            Self::ExecWrite => MessageKind::ExecWriteResponse,
            Self::ExecStop => MessageKind::ExecStopped,
            Self::ExecRelease => MessageKind::ExecReleased,
            Self::PatchApply => MessageKind::PatchApplyResponse,
            Self::ImageRead => MessageKind::ImageReadResponse,
            Self::FileRead => MessageKind::FileReadResponse,
            Self::FileWrite => MessageKind::FileWriteResponse,
            Self::FileEdit => MessageKind::FileEditResponse,
        }
    }

    /// Operations that can be encoded as a request.
    pub fn from_request_kind(kind: MessageKind) -> Option<Self> {
        match kind {
            MessageKind::ExecOpen => Some(Self::ExecOpen),
            MessageKind::ExecWriteRequest => Some(Self::ExecWrite),
            MessageKind::ExecStop => Some(Self::ExecStop),
            MessageKind::ExecRelease => Some(Self::ExecRelease),
            MessageKind::PatchApplyRequest => Some(Self::PatchApply),
            MessageKind::ImageReadRequest => Some(Self::ImageRead),
            MessageKind::FileReadRequest => Some(Self::FileRead),
            MessageKind::FileWriteRequest => Some(Self::FileWrite),
            MessageKind::FileEditRequest => Some(Self::FileEdit),
            _ => None,
        }
    }
}

/// Write a typed ID-TLV request frame.
pub async fn write_request<T>(
    stream: &mut MuxStream,
    operation: RpcOperation,
    request: &T,
    minor: u16,
) -> Result<(), MuxError>
where
    T: Value,
{
    let guard = stream.abort_guard();
    write_tlv(stream, operation.request_kind(), request, minor).await?;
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
pub async fn write_response<T>(
    stream: &mut MuxStream,
    operation: RpcOperation,
    response: &T,
    minor: u16,
) -> Result<(), MuxError>
where
    T: Value,
{
    let guard = stream.abort_guard();
    write_tlv(stream, operation.response_kind(), response, minor).await?;
    stream.shutdown().await?;
    guard.disarm();
    Ok(())
}

/// Read and validate the response frame for `operation`.
pub async fn read_response(
    stream: &mut MuxStream,
    operation: RpcOperation,
) -> Result<Vec<u8>, RpcError> {
    let guard = stream.abort_guard();
    let (kind, body) = read_frame(stream).await?;
    if kind == MessageKind::Error {
        let error = decode_wire_error(&body, stream.protocol_minor())?;
        guard.disarm();
        return Err(RpcError::Remote(error));
    }
    if kind != operation.response_kind() {
        return Err(RpcError::Protocol(format!(
            "expected {}, received {}",
            operation.response_kind().name(),
            kind.name()
        )));
    }
    guard.disarm();
    Ok(body)
}

/// Read and decode the response body for `operation`.
pub async fn read_response_tlv<T>(
    stream: &mut MuxStream,
    operation: RpcOperation,
    minor: u16,
) -> Result<T, RpcError>
where
    T: Value,
{
    let guard = stream.abort_guard();
    let result = match read_response(stream, operation).await {
        Ok(body) => value::decode(&body, minor)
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
    write_message(stream, MessageKind::Error, &wire).await?;
    Ok(())
}

fn decode_wire_error(body: &[u8], minor: u16) -> Result<DomainError, RpcError> {
    let wire: WireError = value::decode(body, minor)
        .map_err(|error| RpcError::Protocol(format!("invalid error body: {error}")))?;
    Ok(wire_to_domain(&wire))
}
