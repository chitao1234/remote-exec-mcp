use std::time::Duration;

use remote_exec_mux::{MuxStream, read_frame, read_response_json, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest, ExecWriteRequest};
use remote_exec_proto::wire_contract::{
    ExecAck, ExecOutputChunk, ExecTerminateRequest, ExecTerminateResponse, ReplayInfo,
};

mod support;

use support::exec::{attach, collect_to_exit as pump_to_exit};
use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

async fn start_detached(mux: &support::mux_client::TestMux, cmd: &str) -> String {
    start_detached_with_tty(mux, cmd, false).await
}

async fn start_detached_with_tty(
    mux: &support::mux_client::TestMux,
    cmd: &str,
    tty: bool,
) -> String {
    let mut stream = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: cmd.to_string(),
                workdir: None,
                shell: None,
                tty,
                login: None,
            },
        )
        .await;
    let response: ExecControlResponse =
        read_response_json(&mut stream, remote_exec_mux::RpcOperation::ExecStart)
            .await
            .unwrap();
    support::exec::accept_start(&mut stream).await;
    response.daemon_session_id
}

async fn read_replay_info(stream: &mut MuxStream) -> ReplayInfo {
    let (kind, body) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ReplayInfo);
    serde_json::from_slice(&body).unwrap()
}

#[tokio::test]
async fn incomplete_start_ack_is_reclaimed_at_every_byte_without_restarting() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-start-cancel").await;
    let ack = support::mux_client::frame_bytes(
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: 0,
            terminal: false,
            caller_fetch: false,
        },
    );
    for cut in 0..ack.len() {
        let mut stream = mux
            .write_request(
                remote_exec_mux::RpcOperation::ExecStart,
                &ExecStartRequest {
                    cmd: "true".into(),
                    workdir: None,
                    shell: None,
                    tty: false,
                    login: None,
                },
            )
            .await;
        let response: ExecControlResponse =
            read_response_json(&mut stream, remote_exec_mux::RpcOperation::ExecStart)
                .await
                .unwrap();
        stream.write_all(&ack[..cut]).await.unwrap();
        mux.client.ping(Duration::from_secs(1)).await.unwrap();
        drop(stream);
        tokio::time::timeout(Duration::from_secs(2), async {
            loop {
                let mut probe = attach(&mux, &response.daemon_session_id, 0).await;
                if let Ok((MessageKind::Error, body)) = read_frame(&mut probe).await {
                    let error: remote_exec_proto::wire_contract::Error =
                        serde_json::from_slice(&body).unwrap();
                    assert_eq!(error.code, "unknown_session");
                    break;
                }
                tokio::task::yield_now().await;
            }
        })
        .await
        .expect("every incomplete takeover must retire its provisional session");
    }
    let id = start_detached(&mux, "printf recovered").await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    assert_eq!(pump_to_exit(&mut output).await.0, "recovered");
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
    assert!(info.total_bytes <= 8);

    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let first: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(first.text, "aaaaaaaa");

    write_json(
        &mut stream,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: first.seq + first.text.len() as u64,
            terminal: false,
            caller_fetch: false,
        },
    )
    .await
    .unwrap();

    // The ack is applied asynchronously by the daemon.
    let reached = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let mut probe = attach(&mux, &session_id, 8).await;
            let probe_info = read_replay_info(&mut probe).await;
            if probe_info.earliest_offset >= 8 {
                return probe_info;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("ack should trim the replay window");
    assert!(reached.earliest_offset >= 8);
    assert!(reached.total_bytes >= reached.earliest_offset);
}

