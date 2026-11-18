use crate::support::rpc_codec::read_response_json;
use std::time::Duration;

#[cfg(unix)]
use remote_exec_mux::write_json;
use remote_exec_mux::{MuxStream, RpcOperation, read_frame};
use remote_exec_proto::generated::contract::MessageKind;
#[cfg(unix)]
use remote_exec_proto::rpc::ExecWriteRequest;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest};
use remote_exec_proto::wire_contract::*;

mod support;

use support::exec::{accept_start, attach, collect_to_exit, release};
use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn request(cmd: &str, tty: bool) -> ExecOpen {
    ExecOpen::Start(ExecStartRequest {
        cmd: cmd.into(),
        workdir: None,
        shell: None,
        tty,
        login: Some(false),
    })
}

async fn provisional(
    mux: &support::mux_client::TestMux,
    cmd: &str,
    tty: bool,
) -> (MuxStream, ExecControlResponse) {
    let mut stream = mux
        .write_request(RpcOperation::ExecOpen, &request(cmd, tty))
        .await;
    let response = read_response_json(&mut stream, RpcOperation::ExecOpen)
        .await
        .unwrap();
    (stream, response)
}

async fn start_detached(
    mux: &support::mux_client::TestMux,
    cmd: &str,
    tty: bool,
) -> ExecControlResponse {
    let (mut stream, response) = provisional(mux, cmd, tty).await;
    accept_start(&mut stream).await;
    response
}

#[cfg(unix)]
async fn replay_info(stream: &mut MuxStream) -> ReplayInfo {
    let (kind, _) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOpened);
    let (kind, body) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ReplayInfo);
    serde_json::from_slice(&body).unwrap()
}

async fn gone(mux: &support::mux_client::TestMux, id: &str) {
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let mut probe = attach(mux, id, 0).await;
            if let Ok((MessageKind::Error, body)) = read_frame(&mut probe).await {
                let error: Error = serde_json::from_slice(&body).unwrap();
                if error.code == "unknown_session" {
                    return;
                }
                assert_eq!(error.code, "busy");
            }
            tokio::task::yield_now().await;
        }
    })
    .await
    .expect("actual source registry must release");
}

#[cfg(target_os = "linux")]
#[tokio::test]
async fn abandon_joins_reader_while_escaped_descendant_keeps_the_pipe_open() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "max_open_sessions = 1\n").await;
    let mux = fixture.connect_mux().await;
    let daemon_id = mux.welcome.metadata.daemon_id.clone();
    let (mut stream, response) = provisional(&mux, support::exec::ESCAPED_PIPE_WRITER, false).await;
    accept_start(&mut stream).await;
    let escaped = support::exec::EscapedPipeWriter::observe(&mut stream).await;
    // A leader exit cannot turn the still-open pipe into successful output EOF.
    assert!(
        tokio::time::timeout(Duration::from_millis(100), read_frame(&mut stream))
            .await
            .is_err()
    );
    drop(stream);
    tokio::time::timeout(
        Duration::from_secs(3),
        release(
            &mux,
            &response.daemon_session_id,
            ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
        ),
    )
    .await
    .expect("Abandon must wake and join the actual output reader");
    escaped.assert_alive();
    assert!(!source_dir(&fixture, &daemon_id, &response).exists());
    gone(&mux, &response.daemon_session_id).await;
    let (mut next, _) = provisional(&mux, "printf reclaimed", false).await;
    accept_start(&mut next).await;
    assert_eq!(collect_to_exit(&mut next).await.0, "reclaimed");
}

#[cfg(target_os = "linux")]
#[tokio::test]
async fn shutdown_joins_reader_while_escaped_descendant_keeps_the_pipe_open() {
    let mut fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let (mut stream, _) = provisional(&mux, support::exec::ESCAPED_PIPE_WRITER, false).await;
    accept_start(&mut stream).await;
    let escaped = support::exec::EscapedPipeWriter::observe(&mut stream).await;
    tokio::time::timeout(Duration::from_secs(3), fixture.shutdown())
        .await
        .expect("daemon shutdown must wake and join actual readers");
    escaped.assert_alive();
}

