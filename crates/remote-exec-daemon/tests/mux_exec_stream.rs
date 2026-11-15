use std::time::Duration;

use remote_exec_mux::{MuxStream, read_frame, read_response_json, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecResponse, ExecStartRequest, ExecWriteRequest};
use remote_exec_proto::wire_contract::{
    ExecAck, ExecAttach, ExecExit, ExecOutputChunk, ExecTerminateRequest, ExecTerminateResponse,
    ReplayInfo,
};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

async fn start_detached(mux: &support::mux_client::TestMux, cmd: &str) -> String {
    let mut stream = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: cmd.to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(250),
                max_output_tokens: None,
                login: None,
            },
        )
        .await;
    let response: ExecResponse =
        read_response_json(&mut stream, remote_exec_mux::RpcOperation::ExecStart)
            .await
            .unwrap();
    assert!(
        matches!(response, ExecResponse::Running(_)),
        "command should still be running"
    );
    response
        .daemon_session_id()
        .expect("running response carries the daemon session id")
        .to_string()
}

async fn attach(mux: &support::mux_client::TestMux, session_id: &str, from: u64) -> MuxStream {
    let mut stream = mux.client.open_stream().await.unwrap();
    write_json(
        &mut stream,
        MessageKind::ExecAttach,
        &ExecAttach {
            daemon_session_id: session_id.to_string(),
            from_offset: from,
        },
    )
    .await
    .unwrap();
    stream
}

async fn read_replay_info(stream: &mut MuxStream) -> ReplayInfo {
    let (kind, body) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ReplayInfo);
    serde_json::from_slice(&body).unwrap()
}

/// Read output chunks until the exit frame, returning the combined text.
async fn pump_to_exit(stream: &mut MuxStream) -> (String, ExecExit) {
    let mut text = String::new();
    loop {
        let (kind, body) = read_frame(stream).await.unwrap();
        match kind {
            MessageKind::ExecOutputChunk => {
                let chunk: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
                text.push_str(&chunk.text);
            }
            MessageKind::ExecExit => {
                let exit: ExecExit = serde_json::from_slice(&body).unwrap();
                return (text, exit);
            }
            other => panic!("unexpected attach frame: {}", other.name()),
        }
    }
}

#[tokio::test]
async fn attach_streams_replay_and_live_output_until_exit() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    let session_id = start_detached(&mux, "printf one; sleep 0.7; printf two").await;

    let mut stream = attach(&mux, &session_id, 0).await;
    let info = read_replay_info(&mut stream).await;
    assert_eq!(info.earliest_offset, 0);
    assert!(info.total_bytes <= 3, "early output before attach");

    let (text, exit) = pump_to_exit(&mut stream).await;
    assert_eq!(text, "onetwo");
    assert_eq!(exit.code, 0);
    assert_eq!(exit.signal, None);
}

#[tokio::test]
async fn attach_ack_trims_the_replay_window() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    let session_id = start_detached(&mux, "printf aaaaaaaa; sleep 0.7; printf bbbbbbbb").await;

    let mut stream = attach(&mux, &session_id, 0).await;
    let info = read_replay_info(&mut stream).await;
    assert_eq!(info.earliest_offset, 0);
    assert_eq!(info.total_bytes, 8);

    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let first: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(first.text, "aaaaaaaa");

    write_json(
        &mut stream,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: info.total_bytes,
            terminal: false,
            caller_fetch: false,
        },
    )
    .await
    .unwrap();

    // The ack is applied asynchronously by the daemon.
    let reached = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let mut probe = attach(&mux, &session_id, info.total_bytes).await;
            let probe_info = read_replay_info(&mut probe).await;
            if probe_info.earliest_offset >= info.total_bytes {
                return probe_info;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("ack should trim the replay window");
    assert!(reached.earliest_offset >= info.total_bytes);
    assert!(reached.total_bytes >= reached.earliest_offset);
}

#[tokio::test]
async fn finished_exec_write_stays_attachable_until_terminal_ack() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    let session_id = start_detached(&mux, "printf head; sleep 0.5; printf tail").await;

    let mut write = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: session_id.clone(),
                chars: String::new(),
                yield_time_ms: Some(2000),
                max_output_tokens: None,
                pty_size: None,
            },
        )
        .await;
    let completed: ExecResponse =
        read_response_json(&mut write, remote_exec_mux::RpcOperation::ExecWrite)
            .await
            .unwrap();
    assert!(!completed.running());

    let mut stream = attach(&mux, &session_id, 0).await;
    let replay = read_replay_info(&mut stream).await;
    let (output, exit) = pump_to_exit(&mut stream).await;
    assert_eq!(output, "headtail");
    assert_eq!(exit.code, 0);
    write_json(
        &mut stream,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: replay.total_bytes.max(output.len() as u64),
            terminal: true,
            caller_fetch: false,
        },
    )
    .await
    .unwrap();
    tokio::io::AsyncWriteExt::shutdown(&mut stream)
        .await
        .unwrap();

    let mut terminal = None;
    tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let mut probe = attach(&mux, &session_id, output.len() as u64).await;
            let (kind, body) = read_frame(&mut probe).await.unwrap();
            if kind == MessageKind::Error {
                terminal = Some(
                    serde_json::from_slice::<remote_exec_proto::wire_contract::Error>(&body)
                        .unwrap(),
                );
                break;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("terminal ack should release the finished session");
    assert_eq!(terminal.unwrap().code, "unknown_session");
}

#[tokio::test]
async fn attach_unknown_session_returns_structured_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let mut stream = attach(&mux, "sess_missing", 0).await;
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
    assert_eq!(error.code, "unknown_session");
}

#[tokio::test]
async fn terminate_owned_exec_waits_for_output_capture_to_finish() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    let session_id = start_detached(&mux, "printf before; sleep 30").await;

    let mut terminate = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecTerminate,
            &ExecTerminateRequest {
                daemon_session_id: session_id.clone(),
            },
        )
        .await;
    let result: ExecTerminateResponse =
        read_response_json(&mut terminate, remote_exec_mux::RpcOperation::ExecTerminate)
            .await
            .unwrap();
    assert!(result.terminated);

    let mut stream = attach(&mux, &session_id, 0).await;
    let replay = read_replay_info(&mut stream).await;
    let (output, _) = pump_to_exit(&mut stream).await;
    assert_eq!(output, "before");
    write_json(
        &mut stream,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: replay.total_bytes.max(output.len() as u64),
            terminal: true,
            caller_fetch: false,
        },
    )
    .await
    .unwrap();
}
