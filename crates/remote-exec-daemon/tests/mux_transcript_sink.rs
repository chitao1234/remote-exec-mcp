use remote_exec_mux::write_message;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_test_support::wire;
use std::time::Duration;

use remote_exec_mux::{read_frame, write_frame};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::ErrorReply as Error;
use remote_exec_proto::wire_contract::*;

mod support;

use support::spawn;
use support::test_helpers::{DEFAULT_TEST_TARGET, within};

async fn open_sink(
    mux: &support::mux_client::TestMux,
    session_id: &str,
    mode: TranscriptOpenMode,
) -> (remote_exec_mux::MuxStream, TranscriptOpenResult) {
    let mut stream = open_sink_stream(mux, session_id, mode, 0).await;
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::TranscriptOpenResult);
    let result: TranscriptOpenResult = wire::decode(&body, stream.protocol_minor()).unwrap();
    (stream, result)
}

async fn open_sink_stream(
    mux: &support::mux_client::TestMux,
    session_id: &str,
    mode: TranscriptOpenMode,
    from_offset: u64,
) -> remote_exec_mux::MuxStream {
    let mut stream = mux.open_stream().await.unwrap();
    write_message::<msg::TranscriptOpen>(
        &mut stream,
        &TranscriptOpen {
            public_session_id: session_id.to_string(),
            mode,
            from_offset,
            gaps_from_offset: 0,
        },
    )
    .await
    .unwrap();
    stream
}

async fn append(stream: &mut remote_exec_mux::MuxStream, from_offset: u64, bytes: &[u8]) -> u64 {
    write_message::<msg::TranscriptAppendHeader>(
        stream,
        &TranscriptAppendHeader {
            from_offset,
            length: bytes.len() as u64,
        },
    )
    .await
    .unwrap();
    write_frame(stream, MessageKind::RawData, bytes)
        .await
        .unwrap();
    let (kind, body) = read_frame(stream).await.unwrap();
    if kind == MessageKind::Error {
        panic!(
            "transcript append failed: {:?}",
            wire::decode::<Error>(&body, stream.protocol_minor()).unwrap()
        );
    }
    assert_eq!(kind, MessageKind::TranscriptAck);
    let ack: TranscriptAck = wire::decode(&body, stream.protocol_minor()).unwrap();
    ack.through_offset
}

#[tokio::test]
async fn absent_archive_requires_explicit_continuation_at_the_known_offset() {
    within(
        Duration::from_secs(15),
        "absent_archive_requires_explicit_continuation_at_the_known_offset",
        async {
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
            let mut missing =
                open_sink_stream(&mux, "missing", TranscriptOpenMode::Resume, 300).await;
            let (kind, body) = read_frame(&mut missing).await.unwrap();
            assert_eq!(kind, MessageKind::Error);
            let error: Error = wire::decode(&body, missing.protocol_minor()).unwrap();
            assert_eq!(error.code, "transcript_not_found");

            let mut continued =
                open_sink_stream(&mux, "missing", TranscriptOpenMode::Continue, 300).await;
            let (kind, body) = read_frame(&mut continued).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptOpenResult);
            let opened: TranscriptOpenResult =
                wire::decode(&body, continued.protocol_minor()).unwrap();
            assert_eq!(
                (
                    opened.earliest_offset,
                    opened.received_offset,
                    opened.total_bytes
                ),
                (300, 300, 300)
            );
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"");
            assert_eq!(append(&mut continued, 300, b"fresh").await, 305);
            let (read, bytes) = read_sink(&mut continued, 0).await;
            assert_eq!(
                (
                    read.earliest_offset,
                    read.from_offset,
                    read.file_offset,
                    read.total_bytes
                ),
                (300, 300, 0, 305)
            );
            assert_eq!(bytes, b"fresh");

            // An old recovery cursor cannot move an existing archive backwards.
            let mut resumed =
                open_sink_stream(&mux, "missing", TranscriptOpenMode::Continue, 1).await;
            let (kind, body) = read_frame(&mut resumed).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptOpenResult);
            let opened: TranscriptOpenResult =
                wire::decode(&body, resumed.protocol_minor()).unwrap();
            assert_eq!((opened.earliest_offset, opened.received_offset), (300, 305));
            mux.assert_alive().await;
        },
    )
    .await;
}

