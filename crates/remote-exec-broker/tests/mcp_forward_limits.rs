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
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "unsupported");
        assert_eq!(
            result.structured_content["error"]["code"],
            "forward_unsupported"
        );
        let listed = fixture
            .call_tool("forward_ports", serde_json::json!({ "action": "list" }))
            .await;
        assert!(
            listed.structured_content["forwards"]
                .as_array()
                .unwrap()
                .is_empty(),
            "capability rejection never starts a forward or creates history"
        );
        fixture.shutdown().await;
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
    fixture.shutdown().await;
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
    assert!(
        !first.is_error,
        "first open failed: {}",
        first.text_output()
    );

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
    fixture.shutdown().await;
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
    assert!(
        !first.is_error,
        "first open failed: {}",
        first.text_output()
    );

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
    fixture.shutdown().await;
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
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_open_reclaims_late_registration_without_restart() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub_config(
        "[port_forward_limits]\nmax_open_forwards_total = 1\n",
    )
    .await;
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
        Duration::from_secs(2),
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .raw_call_tool("forward_ports", serde_json::json!({"action":"list"}))
                .await;
            listed.structured_content["forwards"]
                .as_array()
                .unwrap()
                .iter()
                .all(|entry| entry["phase"] == "closed" || entry["phase"] == "failed")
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
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_close_keeps_cleanup_owned_and_closing_visible() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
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
    let release_at = tokio::time::Instant::now() + Duration::from_millis(2500);
    fixture
        .cancel_tool_call_and_wait(pending, "stop waiting for close")
        .await;
    let listed = fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"list", "forward_ids":[id]}),
        )
        .await;
    assert_eq!(listed.structured_content["forwards"][0]["phase"], "closing");
    let released = poll_until_ready(
        Duration::from_secs(1),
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
    tokio::time::sleep_until(release_at).await;
    let still_closing = fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"list", "forward_ids":[id]}),
        )
        .await;
    assert_eq!(
        still_closing.structured_content["forwards"][0]["phase"],
        "closing"
    );
    assert_eq!(
        stub.registration_count().await,
        1,
        "a slow removal must remain owned beyond the old one- and two-second deadlines"
    );
    barrier.release();
    tokio::time::timeout(Duration::from_secs(2), stub.wait_removed(&id))
        .await
        .unwrap();
    let finished = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .raw_call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            listed.structured_content["forwards"][0]["phase"] == "closed"
        },
        || false,
    )
    .await;
    assert_eq!(finished, ReadinessWaitOutcome::Ready);
    fixture.shutdown().await;
}

#[tokio::test]
async fn close_waits_for_a_slow_remote_removal_and_returns_its_success() {
    use std::time::Duration;
    use support::test_helpers::DEFAULT_TEST_TARGET;

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
    let stub = fixture.forward_stub();
    let opened = fixture.call_tool("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":"127.0.0.1:9", "protocol":"tcp"}],
    })).await;
    let id = opened.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap();
    let barrier = stub.pause_next_remove().await;
    let mut close = Box::pin(fixture.raw_call_tool(
        "forward_ports",
        serde_json::json!({"action":"close", "forward_ids":[id]}),
    ));
    tokio::select! {
        entered = tokio::time::timeout(Duration::from_secs(2), barrier.entered()) => entered.expect("remote removal must begin"),
        result = &mut close => panic!("close returned before remote removal began: {}", result.text_output()),
    }
    // The explicit barrier establishes that the request reached the daemon;
    // hold its acknowledgement beyond both former timeout values.
    tokio::select! {
        _ = tokio::time::sleep(Duration::from_millis(2500)) => {},
        result = &mut close => panic!("close abandoned a slow removal: {}", result.text_output()),
    }
    assert_eq!(stub.registration_count().await, 1);
    barrier.release();
    let closed = tokio::time::timeout(Duration::from_secs(3), &mut close)
        .await
        .expect("close must return once remote removal is acknowledged");
    assert!(!closed.is_error, "{}", closed.text_output());
    assert_eq!(closed.structured_content["forwards"][0]["phase"], "closed");
    assert!(closed.structured_content["forwards"][0]["cleanup"].is_null());
    assert_eq!(stub.registration_count().await, 0);
    drop(close);
    fixture.shutdown().await;
}