#[cfg(unix)]
fn source_dir(
    fixture: &support::fixture::DaemonFixture,
    daemon_id: &str,
    response: &ExecControlResponse,
) -> std::path::PathBuf {
    fixture
        .workdir
        .parent()
        .unwrap()
        .join("exec-replay")
        .join(daemon_id)
        .join(&response.daemon_instance_id)
        .join(&response.daemon_session_id)
}

#[tokio::test]
async fn incomplete_takeover_is_reclaimed_at_every_byte_without_restarting() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-start-cancel").await;
    let takeover = support::mux_client::frame_bytes(MessageKind::ExecTakeover, &ExecTakeover {});
    for cut in 0..takeover.len() {
        let (mut stream, response) = provisional(&mux, "true", false).await;
        stream.write_all(&takeover[..cut]).await.unwrap();
        mux.client.ping(Duration::from_secs(1)).await.unwrap();
        drop(stream);
        gone(&mux, &response.daemon_session_id).await;
    }
    let response = start_detached(&mux, "printf recovered", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    assert_eq!(collect_to_exit(&mut output).await.0, "recovered");
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(9),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn provisional_source_uses_physical_owner_without_implicitly_completing_takeover() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let owner = support::mux_client::connect(fixture.addr, "creator").await;
    let other = support::mux_client::connect(fixture.addr, "other").await;
    let (creator, response) = provisional(
        &owner,
        "stty raw -echo; printf ready; dd bs=1 count=1 2>/dev/null >/dev/null; printf wrote; sleep 30",
        true,
    ).await;
    let id = response.daemon_session_id.clone();
    for (operation, request) in [
        (
            RpcOperation::ExecOpen,
            serde_json::to_value(ExecOpen::Resume(ExecResume {
                daemon_session_id: id.clone(),
                from_offset: 0,
            }))
            .unwrap(),
        ),
        (
            RpcOperation::ExecWrite,
            serde_json::to_value(ExecWriteRequest {
                daemon_session_id: id.clone(),
                chars: "x".into(),
                pty_size: None,
            })
            .unwrap(),
        ),
        (
            RpcOperation::ExecStop,
            serde_json::to_value(ExecStop {
                daemon_session_id: id.clone(),
                cause: ExecCloseCause::Stopped,
            })
            .unwrap(),
        ),
        (
            RpcOperation::ExecRelease,
            serde_json::to_value(ExecRelease {
                daemon_session_id: id.clone(),
                mode: ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
            })
            .unwrap(),
        ),
    ] {
        let mut stream = other.write_request(operation, &request).await;
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        assert_eq!(
            serde_json::from_slice::<Error>(&body).unwrap().code,
            "unauthorized"
        );
    }
    let mut resumed = attach(&owner, &id, 0).await;
    replay_info(&mut resumed).await;
    let (kind, body) = read_frame(&mut resumed).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        serde_json::from_slice::<ExecOutputChunk>(&body)
            .unwrap()
            .text,
        "ready"
    );
    let mut input = owner
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: id.clone(),
                chars: "x".into(),
                pty_size: None,
            },
        )
        .await;
    let _: ExecControlResponse = read_response_json(&mut input, RpcOperation::ExecWrite)
        .await
        .unwrap();
    let (kind, body) = read_frame(&mut resumed).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        serde_json::from_slice::<ExecOutputChunk>(&body)
            .unwrap()
            .text,
        "wrote"
    );
    // Resume and input do not inherit the original creation cleanup duty.
    // Losing Start before Takeover must cancel this attached reader as well.
    drop(creator);
    gone(&owner, &id).await;
}

