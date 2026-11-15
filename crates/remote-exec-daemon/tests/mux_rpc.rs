use remote_exec_mux::{MuxState, RpcOperation, read_response_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{
    ExecResponse, ExecStartRequest, ExecWriteRequest, TargetInfoResponse,
};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn mux_target_info_and_exec_round_trip() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    assert_eq!(mux.welcome.daemon_id, DEFAULT_TEST_TARGET);
    assert_eq!(mux.welcome.protocol_version, 3);

    let mut stream = mux.write_request(RpcOperation::TargetInfo, &()).await;
    let info: TargetInfoResponse = read_response_json(&mut stream, RpcOperation::TargetInfo)
        .await
        .unwrap();
    assert_eq!(info.target, DEFAULT_TEST_TARGET);

    let mut stream = mux
        .write_request(
            RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: "printf mux-ok".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(250),
                max_output_tokens: None,
                login: None,
            },
        )
        .await;
    let response: ExecResponse = read_response_json(&mut stream, RpcOperation::ExecStart)
        .await
        .unwrap();
    assert!(response.output().output.contains("mux-ok"));
}

#[tokio::test]
async fn mux_invalid_request_returns_structured_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let mut stream = mux
        .write_raw(MessageKind::ExecStartRequest, b"not-json")
        .await;
    let error = read_response_json::<serde_json::Value>(&mut stream, RpcOperation::ExecStart)
        .await
        .expect_err("invalid request must fail");
    let message = error.to_string();
    assert!(message.contains("bad_request"), "{message}");
}

#[tokio::test]
async fn a_new_broker_connection_closes_the_previous_one() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let first = support::mux_client::connect(fixture.addr, "broker-test").await;
    let _second = support::mux_client::connect(fixture.addr, "broker-test").await;

    let first_state = first.client.state();
    let closed = tokio::time::timeout(std::time::Duration::from_secs(5), async {
        let mut state = first_state;
        loop {
            if matches!(&*state.borrow_and_update(), MuxState::Closed(_)) {
                break;
            }
            state.changed().await.unwrap();
        }
    })
    .await;
    assert!(
        closed.is_ok(),
        "the previous connection should be cancelled"
    );
}

#[tokio::test]
async fn two_brokers_can_use_one_daemon_without_cross_broker_access() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let broker_a = support::mux_client::connect(fixture.addr, "broker-a").await;
    let broker_b = support::mux_client::connect(fixture.addr, "broker-b").await;

    let mut stream = broker_a
        .write_request(
            RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(100),
                max_output_tokens: None,
                login: None,
            },
        )
        .await;
    let started: ExecResponse = read_response_json(&mut stream, RpcOperation::ExecStart)
        .await
        .unwrap();
    let daemon_session_id = started
        .daemon_session_id()
        .expect("broker A should own a live session")
        .to_string();

    let mut stream = broker_b
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: daemon_session_id.clone(),
                chars: String::new(),
                yield_time_ms: Some(0),
                max_output_tokens: None,
                pty_size: None,
            },
        )
        .await;
    let error = read_response_json::<ExecResponse>(&mut stream, RpcOperation::ExecWrite)
        .await
        .expect_err("broker B must not access broker A's session");
    assert!(error.to_string().contains("unauthorized"), "{error}");

    let mut stream = broker_a
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id,
                chars: String::new(),
                yield_time_ms: Some(0),
                max_output_tokens: None,
                pty_size: None,
            },
        )
        .await;
    read_response_json::<ExecResponse>(&mut stream, RpcOperation::ExecWrite)
        .await
        .expect("broker A should still access its own session");
}

async fn start_sleeping_session(mux: &support::mux_client::TestMux) -> ExecResponse {
    let mut stream = mux
        .write_request(
            RpcOperation::ExecStart,
            &ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(100),
                max_output_tokens: None,
                login: None,
            },
        )
        .await;
    read_response_json(&mut stream, RpcOperation::ExecStart)
        .await
        .unwrap()
}

fn remote_error(error: remote_exec_mux::RpcError) -> remote_exec_proto::error::Error {
    match error {
        remote_exec_mux::RpcError::Remote(error) => error,
        other => panic!("expected remote error, got {other}"),
    }
}

#[tokio::test]
async fn global_session_cap_evicts_same_broker_session() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 8\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let first = start_sleeping_session(&mux).await;
    let first_session_id = first.daemon_session_id().unwrap().to_string();

    let second = start_sleeping_session(&mux).await;
    assert!(second.running());

    let mut stream = mux
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: first_session_id,
                chars: String::new(),
                yield_time_ms: Some(0),
                max_output_tokens: None,
                pty_size: None,
            },
        )
        .await;
    let error = remote_error(
        read_response_json::<ExecResponse>(&mut stream, RpcOperation::ExecWrite)
            .await
            .expect_err("the previous same-broker session should have been retired"),
    );
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn broker_session_quota_evicts_same_broker_session() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 8\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let first = start_sleeping_session(&mux).await;
    let first_session_id = first.daemon_session_id().unwrap().to_string();

    let second = start_sleeping_session(&mux).await;
    assert!(second.running());

    let mut stream = mux
        .write_request(
            RpcOperation::ExecWrite,
            &ExecWriteRequest {
                daemon_session_id: first_session_id,
                chars: String::new(),
                yield_time_ms: Some(0),
                max_output_tokens: None,
                pty_size: None,
            },
        )
        .await;
    let error = remote_error(
        read_response_json::<ExecResponse>(&mut stream, RpcOperation::ExecWrite)
            .await
            .expect_err("the previous same-broker session should have been retired"),
    );
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn exec_attach_rejects_an_unknown_owner_handle() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let mut stream = mux
        .write_raw(
            MessageKind::ExecAttach,
            br#"{"daemon_session_id":"daemon-session-missing","from_offset":0}"#,
        )
        .await;
    let error = match remote_exec_mux::read_frame(&mut stream).await {
        Ok((MessageKind::Error, body)) => {
            let wire: remote_exec_proto::wire_contract::Error =
                serde_json::from_slice(&body).unwrap();
            remote_exec_proto::error::Error::from_wire(&wire)
        }
        other => panic!("expected unknown_session error, got {other:?}"),
    };
    assert_eq!(error.code.as_str(), "unknown_session");
}
