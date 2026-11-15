#[path = "support/mod.rs"]
mod support;

use remote_exec_proto::public::{ForwardPortProtocol, ForwardPortSpec, ForwardPortsInput};

fn local_forward(echo: std::net::SocketAddr) -> ForwardPortsInput {
    ForwardPortsInput::Open {
        listen_side: "local".to_string(),
        connect_side: "local".to_string(),
        forwards: vec![ForwardPortSpec {
            listen_endpoint: "127.0.0.1:0".to_string(),
            connect_endpoint: echo.to_string(),
            protocol: ForwardPortProtocol::Tcp,
        }],
    }
}

#[tokio::test]
async fn missing_forward_capability_is_unsupported_on_remote_and_relay_local() {
    for side in ["builder-a", "local"] {
        let fixture =
            support::spawners::spawn_broker_with_stub_daemon_and_extra_config(if side == "local" {
                "local = \"builder-a\""
            } else {
                ""
            })
            .await;
        let result = fixture.raw_call_tool("forward_ports", serde_json::json!({
            "action": "open", "listen_side": side, "connect_side": side,
            "forwards": [{ "listen_endpoint": "127.0.0.1:0", "connect_endpoint": "127.0.0.1:9", "protocol": "tcp" }],
        })).await;
        assert!(result.is_error, "{}", result.text_output);
        assert_eq!(result.structured_content["error"]["kind"], "unsupported");
        assert_eq!(
            result.structured_content["error"]["code"],
            "forward_unsupported"
        );
        let listed = fixture
            .call_tool("forward_ports", serde_json::json!({ "action": "list" }))
            .await;
        assert_eq!(listed.structured_content["forwards"], serde_json::json!([]));
    }
}

#[tokio::test]
async fn unconfigured_local_still_forwards_ports() {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let echo = support::spawn_tcp_echo().await;
    let opened = fixture
        .call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    let forward = &opened.structured_content["forwards"][0];
    let mut stream = tokio::net::TcpStream::connect(forward["listen_endpoint"].as_str().unwrap())
        .await
        .unwrap();
    stream.write_all(b"local").await.unwrap();
    let mut received = [0; 5];
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        stream.read_exact(&mut received),
    )
    .await
    .unwrap()
    .unwrap();
    assert_eq!(&received, b"local");
    fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({ "action": "close", "forward_ids": [forward["forward_id"]] }),
        )
        .await;
}

#[tokio::test]
async fn broker_open_limit_returns_resource_exhausted_details() {
    let fixture = support::spawners::spawn_broker_local_only_with_port_forward_limit(1).await;
    let echo = support::spawn_tcp_echo().await;

    let first = fixture
        .raw_call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    assert!(!first.is_error, "first open failed: {}", first.text_output);

    let second = fixture
        .raw_call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    assert!(second.is_error, "second open should exceed the limit");
    assert_eq!(
        second.structured_content["error"]["code"],
        "forward_limit_exceeded"
    );
    assert_eq!(
        second.structured_content["error"]["kind"],
        "resource_exhausted"
    );
    assert_eq!(
        second.structured_content["error"]["details"]["limit"],
        "broker"
    );
    assert_eq!(
        second.structured_content["error"]["details"]["resource"],
        "open_forwards"
    );
}

#[tokio::test]
async fn broker_side_pair_limit_returns_resource_exhausted_details() {
    let fixture = support::spawners::spawn_broker_local_only_with_port_forward_limits(
        "[port_forward_limits]\nmax_forwards_per_side_pair = 1\n",
    )
    .await;
    let echo = support::spawn_tcp_echo().await;

    let first = fixture
        .raw_call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    assert!(!first.is_error, "first open failed: {}", first.text_output);

    let second = fixture
        .raw_call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    assert!(
        second.is_error,
        "second open should exceed the side-pair limit"
    );
    assert_eq!(
        second.structured_content["error"]["code"],
        "forward_limit_exceeded"
    );
    assert_eq!(
        second.structured_content["error"]["details"]["resource"],
        "side_pair_forwards"
    );
}

