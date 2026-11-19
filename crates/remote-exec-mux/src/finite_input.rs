//! Shared finite request input. Physical writes and cleanup belong to the host.

use remote_exec_proto::{
    generated::{
        contract::MessageKind,
        messages::{TlvMessage, message},
    },
    message_codec,
};
use tokio::io::{AsyncWrite, AsyncWriteExt};

use crate::{
    FrameError, FrameRead, FrameWrite, MuxStream, RpcError, read_frame, read_frame_piece,
    write_message,
};

/// Metadata is sent before bounded input blocks and request-direction FIN.
pub async fn send_input<M: TlvMessage>(
    writer: &mut (impl FrameWrite + AsyncWrite),
    start: &M::Payload,
    bytes: &[u8],
) -> Result<(), FrameError> {
    write_message::<M>(writer, start).await?;
    for block in bytes.chunks(64 * 1024) {
        crate::write_frame(writer, MessageKind::RawData, block).await?;
    }
    writer.shutdown().await.map_err(FrameError::Io)
}

pub async fn exchange<S: TlvMessage, R: TlvMessage>(
    stream: MuxStream,
    start: &S::Payload,
    bytes: &[u8],
) -> Result<R::Payload, RpcError> {
    let minor = stream.protocol_minor();
    let guard = stream.abort_guard();
    let (mut reader, mut writer) = stream.into_split();
    let mut input_finished = false;
    let sending = async {
        send_input::<S>(&mut writer, start, bytes).await?;
        input_finished = true;
        Ok::<_, RpcError>(())
    };
    let receiving = async {
        let (kind, body) = read_frame(&mut reader).await?;
        if kind == MessageKind::Error {
            let error = message_codec::decode::<message::Error>(&body, minor)
                .map_err(|error| RpcError::Protocol(error.to_string()))?;
            return Err(RpcError::Remote(crate::wire_to_domain(&error)));
        }
        if kind != R::KIND {
            return Err(RpcError::Protocol(format!(
                "expected {}, received {}",
                R::KIND.name(),
                kind.name()
            )));
        }
        message_codec::decode::<R>(&body, minor)
            .map_err(|error| RpcError::Protocol(error.to_string()))
    };
    let result = tokio::try_join!(sending, receiving).map(|(_, response)| response);
    if result.is_ok() || (input_finished && matches!(&result, Err(RpcError::Remote(_)))) {
        guard.disarm();
    }
    result
}

/// Only RawData and request FIN are accepted here. The destination owns length
/// accounting, deadlines, and joining any physical write after cancellation.
pub async fn read_input(stream: &mut impl FrameRead) -> Result<Option<Vec<u8>>, FrameError> {
    match read_frame_piece(stream).await {
        Ok(piece) if piece.kind == MessageKind::RawData => Ok(Some(piece.body)),
        Ok(_) => Err(FrameError::UnexpectedInput),
        Err(FrameError::Eof) => Ok(None),
        Err(error) => Err(error),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::wire_contract::FileWriteStart;
    use std::time::Duration;

    #[tokio::test]
    async fn cancelling_the_response_wait_after_input_fin_resets_the_stream() {
        let (client_io, server_io) = tokio::io::duplex(4096);
        let (client, _, _) = crate::start_client(Box::new(client_io), Default::default());
        let (server, mut inbound, _) = crate::start_server(Box::new(server_io), Default::default());
        let stream = client.open_stream().await.unwrap();
        let waiting = tokio::spawn(async move {
            exchange::<message::FileWriteStart, message::FileWriteResponse>(
                stream,
                &FileWriteStart {
                    path: "file".into(),
                    content_bytes: 5,
                    max_bytes: 1024,
                },
                b"input",
            )
            .await
        });
        let mut peer = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut peer).await.unwrap().0,
            MessageKind::FileWriteStart
        );
        assert_eq!(
            read_frame(&mut peer).await.unwrap(),
            (MessageKind::RawData, b"input".to_vec())
        );
        assert!(matches!(read_frame(&mut peer).await, Err(FrameError::Eof)));
        waiting.abort();
        assert!(waiting.await.unwrap_err().is_cancelled());
        tokio::time::timeout(Duration::from_secs(2), peer.abort_handle().closed())
            .await
            .unwrap();
        assert!(!client.is_closed());
        client.close();
        server.close();
        tokio::join!(client.wait_closed(), server.wait_closed());
    }
}