#[tokio::test]
async fn finished_exec_write_stays_attachable_until_terminal_ack() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    let session_id = start_detached(&mux, "printf headtail; exit 7").await;
    let mut initial = attach(&mux, &session_id, 0).await;
    read_replay_info(&mut initial).await;
    let (initial_output, initial_exit) = pump_to_exit(&mut initial).await;
    assert_eq!(initial_output, "headtail");
    assert_eq!(initial_exit.code, 7);
    // Without terminal ACK a finished command must remain available to write
    // control and to a subsequent replay attachment.
    drop(initial);

    let mut write = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: session_id.clone(),
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let completed: ExecControlResponse =
        read_response_json(&mut write, remote_exec_mux::RpcOperation::ExecWrite)
            .await
            .unwrap();
    assert_eq!(completed.daemon_session_id, session_id);

    let mut stream = attach(&mux, &session_id, 0).await;
    let replay = read_replay_info(&mut stream).await;
    let (output, exit) = pump_to_exit(&mut stream).await;
    assert_eq!(output, "headtail");
    assert_eq!(exit.code, 7);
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
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecAck);
    let retired: ExecAck = serde_json::from_slice(&body).unwrap();
    assert!(retired.terminal);
    assert_eq!(retired.through_offset, output.len() as u64);
    tokio::io::AsyncWriteExt::shutdown(&mut stream)
        .await
        .unwrap();

    // Confirmation means the slot is already retired, without a settling wait.
    let mut probe = attach(&mux, &session_id, output.len() as u64).await;
    let (kind, body) = read_frame(&mut probe).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let terminal: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
    assert_eq!(terminal.code, "unknown_session");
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
    let mut prefix = attach(&mux, &session_id, 0).await;
    read_replay_info(&mut prefix).await;
    let (kind, body) = read_frame(&mut prefix).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        serde_json::from_slice::<ExecOutputChunk>(&body)
            .unwrap()
            .text,
        "before"
    );
    drop(prefix);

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

#[tokio::test]
async fn incomplete_terminal_ack_keeps_output_replayable() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let session_id = start_detached(&mux, "printf complete-output").await;
    let mut stream = attach(&mux, &session_id, 0).await;
    read_replay_info(&mut stream).await;
    let (text, exit) = pump_to_exit(&mut stream).await;
    assert_eq!(text, "complete-output");
    assert_eq!(exit.code, 0);
    let ack = support::mux_client::frame_bytes(
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: text.len() as u64,
            terminal: true,
            caller_fetch: false,
        },
    );
    stream.write_all(&ack[..ack.len() - 1]).await.unwrap();
    assert_eq!(mux.target_info().await.target, DEFAULT_TEST_TARGET);
    let mut replay = attach(&mux, &session_id, 0).await;
    read_replay_info(&mut replay).await;
    let (replayed, _) = pump_to_exit(&mut replay).await;
    assert_eq!(
        replayed, text,
        "incomplete ACK cannot trim replay or retire the process handle"
    );
    drop(replay);
    stream.write_all(&ack[ack.len() - 1..]).await.unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecAck);
    let confirmed: ExecAck = serde_json::from_slice(&body).unwrap();
    assert!(confirmed.terminal);
    let mut gone = attach(&mux, &session_id, 0).await;
    assert_eq!(read_frame(&mut gone).await.unwrap().0, MessageKind::Error);
}

#[tokio::test]
async fn output_remains_readable_after_the_attach_input_is_half_closed() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-half-close").await;
    let session_id = start_detached(&mux, "printf half-close-output").await;
    let mut stream = attach(&mux, &session_id, 0).await;
    stream.shutdown().await.unwrap();
    read_replay_info(&mut stream).await;
    let (text, exit) = pump_to_exit(&mut stream).await;
    assert_eq!(text, "half-close-output");
    assert_eq!(exit.code, 0);
    // No terminal ACK was sent on the half-closed input. The process output
    // remains available to acknowledge through a new attach stream.
    let mut resumed = attach(&mux, &session_id, 0).await;
    read_replay_info(&mut resumed).await;
    assert_eq!(pump_to_exit(&mut resumed).await.0, text);
    assert_eq!(mux.target_info().await.target, DEFAULT_TEST_TARGET);
}

#[cfg(unix)]
#[tokio::test]
async fn closed_output_waits_for_the_actual_process_exit_status() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-eof-before-exit").await;
    let release = fixture.workdir.join("release-exit");
    let command = format!(
        "exec 1>&- 2>&-; while [ ! -f '{}' ]; do sleep 0.02; done; exit 23",
        release.display()
    );
    let id = start_detached(&mux, &command).await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    // Cross the removed 500ms EOF fallback while the process is held at an
    // explicit barrier. No terminal state may be inferred from capture EOF.
    assert!(
        tokio::time::timeout(Duration::from_millis(650), read_frame(&mut output))
            .await
            .is_err()
    );
    std::fs::write(release, b"exit now").unwrap();
    let (_, exit) = tokio::time::timeout(Duration::from_secs(5), pump_to_exit(&mut output))
        .await
        .unwrap();
    assert_eq!(exit.code, 23);
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: 0,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
}

