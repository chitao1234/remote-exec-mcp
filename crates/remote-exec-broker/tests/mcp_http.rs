#[path = "support/mod.rs"]
mod support;

use remote_exec_broker::{
    Connection, RemoteExecClient,
    admin::{AdminCommand, AdminResponse},
};
use remote_exec_proto::public::{ExecCommandInput, ListTargetsInput};
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn broker_serves_tools_over_streamable_http() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let client = RemoteExecClient::connect(Connection::StreamableHttp {
        url: fixture.url.clone(),
    })
    .await
    .unwrap();

    let targets = client
        .call_tool("list_targets", &ListTargetsInput::default())
        .await
        .unwrap();
    assert!(!targets.is_error);
    assert_eq!(
        targets.structured_content["targets"][0]["name"],
        DEFAULT_TEST_TARGET
    );

    let started = client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: DEFAULT_TEST_TARGET.to_string(),
                cmd: "printf ready".to_string(),
                workdir: None,
                shell: None,
                tty: true,
                yield_time_ms: Some(10),
                max_output_tokens: Some(200),
                login: None,
            },
        )
        .await
        .unwrap();
    assert!(!started.is_error);
    assert!(
        started
            .text_output()
            .contains("Process running with session ID")
    );
    assert_eq!(started.structured_content["output"], "ready");
    fixture.shutdown().await;
}

#[tokio::test]
async fn stateless_http_serves_tools_with_sse_intervals_disabled() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon_and_mcp_config(
        "stateful = false\nsse_keep_alive_ms = 0\nsse_retry_ms = 0\n",
    )
    .await;
    // Independent clients must both work without a stateful MCP session.
    for _ in 0..2 {
        let client = RemoteExecClient::connect(Connection::StreamableHttp {
            url: fixture.url.clone(),
        })
        .await
        .unwrap();
        let targets = client
            .call_tool("list_targets", &ListTargetsInput::default())
            .await
            .unwrap();
        assert!(!targets.is_error, "{}", targets.text_output());
        assert_eq!(
            targets.structured_content["targets"][0]["name"],
            DEFAULT_TEST_TARGET
        );
    }
    fixture.shutdown().await;
}

#[tokio::test]
async fn broker_http_admin_requires_bearer_password() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon_and_mcp_config(
        "stateful = false\n[admin]\npassword = \"admin-secret\"\n",
    )
    .await;
    let connection = Connection::StreamableHttp {
        url: fixture.url.clone(),
    };

    let denied = RemoteExecClient::admin(
        connection.clone(),
        Some("wrong-secret"),
        AdminCommand::Status,
    )
    .await;
    assert!(denied.is_err(), "incorrect admin password was accepted");

    let response = RemoteExecClient::admin(connection, Some("admin-secret"), AdminCommand::Status)
        .await
        .unwrap();
    let AdminResponse::Status(status) = response else {
        panic!("expected admin status response");
    };
    assert_eq!(status.configured_targets, 2);
    assert_eq!(status.connected_targets, 2);

    let connection = Connection::StreamableHttp {
        url: fixture.url.clone(),
    };
    let mut client = RemoteExecClient::connect(connection.clone()).await.unwrap();
    let started = client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: DEFAULT_TEST_TARGET.to_string(),
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: true,
                yield_time_ms: Some(10),
                max_output_tokens: Some(200),
                login: None,
            },
        )
        .await
        .unwrap();
    assert!(!started.is_error, "{}", started.text_output());
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("exec session id")
        .to_string();

    let sessions = RemoteExecClient::admin(
        connection.clone(),
        Some("admin-secret"),
        AdminCommand::SessionsList { target: None },
    )
    .await
    .unwrap();
    let AdminResponse::Sessions(sessions) = sessions else {
        panic!("expected session list response");
    };
    assert_eq!(sessions.len(), 1);
    assert_eq!(sessions[0].session_id, session_id);

    let stopped = RemoteExecClient::admin(
        connection,
        Some("admin-secret"),
        AdminCommand::SessionsStop { session_id },
    )
    .await
    .unwrap();
    let AdminResponse::Stop(stopped) = stopped else {
        panic!("expected stop response");
    };
    assert!(matches!(
        stopped.status,
        remote_exec_broker::admin::AdminStopStatus::Accepted
    ));

    client.close().await.unwrap();
    fixture.shutdown().await;
}

#[tokio::test]
async fn broker_http_admin_without_password_is_open_only_when_enabled() {
    let open = support::spawners::spawn_streamable_http_broker_with_stub_daemon_and_mcp_config(
        "stateful = false\n[admin]\n",
    )
    .await;
    let response = RemoteExecClient::admin(
        Connection::StreamableHttp {
            url: open.url.clone(),
        },
        None,
        AdminCommand::Status,
    )
    .await
    .unwrap();
    assert!(matches!(response, AdminResponse::Status(_)));
    open.shutdown().await;

    let disabled = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let response = RemoteExecClient::admin(
        Connection::StreamableHttp {
            url: disabled.url.clone(),
        },
        None,
        AdminCommand::Status,
    )
    .await;
    assert!(response.is_err(), "admin requests worked without [admin]");
    disabled.shutdown().await;
}