#[tokio::test]
async fn slow_batch_member_keeps_earlier_tcp_forward_running_before_publication() {
    use std::time::Duration;
    use support::test_helpers::DEFAULT_TEST_TARGET;

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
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
    // The first owner serves real data while another item is still preparing.
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    let mut stream = tokio::net::TcpStream::connect(first_endpoint)
        .await
        .unwrap();
    stream.write_all(b"before publication").await.unwrap();
    let mut bytes = [0u8; 18];
    tokio::time::timeout(Duration::from_secs(2), stream.read_exact(&mut bytes))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&bytes, b"before publication");
    assert!(tokio::net::TcpListener::bind(first_endpoint).await.is_err());
    let pending_list = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    let pending_entries = pending_list.structured_content["forwards"]
        .as_array()
        .unwrap();
    assert_eq!(pending_entries.len(), 2);
    assert!(
        pending_entries
            .iter()
            .any(|entry| entry["phase"] == "ready")
    );
    assert!(
        pending_entries
            .iter()
            .any(|entry| entry["phase"] == "opening")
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
    assert!(!result.is_error, "{}", result.text_output());
    let entries = result.structured_content["forwards"].as_array().unwrap();
    assert_eq!(entries.len(), 2);
    assert!(entries.iter().all(|entry| entry["phase"] == "ready"));
    assert_eq!(
        stub.register_call_count(),
        2,
        "initial setup must not re-register prepared roles"
    );
    assert!(entries.iter().all(|entry| {
        [
            "status",
            "listen_state",
            "connect_state",
            "limits",
            "last_error",
            "reconnect_attempts",
            "last_reconnect_at",
        ]
        .iter()
        .all(|field| entry.get(*field).is_none())
    }));
    assert!(tokio::net::TcpListener::bind(first_endpoint).await.is_err());
    fixture.call_tool("forward_ports", serde_json::json!({
        "action":"close", "forward_ids":entries.iter().map(|entry| entry["forward_id"].clone()).collect::<Vec<_>>(),
    })).await;
    tokio::net::TcpListener::bind(first_endpoint).await.unwrap();
    fixture.shutdown().await;
}

#[tokio::test]
async fn udp_datagram_is_forwarded_before_a_slow_batch_is_published() {
    use std::time::Duration;
    use support::test_helpers::DEFAULT_TEST_TARGET;

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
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
        .send_to(b"before-publication", first_endpoint)
        .await
        .unwrap();
    let mut bytes = [0u8; 32];
    let (received, _) = tokio::time::timeout(Duration::from_secs(2), caller.recv_from(&mut bytes))
        .await
        .expect("initial UDP datagram must run before batch publication")
        .unwrap();
    assert_eq!(&bytes[..received], b"before-publication");
    barrier.release();
    let response = tokio::time::timeout(Duration::from_secs(2), pending.await_response())
        .await
        .unwrap()
        .unwrap();
    let rmcp::model::ServerResult::CallToolResult(response) = response else {
        panic!("expected tool result");
    };
    let response = support::fixture::ToolResult::from_call_tool_result(response);
    assert!(!response.is_error, "{}", response.text_output());
    fixture.call_tool("forward_ports", serde_json::json!({
        "action":"close", "forward_ids":response.structured_content["forwards"].as_array().unwrap()
            .iter().map(|entry| entry["forward_id"].clone()).collect::<Vec<_>>(),
    })).await;
    fixture.shutdown().await;
}

