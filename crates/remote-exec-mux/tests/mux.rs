use remote_exec_mux::{
    BoxedIo, BoxedIoStream, MuxError, MuxState, RpcOperation, activate, read_frame, read_hello,
    read_request, read_response_tlv, read_welcome, start_client, start_server, write_frame,
    write_hello, write_message, write_request, write_response, write_welcome,
};
use remote_exec_proto::generated::contract::{MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, MessageKind};
use remote_exec_proto::generated::messages::{message as msg, rpc};
use remote_exec_proto::wire_contract::{Activate, Activated, Hello, Welcome};
use std::time::Duration;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use yamux::Config;

fn boxed(stream: tokio::io::DuplexStream) -> BoxedIo {
    Box::new(stream) as Box<dyn BoxedIoStream>
}

#[tokio::test]
async fn streams_open_in_both_directions() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, mut client_inbound, _) = start_client(boxed(client_io), Config::default());
    let (server, mut server_inbound, _) = start_server(boxed(server_io), Config::default());

    let mut client_stream = client.open_stream().await.unwrap();
    client_stream.write_all(b"hello").await.unwrap();
    client_stream.shutdown().await.unwrap();
    let mut server_stream = server_inbound.recv().await.unwrap();
    let mut received = Vec::new();
    server_stream.read_to_end(&mut received).await.unwrap();
    assert_eq!(received, b"hello");

    let mut server_stream = server.open_stream().await.unwrap();
    server_stream.write_all(b"world").await.unwrap();
    server_stream.shutdown().await.unwrap();
    let mut client_stream = client_inbound.recv().await.unwrap();
    let mut received = Vec::new();
    client_stream.read_to_end(&mut received).await.unwrap();
    assert_eq!(received, b"world");
}

#[tokio::test]
async fn inbound_stream_capacity_rejects_only_the_excess_stream() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let mut limited = Config::default();
    limited.set_max_num_streams(1);
    let (client, _client_inbound, _) = start_client(boxed(client_io), Config::default());
    let (server, mut inbound, _) = start_server(boxed(server_io), limited);
    let mut first = client.open_stream().await.unwrap();
    first.write_all(b"a").await.unwrap();
    let mut accepted = inbound.recv().await.unwrap();
    accepted.read_exact(&mut [0]).await.unwrap();
    let mut excess = client.open_stream().await.unwrap();
    excess.write_all(b"b").await.unwrap();
    let rejected = tokio::time::timeout(Duration::from_secs(1), excess.read(&mut [0]))
        .await
        .expect("excess incoming stream must be rejected");
    assert!(matches!(rejected, Err(_) | Ok(0)));
    client.ping(Duration::from_secs(1)).await.unwrap();
    server.ping(Duration::from_secs(1)).await.unwrap();
    first.write_all(b"alive").await.unwrap();
    let mut bytes = [0; 5];
    accepted.read_exact(&mut bytes).await.unwrap();
    assert_eq!(&bytes, b"alive");
    assert!(!client.is_closed());
    assert!(!server.is_closed());
}

#[tokio::test]
async fn handshake_and_rpc_round_trip() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, _client_inbound, _) = start_client(boxed(client_io), Config::default());
    let (_server, mut server_inbound, _) = start_server(boxed(server_io), Config::default());

    let mut control = client.open_stream().await.unwrap();
    write_hello(
        &mut control,
        &Hello {
            min_minor: MIN_PROTOCOL_MINOR,
            max_minor: MAX_PROTOCOL_MINOR,
            broker_id: "broker-a".to_string(),
        },
    )
    .await
    .unwrap();
    let mut server_control = server_inbound.recv().await.unwrap();
    let hello = read_hello(&mut server_control).await.unwrap();
    assert_eq!(hello.broker_id, "broker-a");
    write_welcome(
        &mut server_control,
        &Welcome {
            protocol_minor: MIN_PROTOCOL_MINOR,
            daemon_id: "daemon-a".to_string(),
            instance_id: remote_exec_proto::wire_contract::InstanceId([7; 16]),
            connection_id: "conn-a".to_string(),
            metadata: serde_json::from_str::<Welcome>(include_str!(
                "../../remote-exec-proto/tests/fixtures/wire/welcome.json"
            ))
            .unwrap()
            .metadata,
        },
    )
    .await
    .unwrap();
    let welcome = remote_exec_mux::read_welcome(&mut control).await.unwrap();
    assert_eq!(welcome.connection_id, "conn-a");

    let mut request = client.open_stream().await.unwrap();
    write_request::<rpc::FileEdit>(
        &mut request,
        &remote_exec_proto::rpc::FileEditRequest {
            path: "probe".into(),
            old_string: "old".into(),
            new_string: "new".into(),
            replace_all: false,
            encoding: None,
        },
    )
    .await
    .unwrap();
    request.shutdown().await.unwrap();

    let mut server_request = server_inbound.recv().await.unwrap();
    let (operation, body) = read_request(&mut server_request).await.unwrap();
    assert_eq!(operation, RpcOperation::FileEdit);
    assert_eq!(
        remote_exec_proto::id_tlv::value::decode::<remote_exec_proto::rpc::FileEditRequest>(
            &body, 0
        )
        .unwrap()
        .path,
        "probe"
    );
    write_response::<rpc::FileEdit>(
        &mut server_request,
        &remote_exec_proto::rpc::FileEditResponse {
            replacements: 1,
            line_count: 7,
        },
    )
    .await
    .unwrap();

    let response: remote_exec_proto::rpc::FileEditResponse =
        read_response_tlv::<rpc::FileEdit>(&mut request)
            .await
            .unwrap();
    assert_eq!((response.replacements, response.line_count), (1, 7));
}

