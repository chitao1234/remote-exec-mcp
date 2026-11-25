use crate::support::rpc_codec::read_reply;
use std::time::Duration;

use remote_exec_mux::read_frame;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest};

mod support;

async fn create(mux: &support::mux_client::TestMux, command: &str) -> remote_exec_mux::MuxStream {
    mux.write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(
        &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
            cmd: command.into(),
            workdir: None,
            shell: None,
            tty: false,
            login: Some(false),
        }),
    )
    .await
}

#[cfg(target_os = "linux")]
#[tokio::test]
async fn owner_expiry_joins_reader_while_escaped_descendant_keeps_the_pipe_open() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        support::test_helpers::DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nbroker_disconnect_ttl_seconds = 1\n",
    )
    .await;
    let first = fixture
        .connect_mux_as("expired-reader-owner")
        .await
        .unwrap();
    let mut output = create(&first, support::exec::ESCAPED_PIPE_WRITER).await;
    let _: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut output)
            .await
            .unwrap();
    support::exec::accept_start(&mut output).await;
    let escaped = support::exec::TestBackgroundProcess::observe(&mut output).await;
    first.client.close();
    drop(output);
    let other = fixture.connect_mux_as("next-reader-owner").await.unwrap();
    tokio::time::timeout(Duration::from_secs(4), async {
        loop {
            let mut attempt = create(&other, "printf reclaimed").await;
            let (kind, body) = read_frame(&mut attempt).await.unwrap();
            if kind == MessageKind::ExecOpened {
                support::exec::accept_start(&mut attempt).await;
                assert_eq!(
                    support::exec::collect_to_exit(&mut attempt).await.0,
                    "reclaimed"
                );
                break;
            }
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire::decode(&body, attempt.protocol_minor()).unwrap();
            assert_eq!(error.code, "exec_session_limit_exceeded");
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    })
    .await
    .expect("owner expiry must join the reader and return actual source capacity");
    escaped.assert_alive();
}

#[tokio::test]
async fn disconnected_owner_expiry_reclaims_running_and_unacknowledged_finished_sources() {
    for command in ["sleep 30", "printf retained"] {
        let fixture = support::spawn::spawn_daemon_with_extra_config(
            support::test_helpers::DEFAULT_TEST_TARGET,
            "max_open_sessions = 1\nbroker_disconnect_ttl_seconds = 1\n",
        )
        .await;
        let first = support::mux_client::connect(fixture.addr, "old-owner").await;
        let mut output = create(&first, command).await;
        let old: ExecControlResponse =
            read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut output)
                .await
                .unwrap();
        support::exec::accept_start(&mut output).await;
        if command.starts_with("printf") {
            support::exec::collect_to_exit(&mut output).await;
        }
        first.client.close();
        drop(output);
        let other = support::mux_client::connect(fixture.addr, "new-owner").await;
        let mut denied = create(&other, "true").await;
        let (kind, body) = read_frame(&mut denied).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        let error: remote_exec_proto::wire_contract::Error =
            remote_exec_test_support::wire::decode(&body, denied.protocol_minor()).unwrap();
        assert_eq!(error.code, "exec_session_limit_exceeded");
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                let mut attempt = create(&other, "printf reclaimed").await;
                let (kind, body) = read_frame(&mut attempt).await.unwrap();
                if kind == MessageKind::ExecOpened {
                    let new: ExecControlResponse =
                        remote_exec_test_support::wire::decode(&body, attempt.protocol_minor())
                            .unwrap();
                    assert_ne!(new.daemon_session_id, old.daemon_session_id);
                    support::exec::accept_start(&mut attempt).await;
                    assert_eq!(
                        support::exec::collect_to_exit(&mut attempt).await.0,
                        "reclaimed"
                    );
                    break;
                }
                assert_eq!(kind, MessageKind::Error);
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
        })
        .await
        .expect("expired owner retained a source slot");
    }
}