#[tokio::test]
async fn explicit_abandon_releases_provisional_source_without_waiting_for_takeover() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let owner = support::mux_client::connect(fixture.addr, "creator-abandon").await;
    let (creator, response) = provisional(&owner, "sleep 30", false).await;
    tokio::time::timeout(
        Duration::from_secs(3),
        release(
            &owner,
            &response.daemon_session_id,
            ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
        ),
    )
    .await
    .expect("Abandon must wake the creator's provisional attachment");
    gone(&owner, &response.daemon_session_id).await;
    drop(creator);
}

#[cfg(unix)]
#[tokio::test]
async fn slow_takeover_cannot_be_selected_by_concurrent_capacity_admission() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-takeover").await;
    let gate = fixture.workdir.join("release");
    let (mut first, response) = provisional(
        &mux,
        &format!(
            "printf preserved; while [ ! -f '{}' ]; do sleep 0.02; done",
            gate.display()
        ),
        false,
    )
    .await;
    let mut second = mux
        .write_request(RpcOperation::ExecOpen, &request("printf invalid", false))
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        read_response_json::<ExecControlResponse>(&mut second, RpcOperation::ExecOpen),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(error.to_string().contains("exec_session_limit_exceeded"));
    accept_start(&mut first).await;
    std::fs::write(gate, b"done").unwrap();
    let (text, exit) = collect_to_exit(&mut first).await;
    assert_eq!((text.as_str(), exit.code), ("preserved", 0));
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn invalid_request_is_rejected_before_stopping_a_capacity_victim() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\nallow_login_shell = false\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-preflight").await;
    let gate = fixture.workdir.join("release");
    let response = start_detached(
        &mux,
        &format!(
            "while [ ! -f '{}' ]; do sleep 0.02; done; printf survived",
            gate.display()
        ),
        false,
    )
    .await;
    for (workdir, login, expected) in [
        (
            Some(fixture.workdir.join("missing").display().to_string()),
            Some(false),
            "bad_request",
        ),
        (None, Some(true), "login_shell_disabled"),
    ] {
        let open = ExecOpen::Start(ExecStartRequest {
            cmd: "true".into(),
            workdir,
            shell: None,
            tty: false,
            login,
        });
        let mut invalid = mux.write_request(RpcOperation::ExecOpen, &open).await;
        let error = tokio::time::timeout(
            Duration::from_secs(2),
            read_response_json::<ExecControlResponse>(&mut invalid, RpcOperation::ExecOpen),
        )
        .await
        .unwrap()
        .unwrap_err();
        assert!(error.to_string().contains(expected), "{error}");
    }
    std::fs::write(gate, b"done").unwrap();
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (text, exit) = collect_to_exit(&mut output).await;
    assert_eq!((text.as_str(), exit.code), ("survived", 0));
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[tokio::test]
async fn terminal_fin_preserves_source_until_an_independent_exact_release() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-terminal").await;
    let response = start_detached(&mux, "printf headtail; exit 7", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (text, exit) = collect_to_exit(&mut output).await;
    assert_eq!((text.as_str(), exit.code), ("headtail", 7));
    assert!(matches!(
        read_frame(&mut output).await,
        Err(remote_exec_mux::FrameError::Eof)
    ));
    let mut resumed = attach(&mux, &response.daemon_session_id, 0).await;
    assert_eq!(collect_to_exit(&mut resumed).await.0, text);
    let mut invalid = mux
        .write_request(
            RpcOperation::ExecRelease,
            &ExecRelease {
                daemon_session_id: response.daemon_session_id.clone(),
                mode: ExecReleaseMode::Committed(7),
            },
        )
        .await;
    assert!(
        read_response_json::<ExecReleased>(&mut invalid, RpcOperation::ExecRelease)
            .await
            .is_err()
    );
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(8),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
    // Repeated confirmation depends on actual absence, with no tombstone.
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(8),
    )
    .await;
}