#[tokio::test]
async fn dropping_the_handle_closes_the_connection() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, _, mut client_state) = start_client(boxed(client_io), Config::default());
    let (_server, _, mut server_state) = start_server(boxed(server_io), Config::default());

    drop(client);
    tokio::time::timeout(std::time::Duration::from_secs(2), async {
        loop {
            let client_closed = matches!(&*client_state.borrow_and_update(), MuxState::Closed(_));
            let server_closed = matches!(&*server_state.borrow_and_update(), MuxState::Closed(_));
            if client_closed && server_closed {
                break;
            }
            tokio::select! {
                _ = client_state.changed() => {}
                _ = server_state.changed() => {}
            }
        }
    })
    .await
    .expect("connection should close");
}

#[tokio::test]
async fn full_inbound_queue_rejects_streams_without_stalling_io_or_close() {
    let (client_io, server_io) = tokio::io::duplex(1024 * 1024);
    let (client, _undrained, mut state) = start_client(boxed(client_io), Config::default());
    let (server, mut incoming, _) = start_server(boxed(server_io), Config::default());
    let mut control = client.open_stream().await.unwrap();
    control.write_all(b"initial").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    let mut initial = [0; 7];
    peer.read_exact(&mut initial).await.unwrap();

    let mut held = Vec::new();
    for _ in 0..96 {
        let mut stream = server.open_stream().await.unwrap();
        stream.write_all(&[0x80]).await.unwrap();
        held.push(stream);
    }
    let mut byte = [0];
    let rejected = tokio::time::timeout(
        std::time::Duration::from_secs(2),
        held.last_mut().unwrap().read(&mut byte),
    )
    .await
    .expect("excess stream must be rejected even with an undrained inbound queue");
    assert!(matches!(rejected, Err(_) | Ok(0)));
    assert!(!client.is_closed());
    client.ping(Duration::from_secs(2)).await.unwrap();
    server.ping(Duration::from_secs(2)).await.unwrap();

    control.write_all(b"alive").await.unwrap();
    let mut message = [0; 5];
    tokio::time::timeout(
        std::time::Duration::from_secs(2),
        peer.read_exact(&mut message),
    )
    .await
    .expect("an existing stream must keep making progress")
    .unwrap();
    assert_eq!(&message, b"alive");
    let _outbound = tokio::time::timeout(std::time::Duration::from_secs(2), client.open_stream())
        .await
        .expect("unrelated outbound opens must keep making progress")
        .unwrap();

    client.close();
    tokio::time::timeout(
        std::time::Duration::from_secs(2),
        state.wait_for(|state| matches!(state, MuxState::Closed(_))),
    )
    .await
    .expect("close must finish without draining inbound")
    .unwrap();
    assert!(client.open_stream().await.is_err());
}

async fn read_native_control(peer: &mut tokio::io::DuplexStream, flags: u16) -> u32 {
    let mut header = [0; 12];
    tokio::time::timeout(Duration::from_secs(2), peer.read_exact(&mut header))
        .await
        .expect("native ping must be sent without an application stream")
        .unwrap();
    assert_eq!(&header[..2], &[0, 2]);
    assert_eq!(u16::from_be_bytes(header[2..4].try_into().unwrap()), flags);
    assert_eq!(&header[4..8], &[0, 0, 0, 0]);
    u32::from_be_bytes(header[8..].try_into().unwrap())
}