#[tokio::test]
async fn invalid_forward_endpoint_returns_invalid_input() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let echo = support::spawn_tcp_echo().await;

    let response = fixture
        .raw_call_tool(
            "forward_ports",
            serde_json::to_value(ForwardPortsInput::Open {
                listen_side: "local".to_string(),
                connect_side: "local".to_string(),
                forwards: vec![ForwardPortSpec {
                    listen_endpoint: "localhost".to_string(),
                    connect_endpoint: echo.to_string(),
                    protocol: ForwardPortProtocol::Tcp,
                }],
            })
            .unwrap(),
        )
        .await;
    assert!(response.is_error, "invalid endpoint should fail");
    assert_eq!(
        response.structured_content["error"]["code"],
        "invalid_endpoint"
    );
    assert_eq!(
        response.structured_content["error"]["kind"],
        "invalid_input"
    );
}

#[tokio::test]
async fn mcp_cancelled_open_reclaims_late_registration_without_restart() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_local_and_stub_port_forward_version_and_port_forward_limits(
        remote_exec_proto::generated::contract::PROTOCOL_VERSION,
        "[port_forward_limits]\nmax_open_forwards_total = 1\n",
    ).await;
    let stub = fixture.forward_stub();
    let barrier = stub.pause_next_register().await;
    let echo = support::spawn_tcp_echo().await;
    let request = ForwardPortsInput::Open {
        listen_side: "local".to_string(),
        connect_side: DEFAULT_TEST_TARGET.to_string(),
        forwards: vec![ForwardPortSpec {
            listen_endpoint: "127.0.0.1:0".to_string(),
            connect_endpoint: echo.to_string(),
            protocol: ForwardPortProtocol::Tcp,
        }],
    };
    let pending = fixture
        .cancellable_tool_call("forward_ports", serde_json::to_value(&request).unwrap())
        .await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    let cancelled_id = barrier.forward_id().await;
    pending
        .cancel(Some("cancel pending forward setup".to_string()))
        .await
        .unwrap();
    // The daemon registration completes after its MCP waiter has gone.
    // Its original supervisor must receive the result and remove it.
    barrier.release();
    tokio::time::timeout(Duration::from_secs(2), stub.wait_removed(&cancelled_id))
        .await
        .unwrap();
    let reclaimed = poll_until_ready(
        200,
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .raw_call_tool("forward_ports", serde_json::json!({"action":"list"}))
                .await;
            listed.structured_content["forwards"]
                .as_array()
                .unwrap()
                .is_empty()
                && stub.registration_count().await == 0
        },
        || false,
    )
    .await;
    assert_eq!(reclaimed, ReadinessWaitOutcome::Ready);
    let next = fixture
        .call_tool("forward_ports", serde_json::to_value(request).unwrap())
        .await;
    let id = next.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap();
    fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[id]}),
        )
        .await;
}

#[tokio::test]
async fn mcp_cancelled_close_keeps_cleanup_owned_and_closing_visible() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_local_and_stub_port_forward_version(
        remote_exec_proto::generated::contract::PROTOCOL_VERSION,
    )
    .await;
    let stub = fixture.forward_stub();
    let echo = support::spawn_tcp_echo().await;
    let opened = fixture.call_tool("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":echo.to_string(), "protocol":"tcp"}],
    })).await;
    let entry = &opened.structured_content["forwards"][0];
    let id = entry["forward_id"].as_str().unwrap().to_string();
    let endpoint = entry["listen_endpoint"].as_str().unwrap();
    let barrier = stub.pause_next_remove().await;
    let pending = fixture
        .cancellable_tool_call(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[id]}),
        )
        .await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    pending
        .cancel(Some("stop waiting for close".to_string()))
        .await
        .unwrap();
    let listed = fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"list", "forward_ids":[id]}),
        )
        .await;
    assert_eq!(listed.structured_content["forwards"][0]["phase"], "closing");
    let released = poll_until_ready(
        100,
        Duration::from_millis(10),
        || async { tokio::net::TcpListener::bind(endpoint).await.is_ok() },
        || false,
    )
    .await;
    assert_eq!(
        released,
        ReadinessWaitOutcome::Ready,
        "reachable listener must close without waiting for the other side"
    );
    barrier.release();
    tokio::time::timeout(Duration::from_secs(2), stub.wait_removed(&id))
        .await
        .unwrap();
    let finished = poll_until_ready(
        100,
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .raw_call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            listed.structured_content["forwards"]
                .as_array()
                .unwrap()
                .is_empty()
        },
        || false,
    )
    .await;
    assert_eq!(finished, ReadinessWaitOutcome::Ready);
}

