#[path = "support/mod.rs"]
mod support;

use std::time::Duration;

use futures_util::FutureExt;
use remote_exec_broker::ToolResponse;
use serde_json::json;
use support::broker_process::BrokerProcess;
use support::stub_daemon::{
    ExecStartBehavior, set_exec_start_behavior, spawn_named_plain_mux_stub_daemon,
};

const TIMEOUT: Duration = Duration::from_secs(10);

#[cfg(unix)]
const LOCAL_COMMAND: &str = "printf startup-local";
#[cfg(windows)]
const LOCAL_COMMAND: &str = "echo startup-local";

fn assert_tool_ok(result: &ToolResponse) {
    assert!(!result.is_error, "{}", result.text_output());
}

#[tokio::test]
async fn stdio_and_local_are_ready_while_a_remote_first_handshake_is_pending() {
    let (slow_addr, slow) = spawn_named_plain_mux_stub_daemon("slow").await;
    slow.block_handshake(true);
    set_exec_start_behavior(&slow, ExecStartBehavior::ZeroOutput).await;
    let (fast_addr, fast) = spawn_named_plain_mux_stub_daemon("fast").await;
    set_exec_start_behavior(&fast, ExecStartBehavior::ZeroOutput).await;
    let config = support::spawners::spawn_broker_config_local_with_targets(&[
        ("slow", slow_addr),
        ("fast", fast_addr),
    ])
    .await;
    let mut broker = tokio::time::timeout(
        TIMEOUT,
        BrokerProcess::spawn(
            &config.config_path,
            &config._tempdir.path().join("broker.log"),
        ),
    )
    .await
    .expect("MCP initialize must not wait for a target handshake");
    tokio::time::timeout(TIMEOUT, slow.wait_for_handshakes(1))
        .await
        .expect("slow target handshake started");

    let tools = tokio::time::timeout(TIMEOUT, broker.client.list_tools(None))
        .await
        .expect("tools/list must be available during connection startup")
        .unwrap();
    assert!(
        tools
            .tools
            .iter()
            .any(|tool| tool.name == "remote_exec_command")
    );
    let listed = broker.call_tool("list_targets", &json!({})).await.unwrap();
    assert_tool_ok(&listed);
    let targets = listed.structured_content["targets"].as_array().unwrap();
    let slow_target = targets
        .iter()
        .find(|target| target["name"] == "slow")
        .unwrap();
    assert_eq!(slow_target["healthy"], false);
    assert!(slow_target["daemon_info"].is_null());
    assert_eq!(slow.metadata_calls().await, 0, "listing must stay local");

    let local = broker
        .call_tool(
            "exec_command",
            &json!({"target":"local", "cmd":LOCAL_COMMAND, "login":false, "yield_time_ms":1000}),
        )
        .await
        .unwrap();
    assert_tool_ok(&local);
    assert!(
        local.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("startup-local")
    );
    let remote = broker
        .call_tool(
            "exec_command",
            &json!({"target":"fast", "cmd":"stub", "yield_time_ms":1000}),
        )
        .await
        .unwrap();
    assert_tool_ok(&remote);
    assert_eq!(remote.structured_content["exit_code"], 0);
    assert_eq!(slow.handshake_counts(), (1, 0));

    // Cancellation belongs to the waiting request. The shared connection
    // attempt must survive so a later request can use the same first link.
    let cancelled = support::fixture::cancellable_tool_call(
        &broker.client,
        "exec_command",
        json!({"target":"slow", "cmd":"cancelled", "yield_time_ms":1000}),
    )
    .await;
    support::fixture::cancel_tool_call_and_wait(
        &broker.client,
        cancelled,
        "cancel initial target readiness wait",
    )
    .await;
    assert_eq!(slow.handshake_counts(), (1, 0));
    assert_eq!(slow.exec_start_count().await, 0);

    {
        let arguments = json!({"target":"slow", "cmd":"stub", "yield_time_ms":1000});
        let waiting = broker.call_tool("exec_command", &arguments);
        tokio::pin!(waiting);
        assert!(waiting.as_mut().now_or_never().is_none());
        broker
            .client
            .send_request(rmcp::model::ClientRequest::PingRequest(
                rmcp::model::PingRequest::default(),
            ))
            .await
            .unwrap();
        assert!(waiting.as_mut().now_or_never().is_none());
        slow.block_handshake(false);
        let remote = waiting.await.unwrap();
        assert_tool_ok(&remote);
        assert_eq!(remote.structured_content["exit_code"], 0);
    }
    assert_eq!(slow.handshake_counts(), (1, 0));
    assert_eq!(slow.exec_start_count().await, 1);
    broker.close().await.unwrap();
}