#[tokio::test]
async fn later_batch_bind_failure_closes_an_earlier_running_forward() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
    let stub = fixture.forward_stub();
    let barrier = stub.pause_register_after(1).await;
    let endpoint_reservation = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let first_endpoint = endpoint_reservation.local_addr().unwrap();
    drop(endpoint_reservation);
    let busy_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let busy_endpoint = busy_listener.local_addr().unwrap();
    let pending = fixture.cancellable_tool_call("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[
            {"listen_endpoint":first_endpoint.to_string(),"connect_endpoint":"127.0.0.1:9","protocol":"tcp"},
            {"listen_endpoint":busy_endpoint.to_string(),"connect_endpoint":"127.0.0.1:9","protocol":"tcp"},
        ],
    })).await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    let mut stream = tokio::net::TcpStream::connect(first_endpoint)
        .await
        .unwrap();
    stream.write_all(b"live").await.unwrap();
    let mut bytes = [0u8; 4];
    tokio::time::timeout(Duration::from_secs(2), stream.read_exact(&mut bytes))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&bytes, b"live");
    barrier.release();
    let response = tokio::time::timeout(Duration::from_secs(3), pending.await_response())
        .await
        .unwrap()
        .unwrap();
    let rmcp::model::ServerResult::CallToolResult(response) = response else {
        panic!("expected tool result");
    };
    let response = support::fixture::ToolResult::from_call_tool_result(response);
    assert!(response.is_error, "later bind must fail");
    let released = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async {
            tokio::net::TcpListener::bind(first_endpoint).await.is_ok()
                && stub.registration_count().await == 0
        },
        || false,
    )
    .await;
    assert_eq!(released, ReadinessWaitOutcome::Ready);
    let closed = tokio::time::timeout(Duration::from_secs(2), stream.read(&mut bytes))
        .await
        .unwrap();
    support::assert_stream_closed(closed, "already-running batch TCP child");
    let listed = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    let entries = listed.structured_content["forwards"].as_array().unwrap();
    assert_eq!(entries.len(), 2);
    assert!(
        entries
            .iter()
            .all(|entry| entry["phase"] == "closed" || entry["phase"] == "failed")
    );
    assert!(
        entries
            .iter()
            .any(|entry| entry["phase"] == "failed" && entry["error"]["code"] == "port_in_use")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn udp_missing_data_lane_times_out_while_ping_is_healthy_and_next_open_recovers() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_forward_setup_timeout(150).await;
    let stub = fixture.forward_stub();
    stub.suppress_udp_lane(true);
    let barrier = stub.pause_next_register().await;
    let input = serde_json::json!({
        "action":"open", "listen_side":DEFAULT_TEST_TARGET, "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":"127.0.0.1:9", "protocol":"udp"}],
    });
    let pending = fixture
        .cancellable_tool_call("forward_ports", input.clone())
        .await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    barrier.release();
    stub.ping()
        .await
        .expect("transport ping must stay healthy despite missing UDP lane");
    let response = tokio::time::timeout(Duration::from_secs(2), pending.await_response())
        .await
        .expect("UDP preparation must have a finite bound")
        .unwrap();
    let rmcp::model::ServerResult::CallToolResult(response) = response else {
        panic!("expected tool result");
    };
    let response = support::fixture::ToolResult::from_call_tool_result(response);
    assert!(response.is_error);
    assert_eq!(
        response.structured_content["error"]["code"],
        "request_timeout"
    );
    let listed = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    assert_eq!(listed.structured_content["forwards"][0]["phase"], "failed");
    assert_eq!(stub.registration_count().await, 0);
    stub.ping()
        .await
        .expect("a business lane failure must not kill the transport");
    stub.suppress_udp_lane(false);
    let recovered = fixture.call_tool("forward_ports", input).await;
    assert_eq!(
        recovered.structured_content["forwards"][0]["phase"],
        "ready"
    );
    let id = recovered.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap();
    stub.suppress_udp_lane(true);
    stub.end_udp_lanes().await;
    let timed_out = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            listed.structured_content["forwards"][0]["phase"] == "reconnecting"
                && listed.structured_content["forwards"][0]["error"]["code"] == "request_timeout"
        },
        || false,
    )
    .await;
    assert_eq!(
        timed_out,
        ReadinessWaitOutcome::Ready,
        "a failed recovery lane cannot remain Ready on healthy links"
    );
    stub.ping().await.unwrap();
    stub.suppress_udp_lane(false);
    let ready = poll_until_ready(
        Duration::from_millis(1500),
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            listed.structured_content["forwards"][0]["phase"] == "ready"
        },
        || false,
    )
    .await;
    assert_eq!(
        ready,
        ReadinessWaitOutcome::Ready,
        "the same forward must recover without restarting the broker or target"
    );
    fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[id]}),
        )
        .await;
    fixture.shutdown().await;
}

