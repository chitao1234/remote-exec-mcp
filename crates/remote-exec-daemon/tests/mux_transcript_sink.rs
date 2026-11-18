use std::time::Duration;

use remote_exec_mux::{read_frame, write_frame};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::*;
use remote_exec_test_support::wire_fixture::write_json;

mod support;

use support::spawn;
use support::test_helpers::{DEFAULT_TEST_TARGET, within};

async fn open_sink(
    mux: &support::mux_client::TestMux,
    session_id: &str,
) -> (remote_exec_mux::MuxStream, TranscriptOpenResult) {
    let mut stream = mux.client.open_stream().await.unwrap();
    write_json(
        &mut stream,
        MessageKind::TranscriptOpen,
        &TranscriptOpen {
            public_session_id: session_id.to_string(),
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::TranscriptOpenResult);
    let result: TranscriptOpenResult =
        remote_exec_test_support::wire_fixture::decode(&body).unwrap();
    (stream, result)
}

async fn append(stream: &mut remote_exec_mux::MuxStream, from_offset: u64, bytes: &[u8]) -> u64 {
    write_json(
        stream,
        MessageKind::TranscriptAppendHeader,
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
            "transcript append failed: {}",
            String::from_utf8_lossy(&body)
        );
    }
    assert_eq!(kind, MessageKind::TranscriptAck);
    let ack: TranscriptAck = remote_exec_test_support::wire_fixture::decode(&body).unwrap();
    ack.through_offset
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
            let (mut stream, opened) = open_sink(&mux, session_id).await;
            assert_eq!(opened.received_offset, 0);
            assert_eq!(opened.total_bytes, 0);
            assert_eq!(opened.earliest_offset, 0);
            assert!(opened.seal.is_none());
            assert!(std::path::Path::new(&opened.path).exists());

            assert_eq!(append(&mut stream, 0, b"hello").await, 5);
            // Re-sending an already-appended prefix is idempotent.
            assert_eq!(append(&mut stream, 0, b"hello").await, 5);
            assert_eq!(append(&mut stream, 5, b" world").await, 11);

            write_json(
                &mut stream,
                MessageKind::TranscriptRead,
                &TranscriptRead {
                    from_offset: 0,
                    max_bytes: 64,
                },
            )
            .await
            .unwrap();
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptReadResult);
            let read: TranscriptReadResult =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            assert_eq!(read.from_offset, 0);
            assert_eq!(read.file_offset, 0);
            assert_eq!(read.length, 11);
            assert_eq!(read.total_bytes, 11);
            let (kind, payload) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            assert_eq!(payload, b"hello world");

            write_json(
                &mut stream,
                MessageKind::TranscriptSeal,
                &TranscriptSeal {
                    completion: BrokerCompletion::Captured(SourceTerminal {
                        final_offset: 11,
                        outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                        wall_time_ms: 10,
                    }),
                    captured_through: 11,
                    close_cause: None,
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

#[tokio::test]
async fn transcript_quota_error_carries_broker_details() {
    within(
        Duration::from_secs(15),
        "transcript_quota_error_carries_broker_details",
        async {
            let fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 4\n",
            )
            .await;
            let mux = support::mux_client::connect(fixture.addr, "broker-a").await;

            let (mut stream, _) = open_sink(&mux, "sess_over_quota").await;
            write_json(
                &mut stream,
                MessageKind::TranscriptAppendHeader,
                &TranscriptAppendHeader {
                    from_offset: 0,
                    length: 5,
                },
            )
            .await
            .unwrap();
            write_frame(&mut stream, MessageKind::RawData, b"hello")
                .await
                .unwrap();
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            assert_eq!(error.code, "transfer_limit_exceeded");
            let quota = error.quota.expect("transcript quota context");
            assert_eq!(quota.scope, "broker");
            assert_eq!(quota.resource, "transcript_bytes");
            assert_eq!(quota.same_owner_sessions, None);
            assert!(error.details.is_empty());

            let (mut stream, _) = open_sink(&mux, "sess_after_release").await;
            assert_eq!(append(&mut stream, 0, b"four").await, 4);
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_rotation_releases_broker_quota_before_append() {
    within(
        Duration::from_secs(15),
        "transcript_rotation_releases_broker_quota_before_append",
        async {
            let fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 4\n",
            )
            .await;
            let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
            let (mut stream, opened) = open_sink(&mux, "sess_rotation_quota").await;

            assert_eq!(append(&mut stream, 0, b"aaaa").await, 4);
            assert_eq!(append(&mut stream, 4, b"bbbb").await, 8);

            write_json(
                &mut stream,
                MessageKind::TranscriptRead,
                &TranscriptRead {
                    from_offset: 0,
                    max_bytes: 64,
                },
            )
            .await
            .unwrap();
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptReadResult);
            let read: TranscriptReadResult =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            assert_eq!(read.from_offset, 4);
            assert_eq!(read.length, 4);
            assert_eq!(read.total_bytes, 8);
            let (kind, payload) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            assert_eq!(payload, b"bbbb");
            assert_eq!(std::fs::read_to_string(opened.path).unwrap(), "bbbb");
        },
    )
    .await;
}

#[tokio::test]
async fn transcript_owner_and_quota_survive_sink_disconnect() {
    within(
        Duration::from_secs(15),
        "transcript_owner_and_quota_survive_sink_disconnect",
        async {
            let fixture = spawn::spawn_daemon_with_extra_config(
                DEFAULT_TEST_TARGET,
                "max_transcript_bytes_per_broker = 4\n",
            )
            .await;
            let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
            {
                use tokio::io::AsyncWriteExt;
                let (mut stream, _) = open_sink(&mux, "sess_disconnect_quota").await;
                assert_eq!(append(&mut stream, 0, b"four").await, 4);
                // FIN ends this sink without sealing or releasing its persistent owner.
                // The peer closes its read direction only after processing that EOF.
                stream.shutdown().await.unwrap();
                assert!(read_frame(&mut stream).await.is_err());
            }
            let other_broker = support::mux_client::connect(fixture.addr, "broker-b").await;
            let mut foreign = other_broker.client.open_stream().await.unwrap();
            write_json(
                &mut foreign,
                MessageKind::TranscriptOpen,
                &TranscriptOpen {
                    public_session_id: "sess_disconnect_quota".to_string(),
                },
            )
            .await
            .unwrap();
            let (kind, body) = read_frame(&mut foreign).await.unwrap();
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            assert_eq!(error.code, "unauthorized");

            drop(mux);
            let broker_a_reconnected = support::mux_client::connect(fixture.addr, "broker-a").await;
            let (mut stream, _) = open_sink(&broker_a_reconnected, "sess_disconnect_quota").await;
            assert_eq!(append(&mut stream, 4, b"more").await, 8);

            let (mut new_session, _) =
                open_sink(&broker_a_reconnected, "sess_after_disconnect").await;
            write_json(
                &mut new_session,
                MessageKind::TranscriptAppendHeader,
                &TranscriptAppendHeader {
                    from_offset: 0,
                    length: 4,
                },
            )
            .await
            .unwrap();
            write_frame(&mut new_session, MessageKind::RawData, b"four")
                .await
                .unwrap();
            let (kind, body) = read_frame(&mut new_session).await.unwrap();
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            assert_eq!(error.code, "transfer_limit_exceeded");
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
                let (mut stream, _) = open_sink(&mux, &session_id).await;
                support::mux_client::write_fragmented_frame(
                    &mut stream,
                    MessageKind::TranscriptAppendHeader,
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
                let (probe, opened) = open_sink(&mux, &session_id).await;
                assert_eq!(opened.received_offset, 0);
                drop(probe);
                support::mux_client::write_fragmented_bytes(&mut stream, &frame[cut..]).await;
                let (kind, body) = read_frame(&mut stream).await.unwrap();
                assert_eq!(kind, MessageKind::TranscriptAck);
                let ack: TranscriptAck =
                    remote_exec_test_support::wire_fixture::decode(&body).unwrap();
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
            let (mut stream, _) = open_sink(&mux, session_id).await;
            assert_eq!(append(&mut stream, 0, b"first").await, 5);
            write_json(
                &mut stream,
                MessageKind::TranscriptAppendHeader,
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
            let (mut resumed, opened) = open_sink(&mux, session_id).await;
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
            let (mut stream, opened) = open_sink(&mux, "sess_gap_range").await;
            assert_eq!(append(&mut stream, 0, b"pre").await, 3);
            write_json(
                &mut stream,
                MessageKind::ExecGap,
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
                remote_exec_test_support::wire_fixture::decode::<TranscriptAck>(&body)
                    .unwrap()
                    .through_offset,
                100
            );
            assert_eq!(append(&mut stream, 100, b"END").await, 103);
            write_json(
                &mut stream,
                MessageKind::TranscriptSeal,
                &TranscriptSeal {
                    completion: BrokerCompletion::Captured(SourceTerminal {
                        final_offset: 103,
                        outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                        wall_time_ms: 1,
                    }),
                    captured_through: 103,
                    close_cause: None,
                },
            )
            .await
            .unwrap();
            assert_eq!(
                read_frame(&mut stream).await.unwrap().0,
                MessageKind::TranscriptSealed
            );
            assert!(read_frame(&mut stream).await.is_err());
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"preEND");
            let (mut stream, reopened) = open_sink(&mux, "sess_gap_range").await;
            assert_eq!(reopened.received_offset, 103);
            assert!(matches!(
                reopened.seal.as_ref().map(|seal| &seal.completion),
                Some(BrokerCompletion::Captured(_))
            ));
            for (requested, actual, physical, expected) in
                [(0, 0, 0, b"pre".as_slice()), (3, 100, 3, b"END".as_slice())]
            {
                write_json(
                    &mut stream,
                    MessageKind::TranscriptRead,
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
                    remote_exec_test_support::wire_fixture::decode(&body).unwrap();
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