async fn write_native_control(peer: &mut tokio::io::DuplexStream, flags: u16, id: u32) {
    let mut frame = vec![0, 2];
    frame.extend_from_slice(&flags.to_be_bytes());
    frame.extend_from_slice(&0u32.to_be_bytes());
    frame.extend_from_slice(&id.to_be_bytes());
    peer.write_all(&frame).await.unwrap();
}

#[tokio::test]
async fn native_ping_on_idle_connection_supersedes_automatic_rtt_probe() {
    let (client_io, mut peer) = tokio::io::duplex(4096);
    let (client, _inbound, _) = start_client(boxed(client_io), Config::default());
    // The internal RTT sample is left unanswered, and the socket becomes idle.
    let automatic = read_native_control(&mut peer, 1).await;
    let probing = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(2)).await }
    });
    let explicit = read_native_control(&mut peer, 1).await;
    assert_ne!(automatic, explicit);
    write_native_control(&mut peer, 2, automatic).await;
    write_native_control(&mut peer, 2, explicit).await;
    probing.await.unwrap().unwrap();
    assert!(!client.is_closed());
}

#[tokio::test]
async fn native_ping_timeout_does_not_lend_its_late_pong_to_the_next_probe() {
    let (client_io, mut peer) = tokio::io::duplex(4096);
    let (client, _inbound, _) = start_client(boxed(client_io), Config::default());
    let automatic = read_native_control(&mut peer, 1).await;
    write_native_control(&mut peer, 2, automatic).await;
    let timed = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_millis(250)).await }
    });
    let expired = read_native_control(&mut peer, 1).await;
    let error = timed.await.unwrap().unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::MuxError::Io(error) if error.kind() == std::io::ErrorKind::TimedOut)
    );
    assert!(!client.is_closed());

    let current = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(2)).await }
    });
    let current_id = read_native_control(&mut peer, 1).await;
    assert_ne!(expired, current_id);
    write_native_control(&mut peer, 2, expired).await;
    // Its reply proves that the older Pong was consumed before this assertion.
    write_native_control(&mut peer, 1, u32::MAX).await;
    assert_eq!(read_native_control(&mut peer, 2).await, u32::MAX);
    assert!(!current.is_finished());
    write_native_control(&mut peer, 2, current_id).await;
    current.await.unwrap().unwrap();
    assert!(!client.is_closed());
}

#[tokio::test]
async fn cancelled_native_ping_releases_its_wait_without_waiting_for_deadline() {
    let (client_io, mut peer) = tokio::io::duplex(4096);
    let (client, _inbound, _) = start_client(boxed(client_io), Config::default());
    let automatic = read_native_control(&mut peer, 1).await;
    write_native_control(&mut peer, 2, automatic).await;
    let abandoned = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(60)).await }
    });
    let abandoned_id = read_native_control(&mut peer, 1).await;
    abandoned.abort();
    assert!(abandoned.await.unwrap_err().is_cancelled());

    let current = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(2)).await }
    });
    let current_id = read_native_control(&mut peer, 1).await;
    assert_ne!(abandoned_id, current_id);
    write_native_control(&mut peer, 2, abandoned_id).await;
    write_native_control(&mut peer, 2, current_id).await;
    current.await.unwrap().unwrap();
    assert!(!client.is_closed());
}

#[tokio::test]
async fn native_ping_deadline_includes_a_blocked_transport_write() {
    let (client_io, _unread_peer) = tokio::io::duplex(1);
    let (client, _inbound, _) = start_client(boxed(client_io), Config::default());
    let error = client.ping(Duration::from_millis(250)).await.unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::MuxError::Io(error) if error.kind() == std::io::ErrorKind::TimedOut)
    );
    assert!(!client.is_closed());
    client.close();
}

#[tokio::test]
async fn close_completes_a_pending_native_ping() {
    let (client_io, mut peer) = tokio::io::duplex(4096);
    let (client, _inbound, mut state) = start_client(boxed(client_io), Config::default());
    let automatic = read_native_control(&mut peer, 1).await;
    write_native_control(&mut peer, 2, automatic).await;
    let probing = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(60)).await }
    });
    let _explicit = read_native_control(&mut peer, 1).await;
    client.close();
    let result = tokio::time::timeout(Duration::from_secs(2), probing)
        .await
        .unwrap()
        .unwrap();
    assert!(matches!(result, Err(remote_exec_mux::MuxError::Closed)));
    state
        .wait_for(|state| matches!(state, MuxState::Closed(_)))
        .await
        .unwrap();
}

