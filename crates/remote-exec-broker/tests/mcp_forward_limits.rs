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
