use remote_exec_mux::{read_frame, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ExecExit, TerminalReason, TranscriptAck, TranscriptAppendHeader, TranscriptClose,
    TranscriptOpen, TranscriptOpenResult, TranscriptRead, TranscriptReadResult, TranscriptStatus,
    TranscriptTrim,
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
        MessageKind::TranscriptTrim,
        &TranscriptTrim { through_offset: 6 },
    )
    .await
    .unwrap();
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