#[tokio::test]
async fn cancelled_register_releases_setup_without_waiting_for_its_ack() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub().await;
    let stub = fixture.forward_stub();
    let barrier = stub.pause_next_register().await;
    let pending = fixture.cancellable_tool_call("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":"127.0.0.1:9", "protocol":"tcp"}],
    })).await;
    tokio::time::timeout(Duration::from_secs(2), barrier.entered())
        .await
        .unwrap();
    let id = barrier.forward_id().await;
    pending
        .cancel(Some(
            "stop setup without waiting for registration ack".into(),
        ))
        .await
        .unwrap();
    // Keep the register barrier closed. Its RPC stream must reset, and the
    // original owner must run removal without depending on a late ACK.
    tokio::time::timeout(Duration::from_secs(1), stub.wait_removed(&id))
        .await
        .expect("cancelled register still blocked cleanup");
    let finished = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async {
            let result = fixture
                .call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            result.structured_content["forwards"][0]["phase"] == "closed"
        },
        || false,
    )
    .await;
    assert_eq!(finished, ReadinessWaitOutcome::Ready);
    assert_eq!(stub.registration_count().await, 0);
    fixture.shutdown().await;
}

#[tokio::test]
async fn failed_batch_releases_unstarted_tail_without_ghost_results_or_close_delay() {
    use std::time::Duration;

    let fixture = support::spawners::spawn_broker_local_only_with_port_forward_limit(2).await;
    let busy = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let response = tokio::time::timeout(Duration::from_secs(1), fixture.raw_call_tool("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":"local",
        "forwards":[
            {"listen_endpoint":busy.local_addr().unwrap().to_string(),"connect_endpoint":"127.0.0.1:9","protocol":"tcp"},
            {"listen_endpoint":"127.0.0.1:0","connect_endpoint":"127.0.0.1:9","protocol":"tcp"}
        ]
    }))).await.expect("unstarted tail must not wait for an actor that does not exist");
    assert!(response.is_error);
    assert_eq!(response.structured_content["error"]["code"], "port_in_use");
    let listed = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    let entries = listed.structured_content["forwards"].as_array().unwrap();
    assert_eq!(
        entries.len(),
        1,
        "unstarted tail must leave no Closed record"
    );
    assert_eq!(entries[0]["phase"], "failed");
    let echo = support::spawn_tcp_echo().await;
    fixture
        .call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    fixture.shutdown().await;
}