#[tokio::test]
async fn pending_outbound_open_does_not_gate_native_ping() {
    let (client_io, mut peer) = tokio::io::duplex(4096);
    let (client, _inbound, _) = start_client(boxed(client_io), Config::default());
    let automatic = read_native_control(&mut peer, 1).await;
    write_native_control(&mut peer, 2, automatic).await;
    // Yamux pauses new opens once its unacknowledged-stream backlog is full.
    // These unused streams need no peer ACK until their first write.
    let mut streams = Vec::new();
    for _ in 0..256 {
        streams.push(client.open_stream().await.unwrap());
    }
    let opening = tokio::spawn({
        let client = client.clone();
        async move { client.open_stream().await }
    });
    tokio::task::yield_now().await;
    for _ in 0..2 {
        let probing = tokio::spawn({
            let client = client.clone();
            async move { client.ping(Duration::from_secs(2)).await }
        });
        let id = read_native_control(&mut peer, 1).await;
        write_native_control(&mut peer, 2, id).await;
        probing.await.unwrap().unwrap();
        assert!(!opening.is_finished());
    }
    opening.abort();
    assert!(matches!(opening.await, Err(error) if error.is_cancelled()));
    client.close();
    drop(streams);
}

#[tokio::test]
async fn outbound_stream_capacity_rejects_only_the_open_and_recovers_after_release() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let mut config = Config::default();
    config.set_max_num_streams(1);
    let (client, _inbound, _) = start_client(boxed(client_io), config);
    let (_server, mut incoming, _) = start_server(boxed(server_io), Config::default());
    let mut first = client.open_stream().await.unwrap();
    first.write_all(b"first").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    let mut bytes = [0; 5];
    peer.read_exact(&mut bytes).await.unwrap();

    let Err(error) = client.open_stream().await else {
        panic!("the local stream capacity must reject another open");
    };
    assert!(matches!(
        error,
        remote_exec_mux::MuxError::Yamux(yamux::ConnectionError::TooManyStreams)
    ));
    assert!(!client.is_closed());
    client.ping(Duration::from_secs(2)).await.unwrap();
    first.write_all(b"alive").await.unwrap();
    tokio::time::timeout(Duration::from_secs(2), peer.read_exact(&mut bytes))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&bytes, b"alive");

    drop(first);
    let mut byte = [0];
    let reset = tokio::time::timeout(Duration::from_secs(2), peer.read(&mut byte))
        .await
        .unwrap();
    assert!(matches!(reset, Err(_) | Ok(0)));
    let mut next = client.open_stream().await.unwrap();
    next.write_all(b"next").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    let mut bytes = [0; 4];
    peer.read_exact(&mut bytes).await.unwrap();
    assert_eq!(&bytes, b"next");
    client.close();
}

#[tokio::test]
async fn rpc_descriptors_bind_payload_kinds_on_bound_streams() {
    use remote_exec_proto::message_codec;
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, _, _) = start_client(boxed(client_io), Config::default());
    let (server, mut incoming, _) = start_server(boxed(server_io), Config::default());
    client.bind_protocol_minor(7).unwrap();
    server.bind_protocol_minor(7).unwrap();
    let mut request = client.open_stream().await.unwrap();
    write_request::<rpc::FileEdit>(
        &mut request,
        &remote_exec_proto::rpc::FileEditRequest {
            path: "minor-seven".into(),
            old_string: "old".into(),
            new_string: "new".into(),
            replace_all: false,
            encoding: None,
        },
    )
    .await
    .unwrap();
    let mut server_request = incoming.recv().await.unwrap();
    let (operation, body) = read_request(&mut server_request).await.unwrap();
    assert_eq!(operation, RpcOperation::FileEdit);
    assert_eq!(request.protocol_minor(), 7);
    assert_eq!(server_request.protocol_minor(), 7);
    let decoded =
        message_codec::decode::<msg::FileEditRequest>(&body, server_request.protocol_minor())
            .unwrap();
    assert_eq!(decoded.path, "minor-seven");
    write_response::<rpc::FileEdit>(
        &mut server_request,
        &remote_exec_proto::rpc::FileEditResponse {
            replacements: 7,
            line_count: 1,
        },
    )
    .await
    .unwrap();
    let reply = read_response_tlv::<rpc::FileEdit>(&mut request)
        .await
        .unwrap();
    assert_eq!(reply.replacements, 7);
}

