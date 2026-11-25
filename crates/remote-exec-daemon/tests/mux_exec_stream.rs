use crate::support::rpc_codec::read_reply;
use std::time::Duration;

use remote_exec_mux::{MuxStream, read_frame};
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
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(&request(
            cmd, tty,
        ))
        .await;
    let response =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut stream)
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

#[tokio::test]
async fn stdin_rejects_unexpected_and_truncated_frames_after_admitting_the_writer() {
    use tokio::io::AsyncWriteExt;
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "max_open_sessions = 1\n").await;
    let mux = fixture.connect_mux().await;
    let command = if cfg!(windows) {
        "set /p TEST_INPUT="
    } else {
        "IFS= read -r input"
    };
    for truncated in [false, true] {
        let session = start_detached(&mux, command, true).await;
        let mut output = attach(&mux, &session.daemon_session_id, 0).await;
        replay_info(&mut output).await;
        let mut input = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
                &ExecWriteStart {
                    daemon_session_id: session.daemon_session_id.clone(),
                    content_bytes: 9,
                    pty_size: None,
                },
            )
            .await;
        remote_exec_mux::write_frame(&mut input, MessageKind::RawData, b"x")
            .await
            .unwrap();
        if truncated {
            let bytes =
                remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"12345678")
                    .unwrap();
            input.write_all(&bytes[..bytes.len() - 1]).await.unwrap();
            input.shutdown().await.unwrap();
        } else {
            remote_exec_mux::write_frame(&mut input, MessageKind::ExecProgress, b"unexpected")
                .await
                .unwrap();
        }
        let result = tokio::time::timeout(
            Duration::from_secs(5),
            read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
                &mut input,
            ),
        )
        .await
        .unwrap();
        let Err(remote_exec_mux::RpcError::Remote(error)) = result else {
            panic!("wanted a typed stdin error, got {result:?}");
        };
        assert_eq!(error.code.as_str(), "bad_request");
        let expected = if truncated {
            "invalid_stdin_stream"
        } else {
            "unexpected_stdin_frame"
        };
        assert_eq!(error.details.to_json()["reason"], expected);
        let (_, exit) = tokio::time::timeout(Duration::from_secs(5), collect_to_exit(&mut output))
            .await
            .unwrap();
        release(
            &mux,
            &session.daemon_session_id,
            ExecReleaseMode::Committed(exit.final_offset),
        )
        .await;
    }
    mux.client.ping(Duration::from_secs(2)).await.unwrap();
}

#[tokio::test]
async fn unexpected_output_control_closes_only_the_attachment() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let command = if cfg!(windows) {
        "ping -n 20 127.0.0.1 >nul"
    } else {
        "sleep 30"
    };
    let session = start_detached(&mux, command, false).await;
    let mut output = attach(&mux, &session.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    remote_exec_mux::write_frame(&mut output, MessageKind::RawData, b"unexpected")
        .await
        .unwrap();
    tokio::time::timeout(Duration::from_secs(5), output.abort_handle().closed())
        .await
        .unwrap();
    let mut retry = attach(&mux, &session.daemon_session_id, 0).await;
    replay_info(&mut retry).await;
    drop(retry);
    release(
        &mux,
        &session.daemon_session_id,
        ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
    )
    .await;
}

#[tokio::test]
async fn stdin_metadata_rejection_does_not_wait_for_body_or_fin() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let mut input = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: "missing-source".into(),
                content_bytes: 1 << 30,
                pty_size: None,
            },
        )
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
            &mut input,
        ),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "unknown_session")
    );
    mux.client.ping(Duration::from_secs(2)).await.unwrap();
}

