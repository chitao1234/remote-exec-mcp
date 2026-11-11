use remote_exec_mux::{
    BoxedIoStream, MuxState, RpcOperation, read_response_json, read_welcome, start_client,
    write_hello, write_request,
};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecResponse, ExecStartRequest, TargetInfoResponse};
use remote_exec_proto::wire_contract::Hello;
use tokio::net::TcpStream;
use yamux::Config;

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn hello() -> Hello {
    Hello {
        protocol_version: 2,
        broker_id: "broker-test".to_string(),
        capabilities: vec!["rpc".to_string()],
    }
}

async fn connect(
    fixture: &support::fixture::DaemonFixture,
) -> (remote_exec_mux::MuxHandle, remote_exec_mux::MuxStream) {
    let tcp = TcpStream::connect(fixture.addr).await.unwrap();
    let io: remote_exec_mux::BoxedIo = Box::new(tcp) as Box<dyn BoxedIoStream>;
    let (client, _, _) = start_client(io, Config::default());
    let mut control = client.open_stream().await.unwrap();
    write_hello(&mut control, &hello()).await.unwrap();
    let welcome = read_welcome(&mut control).await.unwrap();
    assert_eq!(welcome.daemon_id, DEFAULT_TEST_TARGET);
    assert_eq!(welcome.protocol_version, 2);
    (client, control)
}

#[tokio::test]
async fn mux_target_info_and_exec_round_trip() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let (client, _control) = connect(&fixture).await;

    let mut stream = client.open_stream().await.unwrap();
    write_request(&mut stream, RpcOperation::TargetInfo, &())
        .await
        .unwrap();
    let info: TargetInfoResponse = read_response_json(&mut stream, RpcOperation::TargetInfo)
        .await
        .unwrap();
    assert_eq!(info.target, DEFAULT_TEST_TARGET);

    let mut stream = client.open_stream().await.unwrap();
    write_request(
        &mut stream,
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
    .await
    .unwrap();
    let response: ExecResponse = read_response_json(&mut stream, RpcOperation::ExecStart)
        .await
        .unwrap();
    assert!(response.output().output.contains("mux-ok"));
}

#[tokio::test]
async fn mux_invalid_request_returns_structured_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let (client, _control) = connect(&fixture).await;

    let mut stream = client.open_stream().await.unwrap();
    remote_exec_mux::write_frame(&mut stream, MessageKind::ExecStartRequest, b"not-json")
        .await
        .unwrap();
    let error = read_response_json::<serde_json::Value>(&mut stream, RpcOperation::ExecStart)
        .await
        .expect_err("invalid request must fail");
    let message = error.to_string();
    assert!(message.contains("bad_request"), "{message}");
}

#[tokio::test]
async fn a_new_broker_connection_closes_the_previous_one() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let (_first, _first_control) = connect(&fixture).await;
    let (_second, _second_control) = connect(&fixture).await;

    let first_state = _first.state();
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
