#[path = "support/mod.rs"]
mod support;

use remote_exec_broker::{
    Connection, RemoteExecClient, StreamExec,
    admin::{AdminCommand, AdminResponse},
};
use remote_exec_proto::{
    public::{ExecCommandInput, ListTargetsInput},
    wire_contract::ExecStartRequest,
};
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use rmcp::{
    ClientHandler, RoleClient,
    model::{
        ClientConfig, ClientRequest, CustomNotification, CustomRequest, CustomResult,
        ProtocolVersion, ServerResult,
    },
    service::{
        ClientLifecycleMode, ClientServiceExt, NotificationContext, Peer, PeerRequestOptions,
    },
    transport::{
        StreamableHttpClientTransport, streamable_http_client::StreamableHttpClientTransportConfig,
    },
};
use serde_json::{Value, json};
use tokio::sync::{mpsc, oneshot};

struct StreamNotification {
    delivery_id: u64,
    event: Value,
    consumed: oneshot::Sender<()>,
}

#[derive(Clone)]
struct StreamingTestClient {
    notifications: mpsc::Sender<StreamNotification>,
}

struct LegacyTestClient;

impl ClientHandler for LegacyTestClient {
    fn get_info(&self) -> ClientConfig {
        let mut info = ClientConfig::default();
        info.protocol_version = ProtocolVersion::V_2025_11_25;
        info
    }
}

impl ClientHandler for StreamingTestClient {
    async fn on_custom_notification(
        &self,
        notification: CustomNotification,
        _context: NotificationContext<RoleClient>,
    ) {
        if notification.method != "remote-exec/exec/event" {
            return;
        }
        let Some(params) = notification.params else {
            return;
        };
        let Some(delivery_id) = params["delivery_id"].as_u64() else {
            return;
        };
        let (consumed, wait) = oneshot::channel();
        if self
            .notifications
            .send(StreamNotification {
                delivery_id,
                event: params["event"].clone(),
                consumed,
            })
            .await
            .is_ok()
        {
            let _ = wait.await;
        }
    }

    fn get_info(&self) -> ClientConfig {
        ClientConfig::default()
    }
}

async fn receive_stream_notification(
    notifications: &mut mpsc::Receiver<StreamNotification>,
) -> StreamNotification {
    tokio::time::timeout(std::time::Duration::from_secs(5), notifications.recv())
        .await
        .expect("timed out waiting for exec stream notification")
        .expect("exec stream notification channel closed")
}