#[cfg(unix)]
#[tokio::test]
async fn empty_stdin_poll_accepts_stopped_source_but_not_a_released_source() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let response = start_detached(&mux, "printf ready; sleep 30", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecOutputChunk
    );
    let mut stop = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecStop>(&ExecStop {
            daemon_session_id: response.daemon_session_id.clone(),
            cause: ExecCloseCause::Stopped,
        })
        .await;
    let _: ExecStopped =
        read_reply::<remote_exec_proto::generated::messages::message::ExecStopped>(&mut stop)
            .await
            .unwrap();
    let (_, exit) = collect_to_exit(&mut output).await;
    let metadata = ExecWriteStart {
        daemon_session_id: response.daemon_session_id.clone(),
        content_bytes: 0,
        pty_size: None,
    };
    let mut poll = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(&metadata)
        .await;
    remote_exec_mux::write_frame(&mut poll, MessageKind::RawData, &[])
        .await
        .unwrap();
    poll.shutdown().await.unwrap();
    let _: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(&mut poll)
            .await
            .unwrap();

    let mut late_poll = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(&metadata)
        .await;
    remote_exec_mux::write_frame(&mut late_poll, MessageKind::RawData, &[])
        .await
        .unwrap();
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
    late_poll.shutdown().await.unwrap();
    let error = read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
        &mut late_poll,
    )
    .await
    .unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "unknown_session")
    );
}

#[cfg(unix)]
#[tokio::test]
async fn pipe_interrupt_waits_for_fin_and_escalates_if_sigint_is_ignored() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    for ignores_interrupt in [false, true] {
        let cmd = if ignores_interrupt {
            "trap '' INT TERM; printf ready; while :; do sleep 1; done"
        } else {
            "trap 'printf interrupted; exit 23' INT; printf ready; while :; do sleep 1; done"
        };
        let response = start_detached(&mux, cmd, false).await;
        let mut output = attach(&mux, &response.daemon_session_id, 0).await;
        replay_info(&mut output).await;
        assert_eq!(
            read_frame(&mut output).await.unwrap().0,
            MessageKind::ExecOutputChunk
        );
        let start = ExecWriteStart {
            daemon_session_id: response.daemon_session_id.clone(),
            content_bytes: 6,
            pty_size: None,
        };
        let mut abandoned = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
                &start,
            )
            .await;
        remote_exec_mux::write_frame(&mut abandoned, MessageKind::RawData, b"Ctrl+C")
            .await
            .unwrap();
        abandoned.flush().await.unwrap();
        assert!(
            tokio::time::timeout(Duration::from_millis(350), read_frame(&mut output))
                .await
                .is_err()
        );
        abandoned.abort_handle().abort();
        mux.client.ping(Duration::from_secs(2)).await.unwrap();
        assert!(
            tokio::time::timeout(Duration::from_millis(350), read_frame(&mut output))
                .await
                .is_err()
        );
        let mut committed = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
                &start,
            )
            .await;
        for bytes in [b"cTr".as_slice(), b"L-", b"c"] {
            remote_exec_mux::write_frame(&mut committed, MessageKind::RawData, bytes)
                .await
                .unwrap();
        }
        committed.shutdown().await.unwrap();
        let _: ExecControlResponse = read_reply::<
            remote_exec_proto::generated::messages::message::ExecWriteResponse,
        >(&mut committed)
        .await
        .unwrap();
        let (text, exit) =
            tokio::time::timeout(Duration::from_secs(3), collect_to_exit(&mut output))
                .await
                .unwrap();
        if ignores_interrupt {
            assert_eq!(exit.signal, Some(9));
        } else {
            assert_eq!(text, "interrupted");
            assert_eq!(exit.code, 23);
        }
        release(
            &mux,
            &response.daemon_session_id,
            ExecReleaseMode::Committed(exit.final_offset),
        )
        .await;
    }
}