#[tokio::test]
async fn zero_output_terminal_releases_immediately_without_a_second_completion_flag() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-zero").await;
    let response = start_detached(&mux, "true", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut output).await;
    assert_eq!(exit.final_offset, 0);
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(0),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
}

#[cfg(unix)]
#[tokio::test]
async fn progress_trims_replay_and_empty_write_reports_activity_separately() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-progress").await;
    let gate = fixture.workdir.join("release");
    let response = start_detached(
        &mux,
        &format!(
            "printf aaaaaaaa; while [ ! -f '{}' ]; do sleep 0.02; done; printf bbbbbbbb",
            gate.display()
        ),
        false,
    )
    .await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let first: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!((first.from_offset, first.text.as_str()), (0, "aaaaaaaa"));
    write_json(
        &mut output,
        MessageKind::ExecProgress,
        &ExecProgress { through_offset: 8 },
    )
    .await
    .unwrap();
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let mut probe = attach(&mux, &response.daemon_session_id, 8).await;
            if replay_info(&mut probe).await.earliest_offset == 8 {
                break;
            }
            tokio::task::yield_now().await;
        }
    })
    .await
    .unwrap();
    let mut activity = mux
        .write_request(
            RpcOperation::ExecWrite,
            &remote_exec_proto::rpc::ExecWriteRequest {
                daemon_session_id: response.daemon_session_id.clone(),
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let _: remote_exec_proto::rpc::ExecControlResponse =
        read_response_json(&mut activity, RpcOperation::ExecWrite)
            .await
            .unwrap();
    std::fs::write(gate, b"done").unwrap();
    let (tail, exit) = collect_to_exit(&mut output).await;
    assert_eq!(tail, "bbbbbbbb");
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[tokio::test]
async fn incomplete_release_at_every_byte_keeps_a_finished_source_until_complete() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let response = start_detached(&mux, "printf retained", false).await;
    let mut initial = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut initial).await;
    let frame = support::mux_client::frame_bytes(
        MessageKind::ExecRelease,
        &ExecRelease {
            daemon_session_id: response.daemon_session_id.clone(),
            mode: ExecReleaseMode::Committed(exit.final_offset),
        },
    );
    for cut in 0..frame.len() {
        let mut stream = mux.client.open_stream().await.unwrap();
        stream.write_all(&frame[..cut]).await.unwrap();
        mux.client.ping(Duration::from_secs(1)).await.unwrap();
        drop(stream);
        let mut probe = attach(&mux, &response.daemon_session_id, 0).await;
        assert_eq!(collect_to_exit(&mut probe).await.0, "retained");
    }
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
}

#[cfg(unix)]
#[tokio::test]
async fn release_cleanup_error_keeps_quota_and_continues_after_waiter_cancellation() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-delete").await;
    let daemon_id = mux.welcome.metadata.daemon_id.clone();
    let response = start_detached(&mux, "printf retained", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut output).await;
    let path = source_dir(&fixture, &daemon_id, &response);
    let fault = support::DirectoryCleanupFault::new(&path);
    let mut first = mux
        .write_request(
            RpcOperation::ExecRelease,
            &ExecRelease {
                daemon_session_id: response.daemon_session_id.clone(),
                mode: ExecReleaseMode::Committed(exit.final_offset),
            },
        )
        .await;
    assert!(
        tokio::time::timeout(Duration::from_millis(150), read_frame(&mut first))
            .await
            .is_err()
    );
    drop(first);
    let mut control = mux
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: response.daemon_session_id.clone(),
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let retained: ExecControlResponse = read_response_json(&mut control, RpcOperation::ExecWrite)
        .await
        .unwrap();
    assert_eq!(retained.daemon_session_id, response.daemon_session_id);
    let mut second = mux
        .write_request(
            RpcOperation::ExecRelease,
            &ExecRelease {
                daemon_session_id: response.daemon_session_id.clone(),
                mode: ExecReleaseMode::Committed(exit.final_offset),
            },
        )
        .await;
    assert!(
        tokio::time::timeout(Duration::from_millis(100), read_frame(&mut second))
            .await
            .is_err()
    );
    fault.restore();
    let _: ExecReleased = tokio::time::timeout(
        Duration::from_secs(3),
        read_response_json(&mut second, RpcOperation::ExecRelease),
    )
    .await
    .unwrap()
    .unwrap();
    assert!(!path.exists());
    gone(&mux, &response.daemon_session_id).await;
    let next = start_detached(&mux, "printf reused", false).await;
    let mut output = attach(&mux, &next.daemon_session_id, 0).await;
    assert_eq!(collect_to_exit(&mut output).await.0, "reused");
    release(&mux, &next.daemon_session_id, ExecReleaseMode::Committed(6)).await;
}

