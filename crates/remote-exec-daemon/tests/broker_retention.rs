use std::time::Duration;

use remote_exec_mux::{RpcOperation, read_frame, read_response_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest};

mod support;

async fn create(mux: &support::mux_client::TestMux, command: &str) -> remote_exec_mux::MuxStream {
    mux.write_request(
        RpcOperation::ExecStart,
        &ExecStartRequest {
            cmd: command.into(),
            workdir: None,
            shell: None,
            tty: false,
            login: Some(false),
        },
    )
    .await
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
        let old: ExecControlResponse = read_response_json(&mut output, RpcOperation::ExecStart)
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
        let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body).unwrap();
        assert_eq!(error.code, "exec_session_limit_exceeded");
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                let mut attempt = create(&other, "printf reclaimed").await;
                let (kind, body) = read_frame(&mut attempt).await.unwrap();
                if kind == MessageKind::ExecStartResponse {
                    let new: ExecControlResponse = serde_json::from_slice(&body).unwrap();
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
async fn a_replacement_connection_keeps_sessions_past_the_old_disconnect_deadline() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        support::test_helpers::DEFAULT_TEST_TARGET,
        "broker_disconnect_ttl_seconds = 1\n",
    )
    .await;
    let first = support::mux_client::connect(fixture.addr, "same-owner").await;
    let mut output = create(&first, "printf retained; sleep 30").await;
    let response: ExecControlResponse = read_response_json(&mut output, RpcOperation::ExecStart)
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
        MessageKind::ReplayInfo
    );
    let mut stop = replacement
        .write_request(
            RpcOperation::ExecTerminate,
            &remote_exec_proto::wire_contract::ExecTerminateRequest {
                daemon_session_id: response.daemon_session_id,
            },
        )
        .await;
    let terminated: remote_exec_proto::wire_contract::ExecTerminateResponse =
        read_response_json(&mut stop, RpcOperation::ExecTerminate)
            .await
            .unwrap();
    assert!(terminated.terminated);
}
