use remote_exec_mux::{MuxState, RpcOperation, read_response_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecResponse, ExecStartRequest, TargetInfoResponse};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn mux_target_info_and_exec_round_trip() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    assert_eq!(mux.welcome.daemon_id, DEFAULT_TEST_TARGET);
    assert_eq!(mux.welcome.protocol_version, 2);

    let mut stream = mux.write_request(RpcOperation::TargetInfo, &()).await;
    let info: TargetInfoResponse = read_response_json(&mut stream, RpcOperation::TargetInfo)
        .await
        .unwrap();
    assert_eq!(info.target, DEFAULT_TEST_TARGET);

    let mut stream = mux
        .write_request(
            RpcOperation::ExecStart,
            &ExecStartRequest {
                creation_id: None,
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