async fn acknowledge_stream_notification(
    peer: &Peer<RoleClient>,
    notification: StreamNotification,
    session_id: &str,
    attachment_token: &str,
) {
    let response = peer
        .send_request(ClientRequest::CustomRequest(CustomRequest::new(
            "remote-exec/exec/ack",
            Some(json!({
                "session_id": session_id,
                "attachment_token": attachment_token,
                "delivery_id": notification.delivery_id,
            })),
        )))
        .await
        .expect("sending exec output acknowledgement");
    assert!(matches!(
        response,
        ServerResult::CustomResult(CustomResult(value)) if value["acknowledged"] == true
    ));
    let _ = notification.consumed.send(());
}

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
async fn cli_exec_stream_uses_stateless_notifications_and_explicit_acknowledgements() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let (notification_tx, mut notifications) = mpsc::channel(1);
    let handler = StreamingTestClient {
        notifications: notification_tx,
    };
    let transport = StreamableHttpClientTransport::with_client(
        reqwest::Client::new(),
        StreamableHttpClientTransportConfig::with_uri(fixture.url.clone()),
    );
    let mut service = handler
        .serve_with_lifecycle(
            transport,
            ClientLifecycleMode::Auto {
                preferred_versions: vec![ProtocolVersion::V_2026_07_28],
                legacy_version: Some(ProtocolVersion::LATEST_WITH_INITIALIZE),
            },
        )
        .await
        .unwrap();
    let peer = service.peer();
    assert_eq!(
        peer.peer_info().unwrap().protocol_version,
        ProtocolVersion::V_2026_07_28
    );
    let request = ClientRequest::CustomRequest(CustomRequest::new(
        "remote-exec/exec/stream",
        Some(
            serde_json::to_value(StreamExec::Start {
                target: DEFAULT_TEST_TARGET.to_string(),
                request: ExecStartRequest {
                    cmd: "printf ready".to_string(),
                    workdir: None,
                    shell: None,
                    tty: true,
                    login: None,
                },
            })
            .unwrap(),
        ),
    ));
    let mut handle = peer
        .send_cancellable_request(request, PeerRequestOptions::no_options())
        .await
        .unwrap();

    let ready = tokio::select! {
        notification = receive_stream_notification(&mut notifications) => notification,
        response = &mut handle.rx => panic!("exec stream returned before its ready notification: {response:?}"),
    };
    assert_eq!(ready.event["event"], "ready");
    let session_id = ready.event["session_id"].as_str().unwrap().to_owned();
    let attachment_token = ready.event["attachment_token"].as_str().unwrap().to_owned();
    assert!(!attachment_token.is_empty());
    acknowledge_stream_notification(peer, ready, &session_id, &attachment_token).await;

    let output = receive_stream_notification(&mut notifications).await;
    assert_eq!(output.event["event"], "output");
    assert_eq!(output.event["text"], "ready");
    acknowledge_stream_notification(peer, output, &session_id, &attachment_token).await;
    fixture.finish_stub_exec();

    let output = receive_stream_notification(&mut notifications).await;
    assert_eq!(output.event["event"], "output");
    assert_eq!(output.event["text"], "poll output");
    acknowledge_stream_notification(peer, output, &session_id, &attachment_token).await;

    let finished = receive_stream_notification(&mut notifications).await;
    assert_eq!(finished.event["event"], "finished");
    assert_eq!(finished.event["exit_code"], 0);
    acknowledge_stream_notification(peer, finished, &session_id, &attachment_token).await;

    let response = handle.rx.await.unwrap().unwrap();
    assert!(matches!(
        response,
        ServerResult::CustomResult(CustomResult(value)) if value["stream_finished"] == true
    ));
    service.close().await.unwrap();
    fixture.shutdown().await;
}

#[tokio::test]
async fn separate_exec_sessions_stream_concurrently_on_one_stateless_mcp_client() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let (notification_tx, mut notifications) = mpsc::channel(1);
    let handler = StreamingTestClient {
        notifications: notification_tx,
    };
    let transport = StreamableHttpClientTransport::with_client(
        reqwest::Client::new(),
        StreamableHttpClientTransportConfig::with_uri(fixture.url.clone()),
    );
    let mut service = handler
        .serve_with_lifecycle(
            transport,
            ClientLifecycleMode::Auto {
                preferred_versions: vec![ProtocolVersion::V_2026_07_28],
                legacy_version: Some(ProtocolVersion::LATEST_WITH_INITIALIZE),
            },
        )
        .await
        .unwrap();
    let peer = service.peer();
    let start_request = |cmd: &str| {
        ClientRequest::CustomRequest(CustomRequest::new(
            "remote-exec/exec/stream",
            Some(
                serde_json::to_value(StreamExec::Start {
                    target: DEFAULT_TEST_TARGET.to_string(),
                    request: ExecStartRequest {
                        cmd: cmd.to_string(),
                        workdir: None,
                        shell: None,
                        tty: true,
                        login: None,
                    },
                })
                .unwrap(),
            ),
        ))
    };
    let first = peer
        .send_cancellable_request(
            start_request("printf first"),
            PeerRequestOptions::no_options(),
        )
        .await
        .unwrap();
    let second = peer
        .send_cancellable_request(
            start_request("printf second"),
            PeerRequestOptions::no_options(),
        )
        .await
        .unwrap();

    let first_ready = receive_stream_notification(&mut notifications).await;
    let first_session = first_ready.event["session_id"].as_str().unwrap().to_owned();
    let first_token = first_ready.event["attachment_token"]
        .as_str()
        .unwrap()
        .to_owned();
    assert_eq!(first_ready.event["event"], "ready");
    acknowledge_stream_notification(peer, first_ready, &first_session, &first_token).await;

    let second_ready = receive_stream_notification(&mut notifications).await;
    let second_session = second_ready.event["session_id"]
        .as_str()
        .unwrap()
        .to_owned();
    let second_token = second_ready.event["attachment_token"]
        .as_str()
        .unwrap()
        .to_owned();
    assert_eq!(second_ready.event["event"], "ready");
    assert_ne!(first_session, second_session);
    acknowledge_stream_notification(peer, second_ready, &second_session, &second_token).await;

    first
        .cancel(Some("test complete".to_string()))
        .await
        .unwrap();
    second
        .cancel(Some("test complete".to_string()))
        .await
        .unwrap();
    service.close().await.unwrap();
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
async fn broker_keeps_legacy_mcp_session_support_enabled_by_default() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let transport = StreamableHttpClientTransport::with_client(
        reqwest::Client::new(),
        StreamableHttpClientTransportConfig::with_uri(fixture.url.clone()),
    );
    let mut service = LegacyTestClient
        .serve_with_lifecycle(transport, ClientLifecycleMode::Initialize)
        .await
        .unwrap();
    let tools = service
        .list_tools(None)
        .await
        .expect("legacy MCP session should list tools");
    assert!(!tools.tools.is_empty());
    service.close().await.unwrap();
    fixture.shutdown().await;
}