#[tokio::test]
async fn new_open_preserves_published_and_unread_terminal_history_outside_live_quota() {
    let fixture = support::spawners::spawn_broker_local_only_with_port_forward_limit(1).await;
    let echo = support::spawn_tcp_echo().await;
    let first = fixture
        .call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    let closed_id = first.structured_content["forwards"][0]["forward_id"].clone();
    fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[closed_id]}),
        )
        .await;
    // An open error does not publish the failed forward's terminal snapshot.
    let busy = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let failed = fixture.raw_call_tool("forward_ports", serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":"local",
        "forwards":[{"listen_endpoint":busy.local_addr().unwrap().to_string(),"connect_endpoint":echo.to_string(),"protocol":"tcp"}]
    })).await;
    assert!(failed.is_error);
    fixture
        .call_tool(
            "forward_ports",
            serde_json::to_value(local_forward(echo)).unwrap(),
        )
        .await;
    let listed = fixture
        .call_tool("forward_ports", serde_json::json!({"action":"list"}))
        .await;
    let entries = listed.structured_content["forwards"].as_array().unwrap();
    assert_eq!(entries.len(), 3);
    assert!(
        entries
            .iter()
            .any(|entry| entry["forward_id"] == closed_id && entry["phase"] == "closed")
    );
    assert!(
        entries
            .iter()
            .any(|entry| entry["phase"] == "failed" && entry["error"]["code"] == "port_in_use")
    );
    assert_eq!(
        entries
            .iter()
            .filter(|entry| entry["phase"] == "ready")
            .count(),
        1
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn unconfirmed_close_releases_live_quota_and_preserves_the_terminal_result() {
    use std::time::Duration;
    use support::test_helpers::{DEFAULT_TEST_TARGET, ReadinessWaitOutcome, poll_until_ready};

    async fn open_while_rotating(
        fixture: &support::fixture::BrokerFixture,
        request: &serde_json::Value,
    ) -> support::fixture::ToolResult {
        let dispatch_deadline = tokio::time::Instant::now() + Duration::from_secs(3);
        loop {
            let result = fixture
                .raw_call_tool("forward_ports", request.clone())
                .await;
            if !result.is_error {
                return result;
            }
            let message = result.structured_content["error"]["message"]
                .as_str()
                .unwrap_or("");
            assert!(
                message.ends_with(" is reconnecting")
                    && tokio::time::Instant::now() < dispatch_deadline,
                "new open failed: {}",
                result.text_output()
            );
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    }

    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub_config(
        "connection_rotate_after_ms = 100\n[port_forward_limits]\nmax_open_forwards_total = 1\nmax_forward_records = 2\n",
    ).await;
    let stub = fixture.forward_stub();
    let barrier = stub.pause_removes().await;
    let request = serde_json::json!({
        "action":"open", "listen_side":"local", "connect_side":DEFAULT_TEST_TARGET,
        "forwards":[{"listen_endpoint":"127.0.0.1:0","connect_endpoint":"127.0.0.1:9","protocol":"tcp"}]
    });
    // The first dispatch can also race the deliberately short rotation period.
    let open = open_while_rotating(&fixture, &request).await;
    let id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap();
    let endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap();
    let original_connections = stub.connection_count();
    let pending = fixture
        .cancellable_tool_call(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[id]}),
        )
        .await;
    tokio::time::timeout(Duration::from_secs(1), barrier.entered())
        .await
        .unwrap();
    pending
        .cancel(Some("caller leaves; target still owns cleanup".into()))
        .await
        .unwrap();
    let finished = poll_until_ready(
        Duration::from_secs(35),
        Duration::from_millis(10),
        || async {
            let listed = fixture
                .call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"list", "forward_ids":[id]}),
                )
                .await;
            listed.structured_content["forwards"][0]["phase"] == "failed"
        },
        || false,
    )
    .await;
    assert_eq!(finished, ReadinessWaitOutcome::Ready);
    let terminal = fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"list", "forward_ids":[id]}),
        )
        .await;
    assert_eq!(
        terminal.structured_content["forwards"][0]["cleanup"]["unconfirmed"][0]["error"]["code"],
        "forward_cleanup_unconfirmed"
    );
    let listener = tokio::net::TcpListener::bind(endpoint)
        .await
        .expect("local listener must actually have stopped");
    assert_eq!(
        stub.registration_count().await,
        1,
        "remote cleanup remains genuinely unconfirmed"
    );
    let rotated = poll_until_ready(
        Duration::from_secs(4),
        Duration::from_millis(10),
        || async { stub.connection_count() > original_connections },
        || false,
    )
    .await;
    assert_eq!(
        rotated,
        ReadinessWaitOutcome::Ready,
        "unconfirmed remote cleanup must not block connection rotation"
    );
    let next = open_while_rotating(&fixture, &request).await;
    let next_id = next.structured_content["forwards"][0]["forward_id"].clone();
    // The daemon already received the request. Its eventual result cannot
    // change the broker's published close result.
    barrier.release();
    fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[next_id]}),
        )
        .await;
    let repeated = fixture
        .call_tool(
            "forward_ports",
            serde_json::json!({"action":"close", "forward_ids":[id]}),
        )
        .await;
    assert_eq!(
        repeated.structured_content["forwards"], terminal.structured_content["forwards"],
        "late acknowledgement cannot rewrite the terminal result"
    );
    let full = fixture.raw_call_tool("forward_ports", request).await;
    assert!(full.is_error);
    assert_eq!(
        full.structured_content["error"]["details"]["resource"], "forward_records",
        "retained history has a separate explicit capacity error"
    );
    drop(listener);
    fixture.shutdown().await;
}
