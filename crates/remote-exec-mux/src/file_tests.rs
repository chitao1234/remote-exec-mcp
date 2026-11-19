use crate::{FrameError, FrameRead, Framed, FramedRead, read_frame_piece};
use remote_exec_proto::{
    generated::{contract::MessageKind, messages::message},
    message_codec,
    wire_contract::FileReadComplete,
};
use std::{future::Future, task::Context};
use tokio::io::{AsyncWriteExt, duplex};

fn cancel_pending<T>(future: impl Future<Output = T>) {
    let mut future = std::pin::pin!(future);
    let mut cx = Context::from_waker(std::task::Waker::noop());
    assert!(future.as_mut().poll(&mut cx).is_pending());
}

#[tokio::test]
async fn raw_pieces_keep_every_cancelled_byte_and_bound_each_allocation() {
    let payload = vec![0x5a; 2 * 64 * 1024 + 17];
    let frame = remote_exec_proto::envelope::encode_frame(MessageKind::RawData, &payload).unwrap();
    let (mut writer, reader) = duplex(frame.len() + 1);
    let mut reader = FramedRead::new(reader);
    let prefix = frame.len() - payload.len();
    // Cancel after each header byte, and at each end of a data piece.
    for byte in &frame[..prefix] {
        writer.write_all(std::slice::from_ref(byte)).await.unwrap();
        cancel_pending(read_frame_piece(&mut reader));
    }
    let mut received = Vec::new();
    for (index, chunk) in payload.chunks(64 * 1024).enumerate() {
        writer.write_all(&chunk[..chunk.len() - 1]).await.unwrap();
        cancel_pending(read_frame_piece(&mut reader));
        writer.write_all(&chunk[chunk.len() - 1..]).await.unwrap();
        let piece = read_frame_piece(&mut reader).await.unwrap();
        assert_eq!(piece.kind, MessageKind::RawData);
        assert_eq!(piece.body_bytes, payload.len());
        assert_eq!(piece.first, index == 0);
        assert_eq!(piece.end, index == 2);
        assert!(piece.body.capacity() <= 64 * 1024);
        received.extend(piece.body);
    }
    assert_eq!(received, payload);
    writer.shutdown().await.unwrap();
    assert!(matches!(
        read_frame_piece(&mut reader).await,
        Err(FrameError::Eof)
    ));
}

#[tokio::test]
async fn piece_reader_resumes_after_cancellation_at_every_frame_byte() {
    let payload = "a🙂\nb".as_bytes();
    let frame = remote_exec_proto::envelope::encode_frame(MessageKind::RawData, payload).unwrap();
    for cut in 1..frame.len() {
        let (mut writer, reader) = duplex(128);
        let mut reader = FramedRead::new(reader);
        writer.write_all(&frame[..cut]).await.unwrap();
        cancel_pending(read_frame_piece(&mut reader));
        writer.write_all(&frame[cut..]).await.unwrap();
        writer.shutdown().await.unwrap();
        let piece = read_frame_piece(&mut reader).await.unwrap();
        assert!(piece.end);
        assert_eq!(piece.body, payload);
        assert!(matches!(
            read_frame_piece(&mut reader).await,
            Err(FrameError::Eof)
        ));
    }
}

#[tokio::test]
async fn collector_enforces_returned_budget_and_requires_explicit_completion() {
    for case in 0..3 {
        let (mut writer, reader) = duplex(4096);
        let mut reader = FramedRead::new(reader);
        let mut bytes =
            remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"valid").unwrap();
        if case != 2 {
            let complete = message_codec::encode::<message::FileReadComplete>(
                &FileReadComplete {
                    lines_returned: 1,
                    total_lines: None,
                    eof: false,
                },
                0,
            )
            .unwrap();
            bytes.extend(
                remote_exec_proto::envelope::encode_frame(complete.kind(), complete.body())
                    .unwrap(),
            );
        }
        writer.write_all(&bytes).await.unwrap();
        writer.shutdown().await.unwrap();
        let result = super::read_file_response(&mut reader, if case == 1 { 4 } else { 5 }).await;
        if case == 0 {
            let response = result.unwrap();
            assert_eq!(response.output, "valid");
            assert_eq!(response.total_lines, None);
        } else {
            assert!(result.is_err());
        }
    }
}