#[cfg(unix)]
#[tokio::test]
async fn stdin_fragmented_utf8_and_crlf_finish_with_one_control_response() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let response = start_detached(
        &mux,
        "stty -echo; printf ready; read line; printf 'received:<%s>' \"$line\"",
        true,
    )
    .await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        remote_exec_test_support::wire::decode::<ExecOutputChunk>(&body, output.protocol_minor())
            .unwrap()
            .text,
        "ready"
    );
    let content = "中\r\n".as_bytes();
    let mut input = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: response.daemon_session_id.clone(),
                content_bytes: content.len() as u64,
                pty_size: None,
            },
        )
        .await;
    for byte in content {
        remote_exec_mux::write_frame(&mut input, MessageKind::RawData, &[*byte])
            .await
            .unwrap();
    }
    // Let the consumed input finish the process before FIN reaches its control
    // stream. Natural process-group cleanup must not invalidate that write.
    let (text, exit) = collect_to_exit(&mut output).await;
    assert_eq!(text, "received:<中>");
    assert_eq!(exit.code, 0);
    input.shutdown().await.unwrap();
    let written: ExecControlResponse = read_reply::<
        remote_exec_proto::generated::messages::message::ExecWriteResponse,
    >(&mut input)
    .await
    .unwrap();
    assert_eq!(written.daemon_session_id, response.daemon_session_id);
    let mut late_input = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: response.daemon_session_id.clone(),
                content_bytes: 1,
                pty_size: None,
            },
        )
        .await;
    let error = read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
        &mut late_input,
    )
    .await
    .unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "exec_session_exited")
    );
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn stopped_source_rejects_input_that_still_has_unwritten_bytes() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let response = start_detached(
        &mux,
        "stty raw -echo; printf ready; dd bs=1 count=1 2>/dev/null >/dev/null; printf consumed; sleep 30",
        true,
    )
    .await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    replay_info(&mut output).await;
    assert_eq!(
        read_frame(&mut output).await.unwrap().0,
        MessageKind::ExecOutputChunk
    );
    let mut input = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: response.daemon_session_id.clone(),
                content_bytes: 2,
                pty_size: None,
            },
        )
        .await;
    remote_exec_mux::write_frame(&mut input, MessageKind::RawData, b"x")
        .await
        .unwrap();
    let (kind, body) = read_frame(&mut output).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        remote_exec_test_support::wire::decode::<ExecOutputChunk>(&body, output.protocol_minor())
            .unwrap()
            .text,
        "consumed"
    );
    let mut stop = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecStop>(&ExecStop {
            daemon_session_id: response.daemon_session_id.clone(),
            cause: ExecCloseCause::Stopped,
        })
        .await;
    let _: ExecStopped =
        read_reply::<remote_exec_proto::generated::messages::message::ExecStopped>(&mut stop)
            .await
            .unwrap();
    let error = read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
        &mut input,
    )
    .await
    .unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::RpcError::Remote(error) if matches!(error.code.as_str(), "exec_session_closing" | "exec_session_exited"))
    );
    let (_, exit) = collect_to_exit(&mut output).await;
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn stdin_rejects_truncated_and_invalid_utf8_after_partial_input_and_recovers() {
    use tokio::io::AsyncWriteExt;
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "max_open_sessions = 1\n").await;
    let mux = fixture.connect_mux().await;
    for bytes in [vec![b'x'], vec![0xe4]] {
        let response = start_detached(&mux, "stty -echo; printf ready; sleep 30", true).await;
        let mut output = attach(&mux, &response.daemon_session_id, 0).await;
        replay_info(&mut output).await;
        assert_eq!(
            read_frame(&mut output).await.unwrap().0,
            MessageKind::ExecOutputChunk
        );
        let mut input = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
                &ExecWriteStart {
                    daemon_session_id: response.daemon_session_id.clone(),
                    content_bytes: 2,
                    pty_size: None,
                },
            )
            .await;
        remote_exec_mux::write_frame(&mut input, MessageKind::RawData, &bytes)
            .await
            .unwrap();
        input.shutdown().await.unwrap();
        let error =
            read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
                &mut input,
            )
            .await
            .unwrap_err();
        assert!(
            matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "bad_request")
        );
        // The ordinary prefix may already have reached stdin; explicit abandon
        // also handles the all-incomplete-codepoint case without waiting for EOF.
        drop(output);
        release(
            &mux,
            &response.daemon_session_id,
            ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
        )
        .await;
        gone(&mux, &response.daemon_session_id).await;
    }
    let next = start_detached(&mux, "printf reused", false).await;
    let mut output = attach(&mux, &next.daemon_session_id, 0).await;
    let (text, exit) = collect_to_exit(&mut output).await;
    assert_eq!(text, "reused");
    release(
        &mux,
        &next.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn stdin_rejects_excess_bytes_and_invalid_utf8_after_a_written_prefix() {
    let fixture =
        spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "max_open_sessions = 1\n").await;
    let mux = fixture.connect_mux().await;
    for (invalid, reason) in [
        (b"yz".as_slice(), "stdin_length"),
        (b"\xff".as_slice(), "stdin_utf8"),
    ] {
        let (id, mut output) = start_stdin_probe(&mux).await;
        let mut input = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
                &ExecWriteStart {
                    daemon_session_id: id.clone(),
                    content_bytes: 2,
                    pty_size: None,
                },
            )
            .await;
        remote_exec_mux::write_frame(&mut input, MessageKind::RawData, b"x")
            .await
            .unwrap();
        expect_stdin_probe_output(&mut output, "consumed").await;
        remote_exec_mux::write_frame(&mut input, MessageKind::RawData, invalid)
            .await
            .unwrap();
        let error = tokio::time::timeout(
            Duration::from_secs(3),
            read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
                &mut input,
            ),
        )
        .await
        .expect("invalid stdin must be rejected before FIN")
        .unwrap_err();
        let remote_exec_mux::RpcError::Remote(error) = error else {
            panic!("expected a typed stdin rejection, got {error}");
        };
        assert_eq!(error.code.as_str(), "bad_request");
        assert_eq!(error.details.to_json()["reason"], reason);
        assert_stdin_probe_stopped(&mux, &id, &mut output).await;
    }
    assert_exec_capacity_reusable(&mux).await;
}

