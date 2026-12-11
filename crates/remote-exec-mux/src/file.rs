//! Finite file operations with independently framed data blocks.

use remote_exec_proto::generated::{contract::MessageKind, messages::message};
use remote_exec_proto::{
    error::Error,
    id_tlv::extensions::ExtensionValue,
    message_codec,
    rpc::{FileReadResponse, FileWriteRequest, FileWriteResponse, RpcErrorCode},
    wire_contract::{FileReadComplete, FileWriteStart},
};
use tokio::io::AsyncWrite;
use tokio::time::{Duration, Instant};

use crate::{
    FrameError, FrameRead, FrameWrite, MuxStream, RpcError, read_frame_piece, write_message,
};

fn protocol(error: impl std::fmt::Display) -> RpcError {
    RpcError::Protocol(error.to_string())
}
fn remote_error(body: &[u8], minor: u16) -> Result<RpcError, RpcError> {
    let error = message_codec::decode::<message::Error>(body, minor).map_err(protocol)?;
    Ok(RpcError::Remote(crate::wire_to_domain(&error)))
}

/// Collect one finite read under the caller's returned-byte budget. RawData
/// pieces retain stream-owned framing, so a large peer frame is not an extra
/// whole-message allocation above this result.
pub async fn read_file_response(
    stream: &mut impl FrameRead,
    max_bytes: u64,
) -> Result<FileReadResponse, RpcError> {
    let minor = stream.protocol_minor();
    let mut output = Vec::new();
    loop {
        let piece = read_frame_piece(stream).await?;
        match piece.kind {
            MessageKind::RawData => {
                let actual = (output.len() as u64).saturating_add(piece.body.len() as u64);
                if actual > max_bytes {
                    return Err(RpcError::Local(
                        Error::new(RpcErrorCode::FileTooLarge, "")
                            .with_operation("file_read")
                            .with_extension("actual_bytes", ExtensionValue::uint(actual))
                            .with_extension("limit_bytes", ExtensionValue::uint(max_bytes))
                            .with_extension(
                                "limit_resource",
                                ExtensionValue::string("formatted_bytes"),
                            ),
                    ));
                }
                if output.is_empty() {
                    output = piece.body;
                } else {
                    output.extend_from_slice(&piece.body);
                }
            }
            MessageKind::FileReadComplete => {
                let complete =
                    message_codec::decode::<message::FileReadComplete>(&piece.body, minor)
                        .map_err(protocol)?;
                return Ok(FileReadResponse {
                    output: String::from_utf8(output).map_err(protocol)?,
                    lines_returned: complete.lines_returned,
                    total_lines: complete.total_lines,
                    eof: complete.eof,
                });
            }
            MessageKind::Error => return Err(remote_error(&piece.body, minor)?),
            _ => return Err(protocol("unexpected file read frame")),
        }
    }
}

/// A request-side FIN is the write commit boundary. The destination verifies
/// the declared length and incremental UTF-8 state before replying success.
pub async fn send_file_write(
    writer: &mut (impl FrameWrite + AsyncWrite),
    request: &FileWriteRequest,
) -> Result<(), FrameError> {
    crate::finite_input::send_input::<message::FileWriteStart>(
        writer,
        &write_start(request),
        request.content.as_bytes(),
    )
    .await
}

fn write_start(request: &FileWriteRequest) -> FileWriteStart {
    FileWriteStart {
        path: request.path.clone(),
        content_bytes: request.content.len() as u64,
        encoding: request.encoding.clone(),
    }
}

pub async fn file_write(
    stream: MuxStream,
    request: &FileWriteRequest,
) -> Result<FileWriteResponse, RpcError> {
    crate::finite_input::exchange::<message::FileWriteStart, message::FileWriteResponse>(
        stream,
        &write_start(request),
        request.content.as_bytes(),
    )
    .await
}

pub async fn file_write_with_timeout(
    stream: MuxStream,
    request: &FileWriteRequest,
    setup_deadline: Instant,
    interval: Duration,
) -> Result<FileWriteResponse, RpcError> {
    crate::finite_input::exchange_streaming::<message::FileWriteStart, message::FileWriteResponse>(
        stream,
        &write_start(request),
        request.content.as_bytes(),
        setup_deadline,
        interval,
    )
    .await
}

/// Stubs use the same stream shape as production sources.
pub async fn write_file_response(
    writer: &mut impl FrameWrite,
    response: FileReadResponse,
) -> Result<(), FrameError> {
    for bytes in response.output.as_bytes().chunks(64 * 1024) {
        crate::write_frame(writer, MessageKind::RawData, bytes).await?;
    }
    write_message::<message::FileReadComplete>(
        writer,
        &FileReadComplete {
            lines_returned: response.lines_returned,
            total_lines: response.total_lines,
            eof: response.eof,
        },
    )
    .await
}

#[cfg(test)]
#[path = "file_tests.rs"]
mod tests;
