//! Finite stdin input: small admission metadata, bounded data frames and FIN.

use remote_exec_proto::generated::{contract::MessageKind, messages::message};
use remote_exec_proto::rpc::{ExecControlResponse, ExecWriteRequest};
use remote_exec_proto::wire_contract::ExecWriteStart;
use tokio::io::{AsyncWrite, AsyncWriteExt};

use crate::{FrameError, FrameWrite, MuxStream, RpcError, read_frame, write_message};

pub async fn send_exec_write(
    writer: &mut (impl FrameWrite + AsyncWrite),
    request: &ExecWriteRequest,
) -> Result<(), FrameError> {
    write_message::<message::ExecWriteStart>(
        writer,
        &ExecWriteStart {
            daemon_session_id: request.daemon_session_id.clone(),
            content_bytes: request.chars.len() as u64,
            pty_size: request.pty_size,
        },
    )
    .await?;
    for bytes in request.chars.as_bytes().chunks(64 * 1024) {
        crate::write_frame(writer, MessageKind::RawData, bytes).await?;
    }
    writer.shutdown().await.map_err(FrameError::Io)
}

pub async fn exec_write(
    stream: MuxStream,
    request: &ExecWriteRequest,
) -> Result<ExecControlResponse, RpcError> {
    let minor = stream.protocol_minor();
    let guard = stream.abort_guard();
    let (mut reader, mut writer) = stream.into_split();
    let mut input_finished = false;
    let sending = async {
        send_exec_write(&mut writer, request).await?;
        input_finished = true;
        Ok::<_, RpcError>(())
    };
    let receiving = async {
        let (kind, body) = read_frame(&mut reader).await?;
        if kind == MessageKind::Error {
            let error = remote_exec_proto::message_codec::decode::<message::Error>(&body, minor)
                .map_err(|error| RpcError::Protocol(error.to_string()))?;
            return Err(RpcError::Remote(crate::wire_to_domain(&error)));
        }
        if kind != MessageKind::ExecWriteResponse {
            return Err(RpcError::Protocol("unexpected stdin response".into()));
        }
        remote_exec_proto::message_codec::decode::<message::ExecWriteResponse>(&body, minor)
            .map_err(|error| RpcError::Protocol(error.to_string()))
    };
    let result = tokio::try_join!(sending, receiving).map(|(_, response)| response);
    if result.is_ok() || (input_finished && matches!(&result, Err(RpcError::Remote(_)))) {
        guard.disarm();
    }
    result
}