#[tokio::test]
async fn new_transcript_rejects_existing_names_without_changing_the_archive() {
    within(
        Duration::from_secs(15),
        "new_transcript_rejects_existing_names_without_changing_the_archive",
        async {
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let broker_id = "00000000-0000-4000-8000-0000000000a1";
            let mux = support::mux_client::connect(fixture.addr, broker_id).await;
            for (session_id, payload) in
                [("empty", b"".as_slice()), ("occupied", b"kept".as_slice())]
            {
                let mut original =
                    open_sink_stream(&mux, session_id, TranscriptOpenMode::CreateNew, 0).await;
                let (kind, body) = read_frame(&mut original).await.unwrap();
                assert_eq!(kind, MessageKind::TranscriptOpenResult);
                let opened: TranscriptOpenResult =
                    wire::decode(&body, original.protocol_minor()).unwrap();
                let path = std::path::Path::new(&opened.path);
                assert_eq!(
                    path.file_name().unwrap(),
                    format!("{session_id}.log").as_str()
                );
                assert_eq!(path.parent().unwrap().file_name().unwrap(), broker_id);
                if !payload.is_empty() {
                    assert_eq!(
                        append(&mut original, 0, payload).await,
                        payload.len() as u64
                    );
                }

                let mut collision =
                    open_sink_stream(&mux, session_id, TranscriptOpenMode::CreateNew, 0).await;
                let (kind, body) = read_frame(&mut collision).await.unwrap();
                assert_eq!(kind, MessageKind::Error);
                let error: Error = wire::decode(&body, collision.protocol_minor()).unwrap();
                assert_eq!(error.code, "transcript_exists");
                assert!(!error.retryable);
                assert_eq!(std::fs::read(&opened.path).unwrap(), payload);

                let (mut resumed, reopened) =
                    open_sink(&mux, session_id, TranscriptOpenMode::Resume).await;
                assert_eq!(reopened.path, opened.path);
                assert_eq!(reopened.received_offset, payload.len() as u64);
                assert_eq!(read_sink(&mut resumed, 0).await.1, payload);
            }
            mux.assert_alive().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_sink_appends_reads_and_closes_idempotently() {
    within(
        Duration::from_secs(15),
        "transcript_sink_appends_reads_and_closes_idempotently",
        async {
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
            assert!(mux.welcome.metadata.supports_transcript_sink);
            let session_id = "sess_transcript_sink";
            let (mut stream, opened) =
                open_sink(&mux, session_id, TranscriptOpenMode::CreateNew).await;
            assert_eq!(opened.received_offset, 0);
            assert_eq!(opened.total_bytes, 0);
            assert_eq!(opened.earliest_offset, 0);
            assert!(opened.seal.is_none());
            assert!(std::path::Path::new(&opened.path).exists());

            assert_eq!(append(&mut stream, 0, b"hello").await, 5);
            // Re-sending an already-appended prefix is idempotent.
            assert_eq!(append(&mut stream, 0, b"hello").await, 5);
            assert_eq!(append(&mut stream, 5, b" world").await, 11);

            write_message::<msg::TranscriptRead>(
                &mut stream,
                &TranscriptRead {
                    from_offset: 0,
                    max_bytes: 64,
                },
            )
            .await
            .unwrap();
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptReadResult);
            let read: TranscriptReadResult = wire::decode(&body, stream.protocol_minor()).unwrap();
            assert_eq!(read.from_offset, 0);
            assert_eq!(read.file_offset, 0);
            assert_eq!(read.length, 11);
            assert_eq!(read.total_bytes, 11);
            let (kind, payload) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            assert_eq!(payload, b"hello world");

            write_message::<msg::TranscriptSeal>(
                &mut stream,
                &TranscriptSeal {
                    completion: BrokerCompletion::Captured(SourceTerminal {
                        final_offset: 11,
                        outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                        wall_time_ms: 10,
                    }),
                    captured_through: 11,
                },
            )
            .await
            .unwrap();
            assert_eq!(
                read_frame(&mut stream).await.unwrap().0,
                MessageKind::TranscriptSealed
            );
            assert!(read_frame(&mut stream).await.is_err());

            assert_eq!(
                std::fs::read_to_string(&opened.path).unwrap(),
                "hello world"
            );
            let metadata = remote_exec_test_support::store_fixture::transcript_metadata(
                &std::path::Path::new(&opened.path).with_extension("tlv"),
            )
            .unwrap();
            assert_eq!(metadata["seal"]["completion"]["kind"], "captured");
            assert_eq!(
                metadata["seal"]["completion"]["value"]["outcome"]["value"]["value"],
                0
            );
        },
    )
    .await;
}

async fn read_sink(
    stream: &mut remote_exec_mux::MuxStream,
    from_offset: u64,
) -> (TranscriptReadResult, Vec<u8>) {
    write_message::<msg::TranscriptRead>(
        stream,
        &TranscriptRead {
            from_offset,
            max_bytes: 1024,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::TranscriptReadResult);
    let read: TranscriptReadResult = wire::decode(&body, stream.protocol_minor()).unwrap();
    let (kind, bytes) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    assert_eq!(read.length, bytes.len() as u64);
    (read, bytes)
}

#[tokio::test]
async fn transcript_large_append_trims_after_write_and_keeps_the_sink_usable() {
    within(
        Duration::from_secs(15),
        "transcript_large_append_trims_after_write_and_keeps_the_sink_usable",
        async {
            let fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 8\n",
            )
            .await;
            let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
            let (mut stream, opened) =
                open_sink(&mux, "large-append", TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut stream, 0, b"0123456789abcdefghij").await, 20);
            let (read, bytes) = read_sink(&mut stream, 0).await;
            assert_eq!((read.from_offset, read.total_bytes), (14, 20));
            assert_eq!(bytes, b"efghij");
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"efghij");
            assert_eq!(append(&mut stream, 20, b"kl").await, 22);
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"efghijkl");
            assert_eq!(append(&mut stream, 22, b"mn").await, 24);
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"ijklmn");
            let (mut resumed, reopened) =
                open_sink(&mux, "large-append", TranscriptOpenMode::Resume).await;
            assert_eq!(
                (
                    reopened.earliest_offset,
                    reopened.received_offset,
                    reopened.total_bytes
                ),
                (18, 24, 24)
            );
            assert_eq!(read_sink(&mut resumed, 0).await.1, b"ijklmn");
            mux.assert_alive().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_owner_limit_trims_across_sessions_after_sink_disconnect() {
    within(
        Duration::from_secs(15),
        "transcript_owner_limit_trims_across_sessions_after_sink_disconnect",
        async {
            use tokio::io::AsyncWriteExt;
            let fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 12\n",
            )
            .await;
            let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
            let (mut first, first_opened) =
                open_sink(&mux, "owner-first", TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut first, 0, b"abcdefgh").await, 8);
            first.shutdown().await.unwrap();
            assert!(read_frame(&mut first).await.is_err());
            let (mut second, second_opened) =
                open_sink(&mux, "owner-second", TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut second, 0, b"ijklmnop").await, 8);
            let retained = std::fs::metadata(&first_opened.path).unwrap().len()
                + std::fs::metadata(&second_opened.path).unwrap().len();
            assert_eq!(
                retained, 9,
                "crossing the owner threshold trims to 75 percent"
            );
            let (mut first, reopened) =
                open_sink(&mux, "owner-first", TranscriptOpenMode::Resume).await;
            assert_eq!(reopened.total_bytes, 8);
            let (read, bytes) = read_sink(&mut first, 0).await;
            assert_eq!(read.total_bytes, 8);
            assert_eq!(bytes, &b"abcdefgh"[read.from_offset as usize..]);
            assert_eq!(append(&mut second, 8, b"qrst").await, 12);
            let retained = std::fs::metadata(&first_opened.path).unwrap().len()
                + std::fs::metadata(&second_opened.path).unwrap().len();
            assert!(retained <= 9);
            assert_eq!(append(&mut first, 8, b"uv").await, 10);
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_broker_scopes_survive_daemon_restart_and_rebuild_owner_usage() {
    within(
        Duration::from_secs(20),
        "transcript_broker_scopes_survive_daemon_restart_and_rebuild_owner_usage",
        async {
            let mut fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 8\n",
            )
            .await;
            let broker_a = support::mux_client::connect(fixture.addr, "broker-a").await;
            let broker_b = support::mux_client::connect(fixture.addr, "broker-b").await;
            let (mut sink_a, opened_a) =
                open_sink(&broker_a, "same-session", TranscriptOpenMode::CreateNew).await;
            let (mut sink_b, opened_b) =
                open_sink(&broker_b, "same-session", TranscriptOpenMode::CreateNew).await;
            assert_ne!(opened_a.path, opened_b.path);
            assert_eq!(append(&mut sink_a, 0, b"aaaaaa").await, 6);
            assert_eq!(append(&mut sink_b, 0, b"bbbbbb").await, 6);
            assert_eq!(read_sink(&mut sink_a, 0).await.1, b"aaaaaa");
            assert_eq!(read_sink(&mut sink_b, 0).await.1, b"bbbbbb");
            fixture.shutdown().await;
            drop((sink_a, sink_b, broker_a, broker_b));

            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let address = listener.local_addr().unwrap();
            let mut config = remote_exec_daemon::config::DaemonConfig::load(
                &fixture._tempdir.path().join("daemon.toml"),
            )
            .await
            .unwrap()
            .into_inner();
            config.listen = address;
            let (stop, shutdown) = tokio::sync::oneshot::channel();
            let server = tokio::spawn(remote_exec_daemon::run_until_on_listener(
                config.into_validated().unwrap(),
                listener,
                async move {
                    let _ = shutdown.await;
                },
            ));
            let broker_a = support::mux_client::connect(address, "broker-a").await;
            let broker_b = support::mux_client::connect(address, "broker-b").await;
            let (mut resumed_a, reopened_a) =
                open_sink(&broker_a, "same-session", TranscriptOpenMode::Resume).await;
            let (mut resumed_b, reopened_b) =
                open_sink(&broker_b, "same-session", TranscriptOpenMode::Resume).await;
            assert_eq!(
                (reopened_a.path, reopened_a.received_offset),
                (opened_a.path.clone(), 6)
            );
            assert_eq!(
                (reopened_b.path, reopened_b.received_offset),
                (opened_b.path.clone(), 6)
            );
            assert_eq!(read_sink(&mut resumed_a, 0).await.1, b"aaaaaa");
            assert_eq!(read_sink(&mut resumed_b, 0).await.1, b"bbbbbb");
            let (mut next_a, opened_next_a) =
                open_sink(&broker_a, "after-restart", TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut next_a, 0, b"cccccc").await, 6);
            let retained_a = std::fs::metadata(&opened_a.path).unwrap().len()
                + std::fs::metadata(&opened_next_a.path).unwrap().len();
            assert_eq!(
                retained_a, 6,
                "restart must rebuild old owner bytes before admitting an append"
            );
            assert_eq!(
                std::fs::read(&opened_b.path).unwrap(),
                b"bbbbbb",
                "one owner cannot trim another owner's archive"
            );
            assert_eq!(append(&mut resumed_b, 6, b"dd").await, 8);
            assert_eq!(std::fs::read(&opened_b.path).unwrap(), b"bbbbbbdd");
            stop.send(()).unwrap();
            server.await.unwrap().unwrap();
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_payload_must_be_complete_before_acknowledgement() {
    within(
        Duration::from_secs(15),
        "transcript_payload_must_be_complete_before_acknowledgement",
        async {
            use tokio::io::AsyncWriteExt;
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
            let body = vec![b'x'; 130];
            let frame =
                remote_exec_proto::envelope::encode_frame(MessageKind::RawData, &body).unwrap();
            for cut in [1, 2, frame.len() / 2, frame.len() - 1] {
                let session_id = format!("fragmented-{cut}");
                let (mut stream, _) =
                    open_sink(&mux, &session_id, TranscriptOpenMode::CreateNew).await;
                support::mux_client::write_fragmented_frame::<msg::TranscriptAppendHeader>(
                    &mut stream,
                    &TranscriptAppendHeader {
                        from_offset: 0,
                        length: body.len() as u64,
                    },
                )
                .await;
                stream.write_all(&frame[..cut]).await.unwrap();
                assert!(
                    tokio::time::timeout(Duration::from_millis(20), read_frame(&mut stream))
                        .await
                        .is_err(),
                    "partial payload must not be acknowledged"
                );
                let (probe, opened) =
                    open_sink(&mux, &session_id, TranscriptOpenMode::Resume).await;
                assert_eq!(opened.received_offset, 0);
                drop(probe);
                support::mux_client::write_fragmented_bytes(&mut stream, &frame[cut..]).await;
                let (kind, body) = read_frame(&mut stream).await.unwrap();
                assert_eq!(kind, MessageKind::TranscriptAck);
                let ack: TranscriptAck = wire::decode(&body, stream.protocol_minor()).unwrap();
                assert_eq!(ack.through_offset, 130);
            }
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_truncated_payload_does_not_advance_the_reconnect_cursor() {
    within(
        Duration::from_secs(15),
        "transcript_truncated_payload_does_not_advance_the_reconnect_cursor",
        async {
            use tokio::io::AsyncWriteExt;
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
            let session_id = "truncated-append";
            let (mut stream, _) = open_sink(&mux, session_id, TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut stream, 0, b"first").await, 5);
            write_message::<msg::TranscriptAppendHeader>(
                &mut stream,
                &TranscriptAppendHeader {
                    from_offset: 5,
                    length: 6,
                },
            )
            .await
            .unwrap();
            let payload =
                remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"second").unwrap();
            stream
                .write_all(&payload[..payload.len() - 1])
                .await
                .unwrap();
            stream.shutdown().await.unwrap();
            assert!(read_frame(&mut stream).await.is_err());
            let (mut resumed, opened) =
                open_sink(&mux, session_id, TranscriptOpenMode::Resume).await;
            assert_eq!(opened.received_offset, 5);
            assert_eq!(append(&mut resumed, 5, b"second").await, 11);
            assert_eq!(std::fs::read(opened.path).unwrap(), b"firstsecond");
            mux.assert_alive().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_gap_keeps_prefix_and_reads_logical_ranges_after_close() {
    within(
        Duration::from_secs(15),
        "transcript_gap_keeps_prefix_and_reads_logical_ranges_after_close",
        async {
            use remote_exec_proto::wire_contract::{GapInfo, GapReason};
            let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
            let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
            let (mut stream, opened) =
                open_sink(&mux, "sess_gap_range", TranscriptOpenMode::CreateNew).await;
            assert_eq!(append(&mut stream, 0, b"pre").await, 3);
            write_message::<msg::ExecGap>(
                &mut stream,
                &GapInfo {
                    from_offset: 3,
                    to_offset: 100,
                    reason: GapReason::ReplayOverflow,
                },
            )
            .await
            .unwrap();
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptAck);
            assert_eq!(
                wire::decode::<TranscriptAck>(&body, stream.protocol_minor())
                    .unwrap()
                    .through_offset,
                100
            );
            assert_eq!(append(&mut stream, 100, b"END").await, 103);
            write_message::<msg::TranscriptSeal>(
                &mut stream,
                &TranscriptSeal {
                    completion: BrokerCompletion::Captured(SourceTerminal {
                        final_offset: 103,
                        outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                        wall_time_ms: 1,
                    }),
                    captured_through: 103,
                },
            )
            .await
            .unwrap();
            assert_eq!(
                read_frame(&mut stream).await.unwrap().0,
                MessageKind::TranscriptSealed
            );
            assert!(read_frame(&mut stream).await.is_err());
            assert_eq!(
                std::fs::read(&opened.path).unwrap(),
                b"pre\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\nEND"
            );
            let (mut stream, reopened) =
                open_sink(&mux, "sess_gap_range", TranscriptOpenMode::Resume).await;
            assert_eq!(reopened.received_offset, 103);
            assert!(matches!(
                reopened.seal.as_ref().map(|seal| &seal.completion),
                Some(BrokerCompletion::Captured(_))
            ));
            for (requested, actual, physical, expected) in
                [
                    (0, 0, 0, b"pre".as_slice()),
                    (
                        3,
                        100,
                        3 + b"\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\n"
                            .len() as u64,
                        b"END".as_slice(),
                    ),
                ]
            {
                write_message::<msg::TranscriptRead>(
                    &mut stream,
                    &TranscriptRead {
                        from_offset: requested,
                        max_bytes: 1000,
                    },
                )
                .await
                .unwrap();
                let (kind, body) = read_frame(&mut stream).await.unwrap();
                assert_eq!(kind, MessageKind::TranscriptReadResult);
                let header: TranscriptReadResult =
                    wire::decode(&body, stream.protocol_minor()).unwrap();
                assert_eq!(
                    (header.from_offset, header.file_offset, header.total_bytes),
                    (actual, physical, 103)
                );
                let (_, payload) = read_frame(&mut stream).await.unwrap();
                assert_eq!(payload, expected);
            }
        },
    )
    .await;
}

#[tokio::test]
async fn invalid_transcript_boundaries_remain_request_errors() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let (mut stream, opened) =
        open_sink(&mux, "invalid-boundaries", TranscriptOpenMode::CreateNew).await;
    assert_eq!(append(&mut stream, 0, b"complete").await, 8);
    write_message::<msg::ExecGap>(
        &mut stream,
        &GapInfo {
            from_offset: 9,
            to_offset: 10,
            reason: GapReason::SinkOutage,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: Error = wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(error.code, "bad_request");

    let (mut stream, _) = open_sink(&mux, "invalid-boundaries", TranscriptOpenMode::Resume).await;
    write_message::<msg::TranscriptSeal>(
        &mut stream,
        &TranscriptSeal {
            completion: BrokerCompletion::Captured(SourceTerminal {
                final_offset: 9,
                outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                wall_time_ms: 1,
            }),
            captured_through: 9,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: Error = wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(error.code, "bad_request");
    assert_eq!(std::fs::read(&opened.path).unwrap(), b"complete");
    mux.assert_alive().await;
}

#[tokio::test]
async fn gap_checkpoint_failure_is_a_storage_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let (mut stream, opened) =
        open_sink(&mux, "gap-storage-error", TranscriptOpenMode::CreateNew).await;
    assert_eq!(append(&mut stream, 0, b"complete").await, 8);
    let temporary = std::path::Path::new(&opened.path).with_extension("tlv.tmp");
    std::fs::create_dir(&temporary).unwrap();
    write_message::<msg::ExecGap>(
        &mut stream,
        &GapInfo {
            from_offset: 8,
            to_offset: 8,
            reason: GapReason::SinkOutage,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: Error = wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(error.code, "internal_error");
    assert_eq!(error.operation.as_deref(), Some("transcript_gap"));
    assert_eq!(std::fs::read(&opened.path).unwrap(), b"complete");
    std::fs::remove_dir(&temporary).unwrap();
    let (mut resumed, _) = open_sink(&mux, "gap-storage-error", TranscriptOpenMode::Resume).await;
    assert_eq!(append(&mut resumed, 8, b"!").await, 9);
    mux.assert_alive().await;
}

#[tokio::test]
async fn seal_storage_failure_is_internal_and_retry_preserves_the_archive() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let (mut stream, opened) =
        open_sink(&mux, "seal-storage-error", TranscriptOpenMode::CreateNew).await;
    assert_eq!(append(&mut stream, 0, b"complete").await, 8);
    let temporary = std::path::Path::new(&opened.path).with_extension("tlv.tmp");
    std::fs::create_dir(&temporary).unwrap();
    let seal = TranscriptSeal {
        completion: BrokerCompletion::Captured(SourceTerminal {
            final_offset: 8,
            outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
            wall_time_ms: 1,
        }),
        captured_through: 8,
    };
    write_message::<msg::TranscriptSeal>(&mut stream, &seal)
        .await
        .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: Error = wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(error.code, "internal_error");
    assert_eq!(error.operation.as_deref(), Some("transcript_seal"));
    assert_eq!(std::fs::read(&opened.path).unwrap(), b"complete");
    std::fs::remove_dir(&temporary).unwrap();
    let (mut resumed, reopened) =
        open_sink(&mux, "seal-storage-error", TranscriptOpenMode::Resume).await;
    assert!(reopened.seal.is_none());
    write_message::<msg::TranscriptSeal>(&mut resumed, &seal)
        .await
        .unwrap();
    assert_eq!(
        read_frame(&mut resumed).await.unwrap().0,
        MessageKind::TranscriptSealed
    );
    mux.assert_alive().await;
}