fn cli_command(config: &support::spawners::BrokerConfigFixture) -> tokio::process::Command {
    let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"));
    command
        .arg("--broker-config")
        .arg(&config.config_path)
        .arg("--json")
        .kill_on_drop(true);
    command
}

fn assert_cli_success(output: std::process::Output) -> serde_json::Value {
    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let result: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
    assert_eq!(result["is_error"], false, "{result}");
    result
}

#[tokio::test]
async fn direct_cli_local_does_not_wait_for_an_unrelated_remote_handshake() {
    let (addr, slow) = spawn_named_plain_mux_stub_daemon("slow").await;
    slow.block_handshake(true);
    let config = support::spawners::spawn_broker_config_local_with_targets(&[("slow", addr)]).await;
    let output = tokio::time::timeout(
        TIMEOUT,
        cli_command(&config)
            .args([
                "exec-command",
                "local",
                LOCAL_COMMAND,
                "--no-login",
                "--yield-time-ms",
                "1000",
            ])
            .output(),
    )
    .await
    .expect("direct local CLI must not wait for remote startup")
    .unwrap();
    let result = assert_cli_success(output);
    assert!(
        result["structured_content"]["output"]
            .as_str()
            .unwrap()
            .contains("startup-local")
    );
}

#[tokio::test]
async fn direct_cli_first_remote_request_waits_for_its_initial_connection() {
    let (addr, slow) = spawn_named_plain_mux_stub_daemon("slow").await;
    slow.block_handshake(true);
    set_exec_start_behavior(&slow, ExecStartBehavior::ZeroOutput).await;
    let config = support::spawners::spawn_broker_config_local_with_targets(&[("slow", addr)]).await;
    let mut child = cli_command(&config)
        .args(["exec-command", "slow", "stub", "--yield-time-ms", "1000"])
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .unwrap();
    tokio::time::timeout(TIMEOUT, slow.wait_for_handshakes(1))
        .await
        .expect("CLI target handshake started");
    assert!(child.try_wait().unwrap().is_none());
    slow.block_handshake(false);
    let output = tokio::time::timeout(TIMEOUT, child.wait_with_output())
        .await
        .expect("CLI request must resume after its connection is ready")
        .unwrap();
    let result = assert_cli_success(output);
    assert_eq!(result["structured_content"]["exit_code"], 0);
    assert_eq!(slow.handshake_counts(), (1, 0));
}