#[cfg(unix)]
#[tokio::test]
async fn capture_failure_is_a_terminal_and_needs_explicit_abandon_release() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-capture").await;
    let daemon_id = mux.welcome.metadata.daemon_id.clone();
    let gate = fixture.workdir.join("release");
    let (mut stream, response) = provisional(
        &mux,
        &format!(
            "while [ ! -f '{}' ]; do sleep 0.02; done; exit 0",
            gate.display()
        ),
        false,
    )
    .await;
    let path = source_dir(&fixture, &daemon_id, &response);
    std::fs::create_dir(path.join("exit.json")).unwrap();
    accept_start(&mut stream).await;
    std::fs::write(gate, b"done").unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecTerminal);
    let terminal: SourceTerminal = serde_json::from_slice(&body).unwrap();
    let SourceOutcome::CaptureFailed(failure) = &terminal.outcome else {
        panic!("capture failure expected");
    };
    assert_eq!(failure.error.code, "file_write_failed");
    assert_eq!(failure.process_exit, Some(ProcessExit::Code(0)));
    assert!(matches!(
        read_frame(&mut stream).await,
        Err(remote_exec_mux::FrameError::Eof)
    ));
    assert!(
        path.exists(),
        "a source terminal does not implicitly release resources"
    );
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
    )
    .await;
    assert!(!path.exists());
    gone(&mux, &response.daemon_session_id).await;
}

#[cfg(unix)]
#[tokio::test]
async fn replay_read_failure_after_terminal_keeps_the_committed_process_result() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-read-failure").await;
    let daemon_id = mux.welcome.metadata.daemon_id.clone();
    let response = start_detached(&mux, "printf retained; exit 23", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut output).await;
    assert_eq!(exit.code, 23);
    let path = source_dir(&fixture, &daemon_id, &response);
    std::fs::OpenOptions::new()
        .write(true)
        .open(path.join("output.log"))
        .unwrap()
        .set_len(0)
        .unwrap();
    for _ in 0..2 {
        let mut failed = attach(&mux, &response.daemon_session_id, 0).await;
        replay_info(&mut failed).await;
        let (kind, body) = read_frame(&mut failed).await.unwrap();
        assert_eq!(kind, MessageKind::ExecReadFailure);
        let failure: ExecReadFailure = serde_json::from_slice(&body).unwrap();
        let terminal = failure
            .known_terminal
            .expect("immutable source terminal remains known");
        assert_eq!(
            terminal.outcome,
            SourceOutcome::Exited(ProcessExit::Code(23))
        );
        assert_eq!(terminal.final_offset, 8);
        assert!(matches!(
            read_frame(&mut failed).await,
            Err(remote_exec_mux::FrameError::Eof)
        ));
    }
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
    )
    .await;
}