#[tokio::test]
async fn handshake_errors_are_read_as_baseline_messages() {
    for expecting_welcome in [false, true] {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = start_client(boxed(client_io), Config::default());
        let (_server, mut incoming, _) = start_server(boxed(server_io), Config::default());
        let mut sender = client.open_stream().await.unwrap();
        remote_exec_mux::write_error(
            &mut sender,
            &remote_exec_proto::error::Error::new(
                remote_exec_proto::rpc::RpcErrorCode::BadRequest,
                "bootstrap rejected",
            ),
        )
        .await
        .unwrap();
        let mut receiver = incoming.recv().await.unwrap();
        let error = if expecting_welcome {
            remote_exec_mux::read_welcome(&mut receiver)
                .await
                .unwrap_err()
        } else {
            remote_exec_mux::read_hello(&mut receiver)
                .await
                .unwrap_err()
        };
        let MuxError::PeerRejected { operation, error } = error else {
            panic!("expected structured peer rejection");
        };
        assert_eq!(operation, "handshake");
        assert_eq!(error.wire_code(), "bad_request");
        assert_eq!(error.message, "bootstrap rejected");
    }
}

#[tokio::test]
async fn hello_and_welcome_reject_wrong_kinds_and_malformed_error_replies() {
    let (client_io, server_io) = tokio::io::duplex(4096);
    let (client, _, _) = start_client(boxed(client_io), Config::default());
    let (_server, mut inbound, _) = start_server(boxed(server_io), Config::default());
    for kind in [MessageKind::RawData, MessageKind::Error] {
        for expecting_welcome in [false, true] {
            let mut sender = client.open_stream().await.unwrap();
            write_frame(&mut sender, kind, &[]).await.unwrap();
            let mut receiver = inbound.recv().await.unwrap();
            let error = if expecting_welcome {
                read_welcome(&mut receiver).await.unwrap_err()
            } else {
                read_hello(&mut receiver).await.unwrap_err()
            };
            if kind == MessageKind::Error {
                assert!(matches!(error, MuxError::Codec(_)), "{error}");
            } else {
                let expected = if expecting_welcome {
                    "Welcome"
                } else {
                    "Hello"
                };
                assert!(
                    matches!(&error, MuxError::Protocol(message)
                        if message == &format!("expected {expected}, received RawData")),
                    "{error}"
                );
            }
        }
    }
}

#[tokio::test]
async fn invalid_activation_resets_its_stream_and_allows_a_fresh_exchange() {
    let (client_io, server_io) = tokio::io::duplex(4096);
    let (client, _, _) = start_client(boxed(client_io), Config::default());
    let (_server, mut inbound, _) = start_server(boxed(server_io), Config::default());
    for (reply_id, failure) in [
        (None, Some("expected Activated")),
        (
            Some("other-connection"),
            Some("activation acknowledgement belongs to another connection"),
        ),
        (Some("candidate"), None),
    ] {
        let mut stream = client.open_stream().await.unwrap();
        tokio::time::timeout(Duration::from_secs(3), async {
            let reply = async {
                let mut peer = inbound.recv().await.unwrap();
                let (kind, body) = read_frame(&mut peer).await.unwrap();
                assert_eq!(kind, MessageKind::Activate);
                let request = remote_exec_proto::message_codec::decode::<msg::Activate>(
                    &body,
                    peer.protocol_minor(),
                )
                .unwrap();
                let Activate { connection_id } = request;
                assert_eq!(connection_id, "candidate");
                if let Some(reply_id) = reply_id {
                    write_message::<msg::Activated>(
                        &mut peer,
                        &Activated {
                            connection_id: reply_id.into(),
                        },
                    )
                    .await
                    .unwrap();
                } else {
                    write_frame(&mut peer, MessageKind::RawData, &[])
                        .await
                        .unwrap();
                }
                peer
            };
            let (result, peer) = tokio::join!(activate(&mut stream, "candidate"), reply);
            if let Some(expected) = failure {
                assert!(
                    matches!(&result, Err(MuxError::Protocol(message)) if message == expected),
                    "{result:?}"
                );
                peer.abort_handle().closed().await;
            } else {
                result.unwrap();
                assert!(!peer.get_ref().get_ref().is_closed());
            }
        })
        .await
        .expect("activation exchange must finish and reset rejected streams");
    }
    client.ping(Duration::from_secs(1)).await.unwrap();
}