#[cfg(unix)]
#[tokio::test]
async fn explicit_stop_retires_descendants_after_the_process_leader_exits() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-stop-after-leader").await;
    let id = start_detached(&mux, "sleep 30 & printf 'leader-exiting'; exit 23").await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let chunk: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(chunk.text, "leader-exiting");
    // The leader has no more work after publishing this output. Native exit
    // observation proceeds independently of a slow inherited output handle.
    tokio::time::sleep(Duration::from_millis(100)).await;
    let mut stop = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecTerminate,
            &ExecTerminateRequest {
                daemon_session_id: id,
            },
        )
        .await;
    let response: ExecTerminateResponse = tokio::time::timeout(
        Duration::from_secs(3),
        read_response_json(&mut stop, remote_exec_mux::RpcOperation::ExecTerminate),
    )
    .await
    .unwrap()
    .unwrap();
    assert!(response.terminated);
    let (remaining, exit) = tokio::time::timeout(Duration::from_secs(3), pump_to_exit(&mut output))
        .await
        .unwrap();
    assert_eq!(exit.code, 23);
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: (chunk.text.len() + remaining.len()) as u64,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
    let next = start_detached(&mux, "printf reused").await;
    let mut next = attach(&mux, &next, 0).await;
    read_replay_info(&mut next).await;
    assert_eq!(pump_to_exit(&mut next).await.0, "reused");
}

#[cfg(unix)]
#[tokio::test]
async fn cancelled_stalled_stdin_stops_its_session_without_blocking_control_or_capacity() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-stalled-stdin").await;
    let id = start_detached_with_tty(&mux, "stty raw -echo; printf ready; dd bs=1 count=1 2>/dev/null >/dev/null; printf consumed; sleep 30", true).await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let initial: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(initial.text, "ready");
    let request = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: id,
                chars: "x".repeat(4 * 1024 * 1024),
                pty_size: None,
            },
        )
        .await;
    let (kind, body) = tokio::time::timeout(Duration::from_secs(2), read_frame(&mut output))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let consumed: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(consumed.text, "consumed");
    mux.client
        .ping(Duration::from_secs(1))
        .await
        .expect("stalled stdin cannot occupy the mux event loop");
    drop(request);
    let (remaining, _) = tokio::time::timeout(Duration::from_secs(3), pump_to_exit(&mut output))
        .await
        .expect("cancelling an active stdin write must stop and join it");
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: (initial.text.len() + consumed.text.len() + remaining.len()) as u64,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
    let next = start_detached(&mux, "printf capacity-reused").await;
    let mut next = attach(&mux, &next, 0).await;
    read_replay_info(&mut next).await;
    assert_eq!(pump_to_exit(&mut next).await.0, "capacity-reused");
}

#[cfg(unix)]
#[tokio::test]
async fn request_deadline_stops_stalled_stdin_and_the_slot_can_be_retired() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "request_timeout_ms = 500\nmax_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-stdin-deadline").await;
    let id = start_detached_with_tty(&mux, "stty raw -echo; printf ready; sleep 30", true).await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let initial: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    let mut request = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: id,
                chars: "x".repeat(4 * 1024 * 1024),
                pty_size: None,
            },
        )
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(3),
        read_response_json::<ExecControlResponse>(
            &mut request,
            remote_exec_mux::RpcOperation::ExecWrite,
        ),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(error.to_string().contains("request_timeout"), "{error}");
    let (remaining, _) = tokio::time::timeout(Duration::from_secs(3), pump_to_exit(&mut output))
        .await
        .unwrap();
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: (initial.text.len() + remaining.len()) as u64,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
    let next = start_detached(&mux, "true").await;
    assert!(!next.is_empty());
}

