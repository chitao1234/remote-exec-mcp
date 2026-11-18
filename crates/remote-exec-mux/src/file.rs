//! Finite file operations with independently framed data blocks.

use remote_exec_proto::generated::{contract::MessageKind, messages::message};
use remote_exec_proto::{
    message_codec,
    rpc::{FileReadResponse, FileWriteRequest, FileWriteResponse},
    wire_contract::{FileReadComplete, FileWriteStart},
};
use tokio::io::{AsyncWrite, AsyncWriteExt};

use crate::{
    FrameError, FrameRead, FrameWrite, MuxStream, RpcError, read_frame, read_frame_piece,
    write_message,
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
                if piece.body.len() as u64 > max_bytes.saturating_sub(output.len() as u64) {
                    return Err(protocol("file read exceeds requested returned-byte budget"));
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
    write_message::<message::FileWriteStart>(
        writer,
        &FileWriteStart {
            path: request.path.clone(),
            max_bytes: request.max_bytes,
            content_bytes: request.content.len() as u64,
        },
    )
    .await?;
    for bytes in request.content.as_bytes().chunks(64 * 1024) {
        crate::write_frame(writer, MessageKind::RawData, bytes).await?;
    }
    writer.shutdown().await.map_err(FrameError::Io)
}

pub async fn file_write(
    stream: MuxStream,
    request: &FileWriteRequest,
) -> Result<FileWriteResponse, RpcError> {
    let minor = stream.protocol_minor();
    let guard = stream.abort_guard();
    let (mut reader, mut writer) = stream.into_split();
    let mut input_finished = false;
    let sending = async {
        send_file_write(&mut writer, request)
            .await
            .map_err(RpcError::from)?;
        input_finished = true;
        Ok::<_, RpcError>(())
    };
    let receiving = async {
        let (kind, body) = read_frame(&mut reader).await?;
        if kind == MessageKind::Error {
            return Err(remote_error(&body, minor)?);
        }
        if kind != MessageKind::FileWriteResponse {
            return Err(protocol("unexpected file write response"));
        }
        message_codec::decode::<message::FileWriteResponse>(&body, minor).map_err(protocol)
    };
    let result = tokio::try_join!(sending, receiving).map(|(_, response)| response);
    if result.is_ok() || (input_finished && matches!(&result, Err(RpcError::Remote(_)))) {
        guard.disarm();
    }
    result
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