async fn replay_info(stream: &mut MuxStream) -> ReplayInfo {
    let (kind, _) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOpened);
    let (kind, body) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ReplayInfo);
    remote_exec_test_support::wire::decode(&body, stream.protocol_minor()).unwrap()
}

async fn gone(mux: &support::mux_client::TestMux, id: &str) {
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let mut probe = attach(mux, id, 0).await;
            if let Ok((MessageKind::Error, body)) = read_frame(&mut probe).await {
                let error: Error =
                    remote_exec_test_support::wire::decode(&body, probe.protocol_minor()).unwrap();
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
    let (mut stream, response) = provisional(&mux, support::exec::ESCAPED_PIPE_WRITER, false).await;
    accept_start(&mut stream).await;
    let escaped = support::exec::TestBackgroundProcess::observe(&mut stream).await;
    // A leader exit cannot turn the still-open pipe into successful output EOF.
    assert!(
        tokio::time::timeout(Duration::from_millis(100), read_frame(&mut stream))
            .await
            .is_err()
    );
    let replay_path = source_file(&fixture);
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
    assert!(!replay_path.exists());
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
    let escaped = support::exec::TestBackgroundProcess::observe(&mut stream).await;
    tokio::time::timeout(Duration::from_secs(3), fixture.shutdown())
        .await
        .expect("daemon shutdown must wake and join actual readers");
    escaped.assert_alive();
}

#[cfg(unix)]
fn source_file(fixture: &support::fixture::DaemonFixture) -> std::path::PathBuf {
    remote_exec_test_support::replay::only_file(
        &fixture.workdir.parent().unwrap().join("exec-replay"),
    )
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
    let takeover = support::mux_client::frame_bytes::<
        remote_exec_proto::generated::messages::message::ExecTakeover,
    >(&ExecTakeover {}, mux.welcome.protocol_minor);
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
async fn invalid_or_missing_takeover_stops_provisional_exec_and_releases_its_slot() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "request_timeout_ms = 1500\nmax_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = fixture.connect_mux().await;
    for send_wrong_frame in [true, false] {
        let (mut stream, response) =
            provisional(&mux, "printf started; exec sleep 30", false).await;
        let capture = source_file(&fixture);
        if send_wrong_frame {
            remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, b"unexpected")
                .await
                .unwrap();
        }
        let result = tokio::time::timeout(Duration::from_secs(4), read_frame(&mut stream))
            .await
            .expect("the daemon must close the failed takeover");
        assert!(result.is_err(), "{result:?}");
        gone(&mux, &response.daemon_session_id).await;
        assert!(!capture.exists());
    }
    assert_exec_capacity_reusable(&mux).await;
}

