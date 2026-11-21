//! One logical image, committed only by its explicit success terminal.

use remote_exec_proto::{
    generated::{contract::MessageKind, messages::message},
    id_tlv::value::Binary,
    message_codec,
    rpc::ImageReadResponse,
    wire_contract::ImageReadComplete,
};

use crate::{FrameRead, FrameWrite, RpcError, read_frame_piece, write_message};

pub async fn read_image_response(
    stream: &mut impl FrameRead,
    max_bytes: u64,
) -> Result<ImageReadResponse, RpcError> {
    stream.set_raw_data_limit(max_bytes);
    let minor = stream.protocol_minor();
    let mut bytes = Vec::new();
    loop {
        let piece = read_frame_piece(stream).await?;
        match piece.kind {
            MessageKind::RawData => {
                if piece.body.len() as u64 > max_bytes.saturating_sub(bytes.len() as u64) {
                    return Err(RpcError::Protocol("image exceeds the byte limit".into()));
                }
                if bytes.is_empty() {
                    bytes = piece.body;
                } else {
                    bytes.extend_from_slice(&piece.body);
                }
            }
            MessageKind::ImageReadComplete => {
                let terminal =
                    message_codec::decode::<message::ImageReadComplete>(&piece.body, minor)
                        .map_err(|error| RpcError::Protocol(error.to_string()))?;
                return Ok(ImageReadResponse {
                    mime_type: terminal.mime_type,
                    bytes: Binary(bytes),
                    detail: terminal.detail,
                });
            }
            MessageKind::Error => {
                let error = message_codec::decode::<message::Error>(&piece.body, minor)
                    .map_err(|error| RpcError::Protocol(error.to_string()))?;
                return Err(RpcError::Remote(crate::wire_to_domain(&error)));
            }
            _ => return Err(RpcError::Protocol("unexpected image read frame".into())),
        }
    }
}

pub async fn write_image_response(
    writer: &mut impl FrameWrite,
    response: ImageReadResponse,
) -> Result<(), crate::FrameError> {
    for bytes in response.bytes.0.chunks(64 * 1024) {
        crate::write_frame(writer, MessageKind::RawData, bytes).await?;
    }
    write_message::<message::ImageReadComplete>(
        writer,
        &ImageReadComplete {
            mime_type: response.mime_type,
            detail: response.detail,
        },
    )
    .await
}

#[cfg(test)]
#[path = "image_tests.rs"]
mod tests;