#[tokio::test]
async fn large_raw_frame_makes_progress_under_a_tiny_transport_window() {
    let (writer, reader) = duplex(4096);
    let mut writer = Framed::new(writer);
    let mut reader = FramedRead::new(reader);
    let payload = vec![b'x'; 1024 * 1024];
    let sending = async {
        crate::write_frame(&mut writer, MessageKind::RawData, &payload)
            .await
            .unwrap();
    };
    let receiving = async {
        let mut count = 0;
        loop {
            let piece = read_frame_piece(&mut reader).await.unwrap();
            count += piece.body.len();
            if piece.end {
                break;
            }
        }
        assert_eq!(count, payload.len());
    };
    tokio::time::timeout(std::time::Duration::from_secs(3), async {
        tokio::join!(sending, receiving);
    })
    .await
    .unwrap();
}

#[tokio::test]
async fn early_write_rejection_aborts_pending_body_and_preserves_other_streams() {
    use remote_exec_proto::{
        error::Error,
        rpc::{FileWriteRequest, RpcErrorCode},
    };
    use tokio::io::AsyncReadExt;

    let (client_io, server_io) = duplex(4096);
    let (client, _, _) = crate::start_client(Box::new(client_io), yamux::Config::default());
    let (server, mut inbound, _) =
        crate::start_server(Box::new(server_io), yamux::Config::default());
    let request = FileWriteRequest {
        path: "rejected.txt".into(),
        content: "x".repeat(1024 * 1024),
        max_bytes: 2 * 1024 * 1024,
    };
    let peer = async {
        let mut stream = inbound.recv().await.unwrap();
        assert_eq!(
            crate::read_frame(&mut stream).await.unwrap().0,
            MessageKind::FileWriteStart
        );
        crate::write_error(
            &mut stream,
            &Error::new(
                RpcErrorCode::FileTooLarge,
                "source rejected before reading data",
            ),
        )
        .await
        .unwrap();
        stream.shutdown().await.unwrap();
        let mut scratch = [0; 4096];
        let mut bytes = 0;
        loop {
            match stream.read(&mut scratch).await {
                // Yamux exposes an incoming reset as EOF on some read paths.
                Ok(0) => break,
                Ok(count) => bytes += count,
                Err(_) => break,
            }
        }
        assert!(bytes < request.content.len());
        let mut probe = inbound.recv().await.unwrap();
        assert_eq!(
            crate::read_frame(&mut probe).await.unwrap().0,
            MessageKind::FileReadRequest
        );
        crate::write_error(&mut probe, &Error::new(RpcErrorCode::BadRequest, "probe"))
            .await
            .unwrap();
    };
    let caller = async {
        let stream = client.open_stream().await.unwrap();
        assert!(matches!(super::file_write(stream, &request).await,
            Err(crate::RpcError::Remote(error)) if error.code.as_str() == "file_too_large"));
        let mut probe = client.open_stream().await.unwrap();
        crate::write_frame(&mut probe, MessageKind::FileReadRequest, &[])
            .await
            .unwrap();
        assert_eq!(
            crate::read_frame(&mut probe).await.unwrap().0,
            MessageKind::Error
        );
    };
    tokio::time::timeout(std::time::Duration::from_secs(5), async {
        tokio::join!(peer, caller);
    })
    .await
    .unwrap();
    client.close();
    server.close();
}

#[tokio::test]
async fn route_length_limit_rejects_before_body_arrives_for_both_read_apis() {
    for pieces in [false, true] {
        let (mut writer, reader) = duplex(128);
        let mut reader = FramedRead::new(reader);
        reader.set_raw_data_limit(1024);
        let header =
            remote_exec_proto::envelope::encode_header(MessageKind::RawData, 1024 * 1024).unwrap();
        writer.write_all(&header).await.unwrap();
        let result = tokio::time::timeout(std::time::Duration::from_secs(1), async {
            if pieces {
                read_frame_piece(&mut reader).await.map(|_| ())
            } else {
                crate::read_frame(&mut reader).await.map(|_| ())
            }
        })
        .await
        .unwrap();
        assert!(matches!(result, Err(FrameError::TooLarge)));
    }
}
