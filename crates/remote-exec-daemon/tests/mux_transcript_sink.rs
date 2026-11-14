use remote_exec_mux::{read_frame, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ExecExit, TerminalReason, TranscriptAck, TranscriptAppendHeader, TranscriptClose,
    TranscriptOpen, TranscriptOpenResult, TranscriptRead, TranscriptReadResult, TranscriptStatus,
};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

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
    let result: TranscriptOpenResult = serde_json::from_slice(&body).unwrap();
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
    let ack: TranscriptAck = serde_json::from_slice(&body).unwrap();
    ack.through_offset
}

#[tokio::test]
async fn transcript_sink_appends_reads_and_closes_idempotently() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    assert!(
        mux.welcome
            .capabilities
            .iter()
            .any(|capability| capability == "transcript_sink"),
        "daemon should advertise transcript_sink: {:?}",
        mux.welcome.capabilities
    );
    let session_id = "sess_transcript_sink";
    let (mut stream, opened) = open_sink(&mux, session_id).await;
    assert_eq!(opened.received_offset, 0);
    assert_eq!(opened.total_bytes, 0);
    assert_eq!(opened.earliest_offset, 0);
    assert_eq!(opened.status, TranscriptStatus::Running);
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
    let read: TranscriptReadResult = serde_json::from_slice(&body).unwrap();
    assert_eq!(read.from_offset, 0);
    assert_eq!(read.file_offset, 0);
    assert_eq!(read.length, 11);
    assert_eq!(read.total_bytes, 11);
    let (kind, payload) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    assert_eq!(payload, b"hello world");

    write_json(
        &mut stream,
        MessageKind::TranscriptClose,
        &TranscriptClose {
            total_bytes: 11,
            exit: ExecExit {
                code: 0,
                signal: None,
                wall_time_ms: 10,
            },
            terminal_reason: TerminalReason::Exited,
        },
    )
    .await
    .unwrap();
    assert!(
        read_frame(&mut stream).await.is_err(),
        "sink should close after TranscriptClose"
    );

    assert_eq!(
        std::fs::read_to_string(&opened.path).unwrap(),
        "hello world"
    );
    let sidecar =
        std::fs::read_to_string(std::path::Path::new(&opened.path).with_extension("json")).unwrap();
    assert!(sidecar.contains("\"status\":\"exited\""), "{sidecar}");
}

#[tokio::test]
async fn transcript_quota_error_carries_broker_details() {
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
    let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
    assert_eq!(error.code, "transfer_limit_exceeded");
    assert_eq!(error.details["limit"], "broker");
    assert_eq!(error.details["resource"], "transcript_bytes");

    let (mut stream, _) = open_sink(&mux, "sess_after_release").await;
    assert_eq!(append(&mut stream, 0, b"four").await, 4);
}

#[tokio::test]
async fn transcript_rotation_releases_broker_quota_before_append() {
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
    let read: TranscriptReadResult = serde_json::from_slice(&body).unwrap();
    assert_eq!(read.from_offset, 4);
    assert_eq!(read.length, 4);
    assert_eq!(read.total_bytes, 8);
    let (kind, payload) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    assert_eq!(payload, b"bbbb");
    assert_eq!(std::fs::read_to_string(opened.path).unwrap(), "bbbb");
}

#[tokio::test]
async fn transcript_owner_and_quota_survive_sink_disconnect() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_transcript_bytes_per_broker = 4\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    {
        let (mut stream, _) = open_sink(&mux, "sess_disconnect_quota").await;
        assert_eq!(append(&mut stream, 0, b"four").await, 4);
    }
    tokio::time::sleep(std::time::Duration::from_millis(100)).await;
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
    let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
    assert_eq!(error.code, "unauthorized");

    drop(mux);
    let broker_a_reconnected = support::mux_client::connect(fixture.addr, "broker-a").await;
    let (mut stream, _) = open_sink(&broker_a_reconnected, "sess_disconnect_quota").await;
    assert_eq!(append(&mut stream, 4, b"more").await, 8);

    let (mut new_session, _) = open_sink(&broker_a_reconnected, "sess_after_disconnect").await;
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
    let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
    assert_eq!(error.code, "transfer_limit_exceeded");
}
