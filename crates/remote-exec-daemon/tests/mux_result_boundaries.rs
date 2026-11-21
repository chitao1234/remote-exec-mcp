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
async fn finite_read_timeout_follows_accepted_data_with_a_typed_error() {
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
        .write_request(
            MessageKind::FileReadRequest,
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
    tokio::time::sleep(Duration::from_millis(750)).await;
    let result = tokio::time::timeout(
        Duration::from_secs(3),
        remote_exec_mux::file::read_file_response(&mut stream, 8 * 1024 * 1024),
    )
    .await
    .unwrap();
    assert!(matches!(result, Err(RpcError::Remote(error))
        if error.code.as_str() == "request_timeout"));
    mux.assert_alive().await;
}

#[tokio::test]
async fn completed_read_keeps_success_while_its_final_data_is_backpressured() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "request_timeout_ms = 500")
            .await;
    // Output fits the initial window except its last bounded source chunk.
    // That chunk determines EOF before its send waits for receive credit.
    let content = "x".repeat(yamux::DEFAULT_CREDIT as usize - 16);
    tokio::fs::write(fixture.workdir.join("complete.log"), &content)
        .await
        .unwrap();
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request(
            MessageKind::FileReadRequest,
            &FileReadRequest {
                path: "complete.log".into(),
                offset: None,
                limit: 1000,
                max_bytes: 1024 * 1024,
            },
        )
        .await;
    tokio::time::sleep(Duration::from_millis(750)).await;
    let response = remote_exec_mux::file::read_file_response(&mut stream, 1024 * 1024)
        .await
        .unwrap();
    assert!(response.eof);
    assert_eq!(response.lines_returned, 1);
    assert_eq!(
        response.output.bytes().filter(|byte| *byte == b'x').count(),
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
        .write_request(
            MessageKind::FileWriteStart,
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
        .rpc(
            "/v1/file/write",
            &remote_exec_proto::rpc::FileWriteRequest {
                path: "timed-out.txt".into(),
                content: "recovered".into(),
                max_bytes: 128,
            },
        )
        .await;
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
            RpcErrorCode::BadRequest.wire_value(),
            "{kind:?}"
        );
        mux.assert_alive().await;
    }
}
