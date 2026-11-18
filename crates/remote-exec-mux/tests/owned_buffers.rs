use std::time::Duration;

use bytes::Bytes;
use remote_exec_mux::{
    FrameError, FrameWrite, flush_frame, read_frame, start_client, start_server,
};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::message_codec::MessageBody;
use tokio::io::AsyncWriteExt;
use yamux::Config;

#[tokio::test]
async fn owned_frames_resume_after_credit_stalls_and_split_keeps_bidirectional_progress() {
    tokio::time::timeout(Duration::from_secs(10), async {
        // Native frames and application envelopes both cross many short writes.
        let (left, right) = tokio::io::duplex(17);
        let mut config = Config::default();
        config.set_split_send_size(257);
        let (client, _client_incoming, _) = start_client(Box::new(left), config.clone());
        let (server, mut incoming, _) = start_server(Box::new(right), config);
        let stream = client.open_stream().await.unwrap();
        let (mut client_read, mut client_write) = stream.into_split();
        let payload = Bytes::from((0..600 * 1024).map(|index| index as u8).collect::<Vec<_>>());
        let mut body = MessageBody::from_chunks([
            Bytes::from_static(b"prefix"),
            payload.clone(),
            Bytes::from_static(b"suffix"),
        ]);
        client_write
            .enqueue_owned_frame(MessageKind::RawData, &mut body)
            .unwrap();
        assert!(body.is_empty());
        // The receiver has not consumed application data, so its 256 KiB window
        // must stop this larger frame. Cancelling this wait retains the remainder.
        assert!(
            tokio::time::timeout(Duration::from_millis(30), flush_frame(&mut client_write))
                .await
                .is_err()
        );
        assert!(client_write.frame_pending());
        let mut rejected = MessageBody::new(Bytes::from_static(b"next"));
        assert!(matches!(
            client_write.enqueue_owned_frame(MessageKind::RawData, &mut rejected),
            Err(FrameError::WritePending)
        ));
        assert_eq!(rejected.len(), 4);

        let stream = incoming.recv().await.unwrap();
        let (mut server_read, mut server_write) = stream.into_split();
        let reply = Bytes::from_static(b"progress while the other direction is stalled");
        let mut reply_body = MessageBody::new(reply.clone());
        server_write
            .enqueue_owned_frame(MessageKind::RawData, &mut reply_body)
            .unwrap();
        let (sent, received) =
            tokio::join!(flush_frame(&mut server_write), read_frame(&mut client_read));
        sent.unwrap();
        let (kind, actual) = received.unwrap();
        assert_eq!(kind, MessageKind::RawData);
        assert_eq!(actual, reply);

        let sending = async {
            flush_frame(&mut client_write).await.unwrap();
            client_write
                .enqueue_owned_frame(MessageKind::RawData, &mut rejected)
                .unwrap();
            client_write.shutdown().await.unwrap();
        };
        let receiving = async {
            let (kind, actual) = read_frame(&mut server_read).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            assert_eq!(&actual[..6], b"prefix");
            assert_eq!(&actual[6..6 + payload.len()], payload.as_ref());
            assert_eq!(&actual[6 + payload.len()..], b"suffix");
            assert_eq!(
                read_frame(&mut server_read).await.unwrap(),
                (MessageKind::RawData, b"next".to_vec())
            );
            assert!(matches!(
                read_frame(&mut server_read).await,
                Err(FrameError::Eof)
            ));
        };
        tokio::join!(sending, receiving);
        server_write.shutdown().await.unwrap();
        assert!(matches!(
            read_frame(&mut client_read).await,
            Err(FrameError::Eof)
        ));
        client.close();
        server.close();
    })
    .await
    .expect("owned chunks must preserve credit wakeups, ordered bytes and FIN");
}