#[tokio::test]
async fn direct_cli_write_stdin_restores_a_session_after_a_cold_connection() {
    let (addr, daemon) = spawn_named_plain_mux_stub_daemon("remote").await;
    let config =
        support::spawners::spawn_broker_config_local_with_targets(&[("remote", addr)]).await;
    let mut contents: toml::Value =
        toml::from_str(&std::fs::read_to_string(&config.config_path).unwrap()).unwrap();
    contents.as_table_mut().unwrap().insert(
        "state_dir".to_owned(),
        toml::Value::String(
            config
                ._tempdir
                .path()
                .join("broker-state")
                .display()
                .to_string(),
        ),
    );
    std::fs::write(&config.config_path, toml::to_string(&contents).unwrap()).unwrap();
    let started = tokio::time::timeout(
        TIMEOUT,
        cli_command(&config)
            .args([
                "exec-command",
                "remote",
                "stub",
                "--tty",
                "--yield-time-ms",
                "10",
            ])
            .output(),
    )
    .await
    .expect("initial CLI exec must complete")
    .unwrap();
    let started = assert_cli_success(started);
    let session_id = started["structured_content"]["session_id"]
        .as_str()
        .expect("remote session retained across direct CLI invocations");
    assert_eq!(started["structured_content"]["output"], "ready");

    daemon.block_handshake(true);
    let mut child = cli_command(&config)
        .args([
            "write-stdin",
            "remote",
            session_id,
            "finish",
            "--yield-time-ms",
            "1000",
        ])
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .unwrap();
    tokio::time::timeout(TIMEOUT, daemon.wait_for_handshakes(2))
        .await
        .expect("cold CLI must connect before verifying the saved session identity");
    assert!(child.try_wait().unwrap().is_none());
    daemon.block_handshake(false);
    let output = tokio::time::timeout(TIMEOUT, child.wait_with_output())
        .await
        .expect("write_stdin must resume after daemon identity verification")
        .unwrap();
    let result = assert_cli_success(output);
    assert_eq!(result["structured_content"]["target"], "remote");
    assert_eq!(result["structured_content"]["exit_code"], 0);
    assert!(
        result["structured_content"]["output"]
            .as_str()
            .unwrap()
            .ends_with("poll output")
    );
    assert_eq!(daemon.handshake_counts(), (2, 0));
}

#[tokio::test]
async fn relayed_local_waits_for_its_daemon_without_waiting_for_other_targets() {
    let (relay_addr, relay) = spawn_named_plain_mux_stub_daemon("relay").await;
    relay.block_handshake(true);
    set_exec_start_behavior(&relay, ExecStartBehavior::ZeroOutput).await;
    let (unrelated_addr, unrelated) = spawn_named_plain_mux_stub_daemon("unrelated").await;
    unrelated.block_handshake(true);
    let config = support::spawners::spawn_broker_config_local_with_targets(&[
        ("relay", relay_addr),
        ("unrelated", unrelated_addr),
    ])
    .await;
    let mut contents: toml::Value =
        toml::from_str(&std::fs::read_to_string(&config.config_path).unwrap()).unwrap();
    contents["local"] = toml::Value::String("relay".to_owned());
    std::fs::write(&config.config_path, toml::to_string(&contents).unwrap()).unwrap();
    let mut broker = tokio::time::timeout(
        TIMEOUT,
        BrokerProcess::spawn(
            &config.config_path,
            &config._tempdir.path().join("broker.log"),
        ),
    )
    .await
    .expect("relay initialization must not block MCP startup");
    tokio::time::timeout(TIMEOUT, async {
        relay.wait_for_handshakes(1).await;
        unrelated.wait_for_handshakes(1).await;
    })
    .await
    .expect("both initial connection attempts started");
    {
        let arguments = json!({"target":"local", "cmd":"stub", "yield_time_ms":1000});
        let waiting = broker.call_tool("exec_command", &arguments);
        tokio::pin!(waiting);
        assert!(waiting.as_mut().now_or_never().is_none());
        broker
            .client
            .send_request(rmcp::model::ClientRequest::PingRequest(
                rmcp::model::PingRequest::default(),
            ))
            .await
            .unwrap();
        assert!(waiting.as_mut().now_or_never().is_none());
        relay.block_handshake(false);
        let result = waiting.await.unwrap();
        assert_tool_ok(&result);
        assert_eq!(result.structured_content["target"], "local");
        assert_eq!(result.structured_content["exit_code"], 0);
    }
    assert_eq!(unrelated.handshake_counts(), (1, 0));
    broker.close().await.unwrap();
    tokio::time::timeout(TIMEOUT, unrelated.wait_for_closed_handshakes(1))
        .await
        .expect("broker close must release the unrelated pending connection");
}
