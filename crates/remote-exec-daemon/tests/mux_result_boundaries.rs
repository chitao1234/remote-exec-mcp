mod support;

use std::time::Duration;

use remote_exec_mux::{RpcError, read_frame};
use remote_exec_proto::{
    generated::{contract::MessageKind, messages::message},
    message_codec,
    rpc::{FileReadRequest, RpcErrorCode},
    wire_contract::FileWriteStart,
};
use support::{spawn, test_helpers::DEFAULT_TEST_TARGET};

#[tokio::test]
async fn stalled_file_read_resets_only_its_stream() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "request_timeout_ms = 500")
            .await;
    // Large enough that the source cannot finish before receive credit stalls.
    tokio::fs::write(
        fixture.workdir.join("large.log"),
        "log line\n".repeat(256 * 1024),
    )
    .await
    .unwrap();
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileReadRequest>(
            &FileReadRequest {
                path: "large.log".into(),
                offset: None,
                limit: 256 * 1024,
                max_bytes: 8 * 1024 * 1024,
            },
        )
        .await;
    let (kind, first) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    assert!(!first.is_empty());
    tokio::time::timeout(Duration::from_secs(3), stream.abort_handle().closed())
        .await
        .expect("the stalled response must reset while its receiver is idle");
    let result = remote_exec_mux::file::read_file_response(&mut stream, 8 * 1024 * 1024).await;
    assert!(matches!(result, Err(RpcError::Transport(_))), "{result:?}");
    mux.assert_alive().await;
}

#[tokio::test]
#[cfg(target_os = "linux")]
async fn resetting_a_backpressured_file_read_releases_the_source_descriptor() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("cancel-read.txt");
    tokio::fs::write(&path, b"data\n".repeat(512 * 1024))
        .await
        .unwrap();
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileReadRequest>(
            &FileReadRequest {
                path: "cancel-read.txt".into(),
                offset: None,
                limit: 512 * 1024,
                max_bytes: 16 * 1024 * 1024,
            },
        )
        .await;
    let (kind, bytes) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    assert!(!bytes.is_empty());
    assert!(support::has_open_descriptor(&path));
    stream.abort_handle().abort();
    let closed = support::test_helpers::poll_until_ready(
        Duration::from_secs(4),
        Duration::from_millis(10),
        || async { !support::has_open_descriptor(&path) },
        || false,
    )
    .await;
    assert_eq!(closed, support::test_helpers::ReadinessWaitOutcome::Ready);
    mux.assert_alive().await;
}

#[tokio::test]
async fn malformed_file_text_after_streamed_data_returns_a_typed_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = "late-decode.txt";
    let prefix = "x".repeat(40 * 1024);
    let mut content = prefix.as_bytes().to_vec();
    content.extend_from_slice(b"\n\xe2\x82");
    tokio::fs::write(fixture.workdir.join(path), content)
        .await
        .unwrap();
    let mux = fixture.connect_mux().await;
    let mut request = FileReadRequest {
        path: path.into(),
        offset: None,
        limit: 2,
        max_bytes: 64 * 1024,
    };
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileReadRequest>(&request)
        .await;
    let (bytes, error) = tokio::time::timeout(Duration::from_secs(5), async {
        let mut bytes = Vec::new();
        loop {
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            match kind {
                MessageKind::RawData => bytes.extend_from_slice(&body),
                MessageKind::Error => {
                    let error =
                        message_codec::decode::<message::Error>(&body, stream.protocol_minor())
                            .unwrap();
                    assert!(matches!(
                        read_frame(&mut stream).await,
                        Err(remote_exec_mux::FrameError::Eof)
                    ));
                    return (bytes, error);
                }
                _ => panic!("unexpected file read reply {kind:?}"),
            }
        }
    })
    .await
    .expect("a late decode error must terminate the response");
    assert!(!bytes.is_empty());
    assert!(format!("1: {prefix}").as_bytes().starts_with(&bytes));
    assert_eq!(error.code, "file_decode_failed");
    assert_eq!(error.operation.as_deref(), Some("file_read"));
    assert!(
        error.details.to_json()["path"]
            .as_str()
            .unwrap()
            .ends_with(path)
    );

    request.limit = 1;
    let mut retry = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileReadRequest>(&request)
        .await;
    let response = tokio::time::timeout(
        Duration::from_secs(5),
        remote_exec_mux::file::read_file_response(&mut retry, request.max_bytes),
    )
    .await
    .unwrap()
    .unwrap();
    assert_eq!(
        response.output,
        format!("1: {prefix}\n\n(showing lines 1-1; total lines unknown)")
    );
    assert_eq!(response.lines_returned, 1);
    assert!(!response.eof);
}

