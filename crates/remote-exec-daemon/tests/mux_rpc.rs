use crate::support::rpc_codec::read_response_json;
use remote_exec_mux::MuxState;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest, ExecWriteRequest};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn mux_welcome_metadata_and_exec_round_trip() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    assert_eq!(mux.welcome.daemon_id, DEFAULT_TEST_TARGET);
    assert_eq!(
        mux.welcome.protocol_minor,
        remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR
    );

    assert_eq!(mux.welcome.metadata.target, DEFAULT_TEST_TARGET);

    let mut stream = mux
        .write_request(
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "printf mux-ok".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let response: ExecControlResponse = read_response_json(&mut stream, MessageKind::ExecOpen)
        .await
        .unwrap();
    assert!(!response.daemon_session_id.is_empty());
    support::exec::accept_start(&mut stream).await;
    let mut output = stream;
    let (text, exit) = support::exec::collect_to_exit(&mut output).await;
    assert_eq!(text, "mux-ok");
    assert_eq!(exit.code, 0);
}

#[tokio::test]
async fn mux_invalid_request_returns_structured_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let mut stream = mux.write_raw(MessageKind::ExecOpen, b"not-json").await;
    let error = read_response_json::<serde_json::Value>(&mut stream, MessageKind::ExecOpen)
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
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let started: ExecControlResponse = read_response_json(&mut stream, MessageKind::ExecOpen)
        .await
        .unwrap();
    support::exec::accept_start(&mut stream).await;
    let daemon_session_id = started.daemon_session_id.clone();

    let mut stream = broker_b
        .write_request(
            MessageKind::ExecWriteRequest,
            &ExecWriteRequest {
                daemon_session_id: daemon_session_id.clone(),
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let error =
        read_response_json::<ExecControlResponse>(&mut stream, MessageKind::ExecWriteRequest)
            .await
            .expect_err("broker B must not access broker A's session");
    assert!(error.to_string().contains("unauthorized"), "{error}");

    let mut stream = broker_a
        .write_request(
            MessageKind::ExecWriteRequest,
            &ExecWriteRequest {
                daemon_session_id,
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    read_response_json::<ExecControlResponse>(&mut stream, MessageKind::ExecWriteRequest)
        .await
        .expect("broker A should still access its own session");
}

async fn start_sleeping_session(mux: &support::mux_client::TestMux) -> ExecControlResponse {
    let mut stream = mux
        .write_request(
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let response = read_response_json(&mut stream, MessageKind::ExecOpen)
        .await
        .unwrap();
    support::exec::accept_start(&mut stream).await;
    response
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
    let first_session_id = first.daemon_session_id.clone();

    let second = start_sleeping_session(&mux).await;
    assert!(!second.daemon_session_id.is_empty());

    let mut stream = mux
        .write_request(
            MessageKind::ExecWriteRequest,
            &ExecWriteRequest {
                daemon_session_id: first_session_id,
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let error = remote_error(
        read_response_json::<ExecControlResponse>(&mut stream, MessageKind::ExecWriteRequest)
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
    let first_session_id = first.daemon_session_id.clone();

    let second = start_sleeping_session(&mux).await;
    assert!(!second.daemon_session_id.is_empty());

    let mut stream = mux
        .write_request(
            MessageKind::ExecWriteRequest,
            &ExecWriteRequest {
                daemon_session_id: first_session_id,
                chars: String::new(),
                pty_size: None,
            },
        )
        .await;
    let error = remote_error(
        read_response_json::<ExecControlResponse>(&mut stream, MessageKind::ExecWriteRequest)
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
            MessageKind::ExecOpen,
            &remote_exec_proto::id_tlv::value::encode(
                &remote_exec_proto::wire_contract::ExecOpen::Resume(
                    remote_exec_proto::wire_contract::ExecResume {
                        daemon_session_id: "daemon-session-missing".into(),
                        from_offset: 0,
                    },
                ),
                0,
            )
            .unwrap(),
        )
        .await;
    let error = match remote_exec_mux::read_frame(&mut stream).await {
        Ok((MessageKind::Error, body)) => {
            let wire: remote_exec_proto::wire_contract::Error =
                remote_exec_test_support::wire_fixture::decode(&body).unwrap();
            remote_exec_proto::error::Error::from_wire(&wire)
        }
        other => panic!("expected unknown_session error, got {other:?}"),
    };
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn partial_management_frame_does_not_block_native_ping_or_other_streams() {
    use remote_exec_proto::wire_contract::ForwardRemove;
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let frame = support::mux_client::frame_bytes(
        MessageKind::ForwardRemove,
        &ForwardRemove {
            forward_id: "missing".into(),
        },
    );
    for cut in 1..frame.len() {
        let mut stream = mux.client.open_stream().await.unwrap();
        stream.write_all(&frame[..cut]).await.unwrap();
        mux.client
            .ping(std::time::Duration::from_secs(1))
            .await
            .unwrap();
        mux.assert_alive().await;
        support::mux_client::write_fragmented_bytes(&mut stream, &frame[cut..]).await;
        assert_eq!(
            remote_exec_mux::read_frame(&mut stream).await.unwrap().0,
            MessageKind::ForwardRemoveAck
        );
    }
}

#[tokio::test]
async fn incomplete_rpc_request_cannot_execute_its_mutation() {
    use remote_exec_proto::rpc::{FileWriteRequest, FileWriteResponse};
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    for complete in [false, true] {
        let path = fixture.workdir.join(if complete {
            "completed.txt"
        } else {
            "truncated.txt"
        });
        let request = FileWriteRequest {
            path: path.display().to_string(),
            content: "complete request only".into(),
            max_bytes: 100,
        };
        let bytes = support::mux_client::frame_bytes(MessageKind::FileWriteRequest, &request);
        let mut stream = mux.client.open_stream().await.unwrap();
        stream.write_all(&bytes[..bytes.len() - 1]).await.unwrap();
        mux.assert_alive().await;
        assert!(!path.exists(), "an incomplete request must not execute");
        if complete {
            stream.write_all(&bytes[bytes.len() - 1..]).await.unwrap();
            let response: FileWriteResponse =
                read_response_json(&mut stream, MessageKind::FileWriteRequest)
                    .await
                    .unwrap();
            assert!(response.created);
            assert_eq!(std::fs::read_to_string(path).unwrap(), request.content);
        } else {
            stream.shutdown().await.unwrap();
            assert!(
                read_response_json::<FileWriteResponse>(&mut stream, MessageKind::FileWriteRequest)
                    .await
                    .is_err()
            );
            assert!(!path.exists());
        }
    }
    mux.assert_alive().await;
}

#[tokio::test]
async fn complete_rpc_request_with_fin_still_executes_and_returns_its_response() {
    use remote_exec_proto::rpc::{FileWriteRequest, FileWriteResponse};
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-half-close").await;
    let path = fixture.workdir.join("half-closed-write.txt");
    let request = FileWriteRequest {
        path: path.display().to_string(),
        content: "a complete request survives request-side FIN".into(),
        max_bytes: 100,
    };
    let mut stream = mux
        .write_request(MessageKind::FileWriteRequest, &request)
        .await;
    stream.shutdown().await.unwrap();
    let response: FileWriteResponse = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        read_response_json(&mut stream, MessageKind::FileWriteRequest),
    )
    .await
    .expect("half-closing the request must not prevent a response")
    .unwrap();
    assert!(response.created);
    assert_eq!(std::fs::read_to_string(path).unwrap(), request.content);
    mux.assert_alive().await;
}
