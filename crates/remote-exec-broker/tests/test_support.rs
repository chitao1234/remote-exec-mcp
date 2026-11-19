#[allow(dead_code, unused_imports)]
#[path = "multi_target/support.rs"]
mod multi_target_support;
use multi_target_support::shared as support;

#[tokio::test]
async fn forwarding_recovery_deadline_includes_a_stalled_probe() {
    let error = support::forward_io::retry_io(
        std::time::Duration::from_millis(20),
        "stalled forwarding peer",
        std::future::pending::<std::io::Result<()>>,
    )
    .await
    .expect_err("a stalled probe must use the recovery deadline");
    assert_eq!(error.kind(), std::io::ErrorKind::TimedOut);
    assert!(error.to_string().contains("stalled forwarding peer"));
}

mod blocking_child_process {
    use super::support::blocking_child_process::{ordered_send, spawn_writer};
    use std::sync::{Arc, Mutex};

    #[tokio::test]
    async fn normal_child_teardown_reports_unsuccessful_exit() {
        use super::support::blocking_child_process::BlockingChildProcess;
        use super::support::fixture::DummyClientHandler;

        #[cfg(unix)]
        let mut command = tokio::process::Command::new("/bin/sh");
        #[cfg(unix)]
        command.args(["-c", "exit 7"]);
        #[cfg(windows)]
        let mut command = tokio::process::Command::new("cmd.exe");
        #[cfg(windows)]
        command.args(["/C", "exit 7"]);
        let transport = BlockingChildProcess::spawn(command).unwrap();
        let running = rmcp::service::serve_directly(DummyClientHandler, transport, None);
        let error = tokio::time::timeout(std::time::Duration::from_secs(5), running.waiting())
            .await
            .expect("failed child teardown must finish")
            .expect_err("transport close must expose unsuccessful child exit");
        assert!(error.is_panic());
    }

    #[tokio::test]
    async fn an_unpolled_request_is_written_before_a_later_cancellation() {
        let bytes = Arc::new(Mutex::new(Some(Vec::new())));
        let writer = spawn_writer(bytes.clone()).unwrap();
        let request = ordered_send(
            &writer,
            serde_json::from_value(serde_json::json!({
                "jsonrpc":"2.0", "id":1, "method":"ping",
            }))
            .unwrap(),
        );
        let cancellation = ordered_send(
            &writer,
            serde_json::from_value(serde_json::json!({
                "jsonrpc":"2.0", "method":"notifications/cancelled", "params":{"requestId":1},
            }))
            .unwrap(),
        );
        // Reproduce the service's independently scheduled send tasks by polling
        // the later notification before polling the original request at all.
        cancellation.await.unwrap();
        request.await.unwrap();
        let bytes = bytes.lock().unwrap();
        let messages: Vec<serde_json::Value> = bytes
            .as_ref()
            .unwrap()
            .split(|byte| *byte == b'\n')
            .filter(|line| !line.is_empty())
            .map(|line| serde_json::from_slice(line).unwrap())
            .collect();
        assert_eq!(messages.len(), 2);
        assert_eq!(messages[0]["method"], "ping");
        assert_eq!(messages[1]["method"], "notifications/cancelled");
    }
}

mod streamable_http_child {
    use super::support::streamable_http_child::parse_bound_addr_from_log_line;

    #[test]
    fn parses_compact_tracing_listen_field() {
        let line = "2026-05-13T12:34:56.000000Z  INFO remote_exec_broker::mcp_server: starting broker MCP streamable HTTP service listen=127.0.0.1:43123 path=/mcp stateful=false";
        assert_eq!(
            parse_bound_addr_from_log_line(line).unwrap().to_string(),
            "127.0.0.1:43123"
        );
    }

    #[test]
    fn ignores_non_startup_lines() {
        let line = "2026-05-13T12:34:56.000000Z  INFO remote_exec_broker::startup: starting broker";
        assert!(parse_bound_addr_from_log_line(line).is_none());
    }
}

#[test]
fn target_config_fragment_renders_insecure_http_target() {
    let target = support::test_helpers::DEFAULT_TEST_TARGET;
    let fragment = multi_target_support::render_target_config(
        target,
        "127.0.0.1:9443".parse().unwrap(),
        false,
    );
    let parsed = fragment
        .parse::<toml::Table>()
        .expect("config fragment should parse as TOML");
    assert_eq!(
        parsed["targets"][target]["base_url"].as_str(),
        Some("http://127.0.0.1:9443")
    );
    assert_eq!(
        parsed["targets"][target]["allow_insecure_http"].as_bool(),
        Some(true)
    );
}

#[tokio::test]
async fn broker_fixture_owns_top_level_state_for_local_and_remote_targets() {
    for local in [false, true] {
        let fixture = if local {
            support::spawners::spawn_broker_with_local_target().await
        } else {
            support::spawners::spawn_broker_with_stub_daemon().await
        };
        let root = fixture._tempdir.path().to_path_buf();
        let config: toml::Table =
            toml::from_str(&std::fs::read_to_string(root.join("broker.toml")).unwrap()).unwrap();
        assert_eq!(
            config["state_dir"].as_str(),
            Some(root.join("broker-state").display().to_string().as_str())
        );
        assert!(root.join("broker-state/state.lock").is_file());
        fixture.shutdown().await;
        assert!(!root.exists(), "fixture state must leave with its TempDir");
    }
}

#[tokio::test]
async fn broker_fixture_preserves_an_explicit_top_level_state_directory() {
    let root = tempfile::tempdir().unwrap();
    let state = root.path().join("chosen-state");
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(&format!(
        "state_dir = {}\n",
        support::test_helpers::toml_string(&state.display().to_string()),
    ))
    .await;
    assert!(state.join("state.lock").is_file());
    assert!(!fixture._tempdir.path().join("broker-state").exists());
    fixture.shutdown().await;
    assert!(state.join("sessions.tlv").is_file());
}