#[tokio::test]
async fn file_read_keeps_success_when_receive_progress_crosses_the_setup_deadline() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "request_timeout_ms = 500")
            .await;
    // Keep enough response data behind flow control to test pacing across
    // the setup deadline before receiving the authoritative terminal.
    let content = "x".repeat(3 * yamux::DEFAULT_CREDIT as usize);
    tokio::fs::write(fixture.workdir.join("complete.log"), &content)
        .await
        .unwrap();
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileReadRequest>(
            &FileReadRequest {
                path: "complete.log".into(),
                offset: None,
                limit: 1000,
                max_bytes: 1024 * 1024,
            },
        )
        .await;
    let mut received = Vec::new();
    for _ in 0..5 {
        tokio::time::sleep(Duration::from_millis(125)).await;
        // Drain enough data to advance the peer window before another idle interval.
        for _ in 0..3 {
            let (kind, bytes) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            received.extend(bytes);
        }
    }
    let response = remote_exec_mux::file::read_file_response(&mut stream, 1024 * 1024)
        .await
        .unwrap();
    assert!(response.eof);
    assert_eq!(response.lines_returned, 1);
    assert_eq!(
        received
            .into_iter()
            .chain(response.output.bytes())
            .filter(|byte| *byte == b'x')
            .count(),
        content.len()
    );
    mux.assert_alive().await;
}

#[tokio::test]
async fn write_timeout_delivers_error_after_deadline_and_the_target_recovers() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "request_timeout_ms = 100")
            .await;
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileWriteStart>(
            &FileWriteStart {
                path: "timed-out.txt".into(),
                content_bytes: 10,
                max_bytes: 128,
            },
        )
        .await;
    let (kind, body) = tokio::time::timeout(Duration::from_secs(3), read_frame(&mut stream))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error = message_codec::decode::<message::Error>(&body, 0).unwrap();
    assert_eq!(error.code, "request_timeout");
    mux.assert_alive().await;
    let response: remote_exec_proto::rpc::FileWriteResponse = fixture
        .file_write(&remote_exec_proto::rpc::FileWriteRequest {
            path: "timed-out.txt".into(),
            content: "recovered".into(),
            max_bytes: 128,
        })
        .await
        .unwrap();
    assert!(response.created || fixture.workdir.join("timed-out.txt").exists());
    assert_eq!(
        std::fs::read_to_string(fixture.workdir.join("timed-out.txt")).unwrap(),
        "recovered"
    );
}

#[tokio::test]
async fn malformed_management_and_finite_prefaces_return_request_errors() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    for kind in [
        MessageKind::ForwardRegister,
        MessageKind::ForwardRemove,
        MessageKind::TranscriptOpen,
        MessageKind::ExportOpen,
        MessageKind::ImportOpen,
    ] {
        let mut stream = mux.write_raw(kind, &[0xff]).await;
        let (reply_kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(reply_kind, MessageKind::Error, "{kind:?}");
        let error = message_codec::decode::<message::Error>(&body, 0).unwrap();
        assert_eq!(
            error.code,
            if kind == MessageKind::TranscriptOpen && !cfg!(feature = "transcript-sink") {
                RpcErrorCode::TranscriptSinkDisabled.wire_value()
            } else {
                RpcErrorCode::BadRequest.wire_value()
            },
            "{kind:?}"
        );
        mux.assert_alive().await;
    }
}