#[tokio::test]
async fn slow_batch_member_cannot_expire_an_earlier_prepared_forward() {
    use std::time::Duration;
    use support::test_helpers::DEFAULT_TEST_TARGET;

    let fixture = support::spawners::spawn_broker_with_local_and_stub_port_forward_version(
        remote_exec_proto::generated::contract::PROTOCOL_VERSION,
    )
    .await;
    let stub = fixture.forward_stub();
    let barrier = stub.pause_register_after(1).await;
    let echo = support::spawn_tcp_echo().await;
    let first_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let first_endpoint = first_listener.local_addr().unwrap();
    drop(first_listener);
    let pending = fixture.cancellable_tool_call("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[
            {"listen_endpoint":first_endpoint.to_string(), "connect_endpoint":echo.to_string(), "protocol":"tcp"},
            {"listen_endpoint":"127.0.0.1:0", "connect_endpoint":echo.to_string(), "protocol":"tcp"},
        ],
    })).await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    // Explicitly hold beyond the removed one-second startup guess. The real
    // first listener must remain owned while the second item is still pending.
    tokio::time::sleep(Duration::from_millis(1200)).await;
    assert!(tokio::net::TcpListener::bind(first_endpoint).await.is_err());
    let pending_list = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    assert!(
        pending_list.structured_content["forwards"]
            .as_array()
            .unwrap()
            .is_empty()
    );
    barrier.release();
    let result = tokio::time::timeout(Duration::from_secs(2), pending.await_response())
        .await
        .unwrap()
        .unwrap();
    let result = support::fixture::ToolResult::from_call_tool_result(match result {
        rmcp::model::ServerResult::CallToolResult(result) => result,
        _ => panic!("expected call_tool result"),
    });
    assert!(!result.is_error, "{}", result.text_output);
    let entries = result.structured_content["forwards"].as_array().unwrap();
    assert_eq!(entries.len(), 2);
    assert!(entries.iter().all(|entry| entry["phase"] == "ready"));
    assert!(tokio::net::TcpListener::bind(first_endpoint).await.is_err());
    fixture.call_tool("forward_ports", serde_json::json!({
        "action":"close", "forward_ids":entries.iter().map(|entry| entry["forward_id"].clone()).collect::<Vec<_>>(),
    })).await;
    tokio::net::TcpListener::bind(first_endpoint).await.unwrap();
}

#[tokio::test]
async fn udp_stream_and_datagram_survive_waiting_for_a_slow_batch_commit() {
    use std::time::Duration;
    use support::test_helpers::DEFAULT_TEST_TARGET;

    let fixture = support::spawners::spawn_broker_with_local_and_stub_port_forward_version(
        remote_exec_proto::generated::contract::PROTOCOL_VERSION,
    )
    .await;
    let barrier = fixture.forward_stub().pause_register_after(1).await;
    let first_socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let first_endpoint = first_socket.local_addr().unwrap();
    drop(first_socket);
    let pending = fixture.cancellable_tool_call("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[
            {"listen_endpoint":first_endpoint.to_string(), "connect_endpoint":"127.0.0.1:9", "protocol":"udp"},
            {"listen_endpoint":"127.0.0.1:0", "connect_endpoint":"127.0.0.1:9", "protocol":"udp"},
        ],
    })).await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    let caller = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    caller
        .send_to(b"before-commit", first_endpoint)
        .await
        .unwrap();
    // Hold the batch after the first UDP listener has opened its sole mux
    // stream. Neither that stream nor its queued datagram may be discarded.
    tokio::time::sleep(Duration::from_millis(1200)).await;
    barrier.release();
    let response = tokio::time::timeout(Duration::from_secs(2), pending.await_response())
        .await
        .unwrap()
        .unwrap();
    let rmcp::model::ServerResult::CallToolResult(response) = response else {
        panic!("expected tool result");
    };
    let response = support::fixture::ToolResult::from_call_tool_result(response);
    assert!(!response.is_error, "{}", response.text_output);
    let mut bytes = [0u8; 32];
    let (received, _) = tokio::time::timeout(Duration::from_secs(2), caller.recv_from(&mut bytes))
        .await
        .expect("initial UDP stream/datagram was lost before commit")
        .unwrap();
    assert_eq!(&bytes[..received], b"before-commit");
    fixture.call_tool("forward_ports", serde_json::json!({
        "action":"close", "forward_ids":response.structured_content["forwards"].as_array().unwrap()
            .iter().map(|entry| entry["forward_id"].clone()).collect::<Vec<_>>(),
    })).await;
}