#[tokio::test]
async fn resume_input_fin_does_not_interrupt_live_output() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-half-close").await;
    let response = start_detached(&mux, "printf half-close-output", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    output.shutdown().await.unwrap();
    assert_eq!(collect_to_exit(&mut output).await.0, "half-close-output");
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(17),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn output_eof_waits_for_actual_process_exit() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-eof").await;
    let gate = fixture.workdir.join("release");
    let response = start_detached(
        &mux,
        &format!(
            "exec 1>&- 2>&-; while [ ! -f '{}' ]; do sleep 0.02; done; exit 23",
            gate.display()
        ),
        false,
    )
    .await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    assert!(
        tokio::time::timeout(Duration::from_millis(650), read_frame(&mut output))
            .await
            .is_err()
    );
    std::fs::write(gate, b"done").unwrap();
    let (_, exit) = collect_to_exit(&mut output).await;
    assert_eq!(exit.code, 23);
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(0),
    )
    .await;
}

#[cfg(target_os = "linux")]
#[tokio::test]
async fn terminal_waits_for_owned_descendants_even_after_they_close_stdio() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-group-finalize").await;
    let response = start_detached(
        &mux,
        "sleep 30 >/dev/null 2>&1 & printf '%s' $!; exit 23",
        false,
    )
    .await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (text, exit) = collect_to_exit(&mut output).await;
    assert_eq!(
        exit.code, 23,
        "normal cleanup preserves the real leader result"
    );
    let child = text.parse::<u32>().unwrap();
    if let Ok(status) = std::fs::read_to_string(format!("/proc/{child}/stat")) {
        let state = status
            .rsplit_once(')')
            .unwrap()
            .1
            .trim()
            .chars()
            .next()
            .unwrap();
        assert_eq!(
            state, 'Z',
            "owned descendant must have exited before terminal is visible"
        );
    }
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
}

#[cfg(unix)]
#[tokio::test]
async fn stop_acceptance_does_not_wait_for_output_replay_or_release() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-stop").await;
    let response = start_detached(&mux, "sleep 30 & printf leader-exiting; exit 23", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    let chunk: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
    assert_eq!(chunk.text, "leader-exiting");
    let mut stop = mux
        .write_request(
            RpcOperation::ExecStop,
            &ExecStop {
                daemon_session_id: response.daemon_session_id.clone(),
                cause: ExecCloseCause::Stopped,
            },
        )
        .await;
    let _: ExecStopped = tokio::time::timeout(
        Duration::from_secs(2),
        read_response_json(&mut stop, RpcOperation::ExecStop),
    )
    .await
    .unwrap()
    .unwrap();
    let (_, exit) = tokio::time::timeout(Duration::from_secs(3), collect_to_exit(&mut output))
        .await
        .unwrap();
    assert_eq!(exit.code, 23);
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn cancelled_stalled_stdin_retains_owned_stop_and_releases_capacity() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-stdin").await;
    let response=start_detached(&mux,"stty raw -echo; printf ready; dd bs=1 count=1 2>/dev/null >/dev/null; printf consumed; sleep 30",true).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecOutputChunk
    );
    let input = mux
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: response.daemon_session_id.clone(),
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
    assert_eq!(
        serde_json::from_slice::<ExecOutputChunk>(&body)
            .unwrap()
            .text,
        "consumed"
    );
    mux.client.ping(Duration::from_secs(1)).await.unwrap();
    drop(input);
    let (_, exit) = tokio::time::timeout(Duration::from_secs(3), collect_to_exit(&mut output))
        .await
        .unwrap();
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    let next = start_detached(&mux, "printf reused", false).await;
    let mut output = attach(&mux, &next.daemon_session_id, 0).await;
    assert_eq!(collect_to_exit(&mut output).await.0, "reused");
    release(&mux, &next.daemon_session_id, ExecReleaseMode::Committed(6)).await;
}

#[cfg(unix)]
#[tokio::test]
async fn cancelled_capacity_admission_keeps_its_shared_retirement_owner() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-capacity").await;
    let response = start_detached(&mux, "printf victim; sleep 30", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecOutputChunk
    );
    let incoming = mux
        .write_request(RpcOperation::ExecOpen, &request("printf next", false))
        .await;
    let (_, exit) = collect_to_exit(&mut output).await;
    drop(incoming);
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
}