#[tokio::test]
async fn an_unactivated_candidate_does_not_renew_disconnected_resource_retention() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        support::test_helpers::DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nbroker_disconnect_ttl_seconds = 1\n",
    )
    .await;
    let old = support::mux_client::connect(fixture.addr, "retained-owner").await;
    let mut output = create(&old, "printf retained").await;
    let _: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut output)
            .await
            .unwrap();
    support::exec::accept_start(&mut output).await;
    support::exec::collect_to_exit(&mut output).await;
    old.client.close();
    old.client.wait_closed().await;
    let mut candidate = fixture
        .connect_candidate_as("retained-owner")
        .await
        .unwrap();
    let other = fixture.connect_mux_as("other-owner").await.unwrap();
    tokio::time::timeout(Duration::from_secs(4), async {
        loop {
            let mut attempt = create(&other, "printf reclaimed").await;
            let (kind, body) = read_frame(&mut attempt).await.unwrap();
            if kind == MessageKind::ExecOpened {
                support::exec::accept_start(&mut attempt).await;
                assert_eq!(
                    support::exec::collect_to_exit(&mut attempt).await.0,
                    "reclaimed"
                );
                break;
            }
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire::decode(&body, attempt.protocol_minor()).unwrap();
            assert_eq!(error.code, "exec_session_limit_exceeded");
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    })
    .await
    .expect("candidate kept an expired broker's source capacity occupied");
    // The candidate observed the expired owner and cannot commit that stale
    // observation. Closing a rejected transport may precede its best-effort
    // error reply; rejection itself is the contract.
    candidate.activate().await.unwrap_err();
}

#[tokio::test]
async fn a_replacement_connection_keeps_sessions_past_the_old_disconnect_deadline() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        support::test_helpers::DEFAULT_TEST_TARGET,
        "broker_disconnect_ttl_seconds = 1\n",
    )
    .await;
    let first = support::mux_client::connect(fixture.addr, "same-owner").await;
    let mut output = create(&first, "printf retained; sleep 30").await;
    let response: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut output)
            .await
            .unwrap();
    support::exec::accept_start(&mut output).await;
    let replacement = support::mux_client::connect(fixture.addr, "same-owner").await;
    first.client.close();
    drop(output);
    tokio::time::sleep(Duration::from_millis(1200)).await;
    let mut restored = support::exec::attach(&replacement, &response.daemon_session_id, 0).await;
    assert_eq!(
        read_frame(&mut restored).await.unwrap().0,
        MessageKind::ExecOpened
    );
    assert_eq!(
        read_frame(&mut restored).await.unwrap().0,
        MessageKind::ReplayInfo
    );
    let mut stop = replacement
        .write_request::<remote_exec_proto::generated::messages::message::ExecStop>(
            &remote_exec_proto::wire_contract::ExecStop {
                daemon_session_id: response.daemon_session_id,
                cause: remote_exec_proto::wire_contract::ExecCloseCause::Stopped,
            },
        )
        .await;
    let terminated: remote_exec_proto::wire_contract::ExecStopped =
        read_reply::<remote_exec_proto::generated::messages::message::ExecStopped>(&mut stop)
            .await
            .unwrap();
    assert_eq!(terminated, remote_exec_proto::wire_contract::ExecStopped {});
}

#[cfg(unix)]
#[tokio::test]
async fn an_expired_owner_cannot_turn_a_still_physical_source_into_released() {
    use remote_exec_proto::wire_contract::{ExecCloseCause, ExecRelease, ExecReleaseMode};
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        support::test_helpers::DEFAULT_TEST_TARGET,
        "broker_disconnect_ttl_seconds = 1\n",
    )
    .await;
    let first = support::mux_client::connect(fixture.addr, "retained-owner").await;
    let mut output = create(&first, "printf retained").await;
    let response: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut output)
            .await
            .unwrap();
    support::exec::accept_start(&mut output).await;
    support::exec::collect_to_exit(&mut output).await;
    let path = remote_exec_test_support::replay::only_file(
        &fixture.workdir.parent().unwrap().join("exec-replay"),
    );
    let fault = support::FileCleanupFault::new(&path);
    first.client.close();
    drop(output);
    // This is the configured owner-expiry deadline, not a cleanup grace.
    tokio::time::sleep(Duration::from_millis(1300)).await;
    let replacement = support::mux_client::connect(fixture.addr, "retained-owner").await;
    let release = ExecRelease {
        daemon_session_id: response.daemon_session_id.clone(),
        mode: ExecReleaseMode::Abandon(ExecCloseCause::Abandoned),
    };
    let mut denied = replacement
        .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(&release)
        .await;
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        read_reply::<remote_exec_proto::generated::messages::message::ExecReleased>(&mut denied),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(error.to_string().contains("unauthorized"), "{error}");
    assert!(
        path.exists(),
        "auth ledger disappearance cannot confirm physical resource release"
    );
    fault.restore();
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let mut probe = replacement
                .write_request::<remote_exec_proto::generated::messages::message::ExecRelease>(
                    &release,
                )
                .await;
            match read_reply::<remote_exec_proto::generated::messages::message::ExecReleased>(
                &mut probe,
            )
            .await
            {
                Ok(_) => {
                    assert!(!path.exists());
                    break;
                }
                Err(error) => assert!(error.to_string().contains("unauthorized"), "{error}"),
            }
            tokio::task::yield_now().await;
        }
    })
    .await
    .expect("the original cleanup owner must finish after the fault is removed");
}