#[cfg(unix)]
#[tokio::test]
async fn exec_start_deadline_keeps_eviction_owned_and_does_not_spawn_the_waiter() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "request_timeout_ms = 1500\nmax_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = fixture.connect_mux().await;
    let first = start_detached(&mux, "printf retained", false).await;
    let mut output = attach(&mux, &first.daemon_session_id, 0).await;
    assert_eq!(collect_to_exit(&mut output).await.0, "retained");
    let capture = source_file(&fixture);
    let fault = support::FileCleanupFault::new(&capture);
    let mut incoming = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(&request(
            "touch must-not-run",
            false,
        ))
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(4),
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut incoming),
    )
    .await
    .expect("the start deadline must expire while eviction is pending")
    .unwrap_err();
    assert!(matches!(error, remote_exec_mux::RpcError::Remote(error)
        if error.code.as_str() == "request_timeout" && error.message.is_empty()));
    assert!(capture.is_dir());

    fault.restore();
    gone(&mux, &first.daemon_session_id).await;
    assert!(!capture.exists());
    assert_exec_capacity_reusable(&mux).await;
    assert!(!fixture.workdir.join("must-not-run").exists());
}

#[cfg(unix)]
#[tokio::test]
async fn replacement_connection_reclaims_a_source_waiting_for_takeover() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let old = fixture.connect_mux_as("takeover-owner").await.unwrap();
    let (_pending, response) = provisional(&old, "exec sleep 30", false).await;
    let capture = source_file(&fixture);
    let replacement = fixture.connect_mux_as("takeover-owner").await.unwrap();
    tokio::time::timeout(Duration::from_secs(3), old.client.wait_closed())
        .await
        .unwrap();
    gone(&replacement, &response.daemon_session_id).await;
    assert!(!capture.exists());
    assert_exec_capacity_reusable(&replacement).await;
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
    let requests = [
        other
            .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(
                &ExecOpen::Resume(ExecResume {
                    daemon_session_id: id.clone(),
                    from_offset: 0,
                }),
            )
            .await,
        other
            .exec_write(&ExecWriteRequest {
                daemon_session_id: id.clone(),
                chars: "x".into(),
                pty_size: None,
            })
            .await,
        other
            .write_request::<remote_exec_proto::generated::messages::message::ExecStop>(&ExecStop {
                daemon_session_id: id.clone(),
                cause: ExecCloseCause::Stopped,
            })
            .await,
        other
            .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(
                &ExecRelease {
                    daemon_session_id: id.clone(),
                    mode: ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
                },
            )
            .await,
    ];
    for mut stream in requests {
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        assert_eq!(
            remote_exec_test_support::wire::decode::<Error>(&body, stream.protocol_minor())
                .unwrap()
                .code,
            "unauthorized"
        );
    }
    let mut resumed = attach(&owner, &id, 0).await;
    replay_info(&mut resumed).await;
    let (kind, body) = read_frame(&mut resumed).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        remote_exec_test_support::wire::decode::<ExecOutputChunk>(&body, resumed.protocol_minor())
            .unwrap()
            .text,
        "ready"
    );
    let mut input = owner
        .exec_write(&ExecWriteRequest {
            daemon_session_id: id.clone(),
            chars: "x".into(),
            pty_size: None,
        })
        .await;
    let _: ExecControlResponse = read_reply::<
        remote_exec_proto::generated::messages::message::ExecWriteResponse,
    >(&mut input)
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut resumed).await.unwrap();
    assert_eq!(kind, MessageKind::ExecOutputChunk);
    assert_eq!(
        remote_exec_test_support::wire::decode::<ExecOutputChunk>(&body, resumed.protocol_minor())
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
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(&request(
            "printf invalid",
            false,
        ))
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut second),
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
        let mut invalid = mux
            .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(&open)
            .await;
        let error = tokio::time::timeout(
            Duration::from_secs(2),
            read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut invalid),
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
        .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(
            &ExecRelease {
                daemon_session_id: response.daemon_session_id.clone(),
                mode: ExecReleaseMode::Committed(7),
            },
        )
        .await;
    assert!(
        read_reply::<remote_exec_proto::generated::messages::message::ExecReleased>(&mut invalid)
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
    let first: ExecOutputChunk =
        remote_exec_test_support::wire::decode(&body, output.protocol_minor()).unwrap();
    assert_eq!((first.from_offset, first.text.as_str()), (0, "aaaaaaaa"));
    remote_exec_mux::write_message::<
        remote_exec_proto::generated::messages::message::ExecProgress,
    >(&mut output, &ExecProgress { through_offset: 8 })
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
        .exec_write(&remote_exec_proto::rpc::ExecWriteRequest {
            daemon_session_id: response.daemon_session_id.clone(),
            chars: String::new(),
            pty_size: None,
        })
        .await;
    let _: remote_exec_proto::rpc::ExecControlResponse = read_reply::<
        remote_exec_proto::generated::messages::message::ExecWriteResponse,
    >(&mut activity)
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
    let frame = support::mux_client::frame_bytes::<
        remote_exec_proto::generated::messages::message::ExecRelease,
    >(
        &ExecRelease {
            daemon_session_id: response.daemon_session_id.clone(),
            mode: ExecReleaseMode::Committed(exit.final_offset),
        },
        mux.welcome.protocol_minor,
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
    let response = start_detached(&mux, "printf retained", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut output).await;
    let path = source_file(&fixture);
    let fault = support::FileCleanupFault::new(&path);
    let mut first = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(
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
        .exec_write(&ExecWriteRequest {
            daemon_session_id: response.daemon_session_id.clone(),
            chars: String::new(),
            pty_size: None,
        })
        .await;
    let retained: ExecControlResponse = read_reply::<
        remote_exec_proto::generated::messages::message::ExecWriteResponse,
    >(&mut control)
    .await
    .unwrap();
    assert_eq!(retained.daemon_session_id, response.daemon_session_id);
    let mut second = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(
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
        read_reply::<remote_exec_proto::generated::messages::message::ExecReleased>(&mut second),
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
async fn replay_read_failure_after_terminal_keeps_the_committed_process_result() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-read-failure").await;
    let response = start_detached(&mux, "printf retained; exit 23", false).await;
    let mut output = attach(&mux, &response.daemon_session_id, 0).await;
    let (_, exit) = collect_to_exit(&mut output).await;
    assert_eq!(exit.code, 23);
    let path = source_file(&fixture);
    std::fs::OpenOptions::new()
        .write(true)
        .open(&path)
        .unwrap()
        .set_len(0)
        .unwrap();
    for _ in 0..2 {
        let mut failed = attach(&mux, &response.daemon_session_id, 0).await;
        replay_info(&mut failed).await;
        let (kind, body) = read_frame(&mut failed).await.unwrap();
        assert_eq!(kind, MessageKind::ExecReadFailure);
        let failure: ExecReadFailure =
            remote_exec_test_support::wire::decode(&body, failed.protocol_minor()).unwrap();
        assert_eq!(
            failure
                .error
                .details
                .get("phase")
                .and_then(|value| value.as_str()),
            Some("replay_read")
        );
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
async fn normal_terminal_and_committed_release_preserve_redirected_descendants() {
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
    let child = support::exec::TestBackgroundProcess::from_pid(text.parse().unwrap());
    child.assert_alive();
    release(
        &mux,
        &response.daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&mux, &response.daemon_session_id).await;
    child.assert_alive();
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
    let chunk: ExecOutputChunk =
        remote_exec_test_support::wire::decode(&body, output.protocol_minor()).unwrap();
    assert_eq!(chunk.text, "leader-exiting");
    let mut stop = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecStop>(&ExecStop {
            daemon_session_id: response.daemon_session_id.clone(),
            cause: ExecCloseCause::Stopped,
        })
        .await;
    let _: ExecStopped = tokio::time::timeout(
        Duration::from_secs(2),
        read_reply::<remote_exec_proto::generated::messages::message::ExecStopped>(&mut stop),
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
async fn start_stdin_probe(mux: &support::mux_client::TestMux) -> (String, MuxStream) {
    let response = start_detached(
        mux,
        "stty raw -echo; printf ready; dd bs=1 count=1 2>/dev/null >/dev/null; printf consumed; sleep 30",
        true,
    )
    .await;
    let id = response.daemon_session_id;
    let mut output = attach(mux, &id, 0).await;
    replay_info(&mut output).await;
    expect_stdin_probe_output(&mut output, "ready").await;
    (id, output)
}

#[cfg(unix)]
async fn expect_stdin_probe_output(output: &mut MuxStream, expected: &str) {
    tokio::time::timeout(Duration::from_secs(2), async {
        let mut received = String::new();
        while received.len() < expected.len() {
            let (kind, body) = read_frame(output).await.unwrap();
            assert_eq!(kind, MessageKind::ExecOutputChunk);
            let chunk: ExecOutputChunk =
                remote_exec_test_support::wire::decode(&body, output.protocol_minor()).unwrap();
            received.push_str(&chunk.text);
        }
        assert_eq!(received, expected);
    })
    .await
    .expect("stdin probe did not produce its expected output");
}

#[cfg(unix)]
async fn send_stalled_stdin(
    mux: &support::mux_client::TestMux,
    id: &str,
    output: &mut MuxStream,
) -> MuxStream {
    let mut input = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: id.into(),
                content_bytes: 4 * 1024 * 1024,
                pty_size: None,
            },
        )
        .await;
    remote_exec_mux::write_frame(&mut input, MessageKind::RawData, &vec![b'x'; 64 * 1024])
        .await
        .unwrap();
    expect_stdin_probe_output(output, "consumed").await;
    input
}

#[cfg(unix)]
async fn assert_stdin_probe_stopped(
    mux: &support::mux_client::TestMux,
    id: &str,
    output: &mut MuxStream,
) {
    let (text, exit) = tokio::time::timeout(Duration::from_secs(3), collect_to_exit(output))
        .await
        .unwrap();
    assert!(text.is_empty(), "{text:?}");
    assert!(exit.signal.is_some(), "{exit:?}");
    release(mux, id, ExecReleaseMode::Committed(exit.final_offset)).await;
    gone(mux, id).await;
}

#[cfg(unix)]
async fn assert_exec_capacity_reusable(mux: &support::mux_client::TestMux) {
    let next = start_detached(mux, "printf reused", false).await;
    let mut output = attach(mux, &next.daemon_session_id, 0).await;
    let (text, exit) = tokio::time::timeout(Duration::from_secs(3), collect_to_exit(&mut output))
        .await
        .unwrap();
    assert_eq!(text, "reused");
    release(
        mux,
        &next.daemon_session_id,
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
    let (id, mut output) = start_stdin_probe(&mux).await;
    let input = send_stalled_stdin(&mux, &id, &mut output).await;
    mux.client.ping(Duration::from_secs(1)).await.unwrap();
    drop(input);
    assert_stdin_probe_stopped(&mux, &id, &mut output).await;
    assert_exec_capacity_reusable(&mux).await;
}

#[cfg(unix)]
#[tokio::test]
async fn native_stdin_deadline_stops_process_and_releases_capacity() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\nrequest_timeout_ms = 1000\n",
    )
    .await;
    let mux = fixture.connect_mux().await;
    let (id, mut output) = start_stdin_probe(&mux).await;
    let mut input = send_stalled_stdin(&mux, &id, &mut output).await;
    let error = tokio::time::timeout(
        Duration::from_secs(4),
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
            &mut input,
        ),
    )
    .await
    .expect("the stdin write deadline must interrupt native I/O")
    .unwrap_err();
    let remote_exec_mux::RpcError::Remote(error) = error else {
        panic!("expected a typed stdin timeout, got {error}");
    };
    assert_eq!(error.code.as_str(), "stdin_write_timeout");
    assert_eq!(error.operation.as_deref(), Some("exec_write"));
    assert!(error.message.is_empty());
    assert_eq!(error.system.unwrap().kind, "timed_out");
    assert_stdin_probe_stopped(&mux, &id, &mut output).await;
    assert_exec_capacity_reusable(&mux).await;
}

#[cfg(unix)]
#[tokio::test]
async fn resize_only_requests_reject_non_tty_sessions_without_stopping_them() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let response = start_detached(&mux, "printf ready; sleep 30", false).await;
    let id = &response.daemon_session_id;
    let mut output = attach(&mux, id, 0).await;
    replay_info(&mut output).await;
    expect_stdin_probe_output(&mut output, "ready").await;
    let mut control = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecWriteStart>(
            &ExecWriteStart {
                daemon_session_id: id.clone(),
                content_bytes: 0,
                pty_size: Some(remote_exec_proto::rpc::ExecPtySize { rows: 32, cols: 96 }),
            },
        )
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
            &mut control,
        ),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(matches!(error, remote_exec_mux::RpcError::Remote(error)
        if error.code.as_str() == "tty_unsupported"));
    assert!(
        tokio::time::timeout(Duration::from_millis(100), read_frame(&mut output))
            .await
            .is_err()
    );
    release(
        &mux,
        id,
        ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
    )
    .await;
    gone(&mux, id).await;
    assert_exec_capacity_reusable(&mux).await;
}

#[cfg(unix)]
#[tokio::test]
async fn replacing_connection_joins_stalled_stdin_before_reclaiming_the_session() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let old = fixture.connect_mux_as("stdin-owner").await.unwrap();
    let (id, mut output) = start_stdin_probe(&old).await;
    let _input = send_stalled_stdin(&old, &id, &mut output).await;
    let replacement = fixture.connect_mux_as("stdin-owner").await.unwrap();
    tokio::time::timeout(Duration::from_secs(3), old.client.wait_closed())
        .await
        .expect("the replacement must fence the old connection");

    let mut resumed = attach(&replacement, &id, 0).await;
    let (text, exit) = tokio::time::timeout(Duration::from_secs(3), collect_to_exit(&mut resumed))
        .await
        .expect("the old input owner must stop the process despite losing the transport");
    assert_eq!(text, "readyconsumed");
    assert!(exit.signal.is_some(), "{exit:?}");
    release(
        &replacement,
        &id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    gone(&replacement, &id).await;
    assert_exec_capacity_reusable(&replacement).await;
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
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(&request(
            "printf next",
            false,
        ))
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