#[tokio::test]
async fn cancelled_capacity_admission_keeps_retiring_its_selected_source_without_an_ack() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-capacity-cancel").await;
    let id = start_detached(&mux, "sleep 30").await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    let request = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: "true".into(),
                workdir: None,
                shell: None,
                tty: false,
                login: Some(false),
            },
        )
        .await;
    // A real terminal event proves the daemon accepted the victim's stop.
    tokio::time::timeout(Duration::from_secs(3), pump_to_exit(&mut output))
        .await
        .unwrap();
    drop(request);
    mux.client.ping(Duration::from_secs(1)).await.unwrap();
    // Disconnecting this source attachment abandons the detached replay policy,
    // while the selected retirement continues without the cancelled creator.
    drop(output);
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let mut probe = attach(&mux, &id, 0).await;
            let (kind, _) = read_frame(&mut probe).await.unwrap();
            if kind == MessageKind::Error {
                break;
            }
            assert_eq!(kind, MessageKind::ReplayInfo);
            drop(probe);
            tokio::task::yield_now().await;
        }
    })
    .await
    .expect("an accepted capacity retirement must have an owner after caller cancellation");
    let next = start_detached(&mux, "printf capacity-restored").await;
    let mut output = attach(&mux, &next, 0).await;
    read_replay_info(&mut output).await;
    let (text, _) = pump_to_exit(&mut output).await;
    assert_eq!(text, "capacity-restored");
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: text.len() as u64,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
}

#[tokio::test]
async fn concurrent_capacity_waiters_preserve_one_attached_victim_until_terminal_ack() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-capacity-shared").await;
    let id = start_detached(&mux, "sleep 30").await;
    let mut output = attach(&mux, &id, 0).await;
    read_replay_info(&mut output).await;
    let request = ExecStartRequest {
        cmd: "printf replacement".into(),
        workdir: None,
        shell: None,
        tty: false,
        login: Some(false),
    };
    let mut first = mux
        .write_request(remote_exec_mux::RpcOperation::ExecStart, &request)
        .await;
    let mut second = mux
        .write_request(remote_exec_mux::RpcOperation::ExecStart, &request)
        .await;
    let (text, _) = tokio::time::timeout(Duration::from_secs(3), pump_to_exit(&mut output))
        .await
        .unwrap();
    // Both calls must wait for the attached victim's real retirement, rather
    // than racing its disappearance or silently discarding its replay.
    assert!(
        tokio::time::timeout(
            Duration::from_millis(30),
            read_response_json::<ExecControlResponse>(
                &mut first,
                remote_exec_mux::RpcOperation::ExecStart
            )
        )
        .await
        .is_err()
    );
    write_json(
        &mut output,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: text.len() as u64,
            terminal: true,
            caller_fetch: true,
        },
    )
    .await
    .unwrap();
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecAck
    );
    async fn finish_creation(stream: &mut MuxStream) -> Result<(), remote_exec_mux::RpcError> {
        let _: ExecControlResponse =
            read_response_json(stream, remote_exec_mux::RpcOperation::ExecStart).await?;
        support::exec::accept_start(stream).await;
        let (text, _) = pump_to_exit(stream).await;
        write_json(
            stream,
            MessageKind::ExecAck,
            &ExecAck {
                through_offset: text.len() as u64,
                terminal: true,
                caller_fetch: true,
            },
        )
        .await
        .unwrap();
        assert_eq!(read_frame(stream).await.unwrap().0, MessageKind::ExecAck);
        Ok(())
    }
    let (first_result, second_result) = tokio::time::timeout(Duration::from_secs(5), async {
        tokio::join!(finish_creation(&mut first), finish_creation(&mut second))
    })
    .await
    .unwrap();
    assert!(first_result.is_ok() || second_result.is_ok());
    for result in [first_result, second_result] {
        if let Err(error) = result {
            let remote_exec_mux::RpcError::Remote(error) = error else {
                panic!("expected admission error")
            };
            assert_eq!(
                error.code.as_str(),
                "exec_session_limit_exceeded",
                "a concurrent loser is a capacity error, not a stale victim error"
            );
        }
    }
}