#[tokio::test]
async fn broker_http_admin_requires_bearer_password() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon_and_mcp_config(
        "stateful = false\n[admin]\npassword = \"admin-secret\"\n",
    )
    .await;
    let public_status = RemoteExecClient::admin(&fixture.url, None, AdminCommand::Status).await;
    assert!(matches!(public_status, Ok(AdminResponse::Status(_))));
    let denied = RemoteExecClient::admin(
        &fixture.url,
        Some("wrong-secret"),
        AdminCommand::TargetsReconnect {
            target: "builder-a".into(),
        },
    )
    .await;
    assert!(denied.is_err(), "incorrect L3 admin password was accepted");

    let status = tokio::time::timeout(std::time::Duration::from_secs(5), async {
        loop {
            let response =
                RemoteExecClient::admin(&fixture.url, Some("admin-secret"), AdminCommand::Status)
                    .await?;
            let AdminResponse::Status(status) = response else {
                panic!("expected admin status response");
            };
            if status.connected_targets == 2 {
                return Ok::<_, anyhow::Error>(status);
            }
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
        }
    })
    .await
    .expect("broker targets did not finish connecting")
    .unwrap();
    assert_eq!(status.configured_targets, 2);

    let targets = RemoteExecClient::admin(
        &fixture.url,
        Some("admin-secret"),
        AdminCommand::TargetsList,
    )
    .await
    .unwrap();
    let AdminResponse::Targets(targets) = targets else {
        panic!("expected target list response");
    };
    assert_eq!(targets.len(), 2);
    assert!(targets.iter().all(|target| target.connected));

    let forwards = RemoteExecClient::admin(
        &fixture.url,
        Some("admin-secret"),
        AdminCommand::ForwardsList,
    )
    .await
    .unwrap();
    assert!(matches!(forwards, AdminResponse::Forwards(forwards) if forwards.is_empty()));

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
        &fixture.url,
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
        &fixture.url,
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
    let response = RemoteExecClient::admin(&open.url, None, AdminCommand::Status)
        .await
        .unwrap();
    assert!(matches!(response, AdminResponse::Status(_)));
    open.shutdown().await;

    let disabled = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let response = RemoteExecClient::admin(
        &disabled.url,
        None,
        AdminCommand::TargetsReconnect {
            target: "builder-a".into(),
        },
    )
    .await;
    assert!(response.is_err(), "admin requests worked without [admin]");
    disabled.shutdown().await;
}
