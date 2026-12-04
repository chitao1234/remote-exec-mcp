use super::*;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn restored_stdin_is_never_dispatched_to_a_replacement_daemon() {
    let mut fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let started = fixture.call_tool(
        "exec_command",
        serde_json::json!({"target": DEFAULT_TEST_TARGET, "cmd": "echo ready", "yield_time_ms": 250}),
    ).await;
    let session_id = started.structured_content["session_id"].as_str().unwrap();
    let (addr, replacement) =
        support::stub_daemon::spawn_named_plain_mux_stub_daemon("replacement").await;
    let path = fixture._tempdir.path().join("broker.toml");
    let mut config: toml::Value = toml::from_str(&std::fs::read_to_string(&path).unwrap()).unwrap();
    let target = &mut config["targets"][DEFAULT_TEST_TARGET];
    target["base_url"] = toml::Value::String(format!("http://{addr}"));
    target["expected_daemon_name"] = toml::Value::String("replacement".into());
    std::fs::write(path, toml::to_string(&config).unwrap()).unwrap();
    fixture.restart().await;
    let result = fixture.raw_call_tool(
        "write_stdin",
        serde_json::json!({"session_id": session_id, "chars": "must not be sent", "yield_time_ms": 250}),
    ).await;
    assert_eq!(
        result.structured_content["error"]["code"],
        "exec_session_lost",
        "{}",
        result.text_output()
    );
    assert!(fixture.last_exec_write_request().await.is_none());
    assert!(replacement.last_exec_write_request.lock().await.is_none());
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_routes_by_public_session_id_without_echoing_the_original_command() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 2",
                "tty": true,
                "yield_time_ms": 250
            }),
        )
        .await;
    assert!(started.text_output().starts_with("Chunk ID:"));
    assert!(started.structured_content.get("session_command").is_none());
    assert!(!started.text_output().contains("printf ready; sleep 2"));
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running session")
        .to_string();

    let polled = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id": &session_id[5..9], "yield_time_ms": 0}),
        )
        .await;
    assert_eq!(polled.structured_content["session_id"], session_id);

    let result = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": &session_id[..9],
                "chars": "next",
                "yield_time_ms": 5000
            }),
        )
        .await;

    assert_eq!(result.structured_content["target"], DEFAULT_TEST_TARGET);
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("poll output")
    );

    assert!(result.text_output().starts_with("Chunk ID:"));
    assert!(!result.text_output().contains("printf ready; sleep 2"));
    assert!(result.structured_content.get("session_command").is_none());
    fixture.shutdown().await;
}

#[tokio::test]
async fn exec_and_stdin_text_results_omit_command_metadata_when_structure_is_disabled() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_structured_content_disabled().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "original-command-metadata-marker",
                "tty": true,
                "yield_time_ms": 10,
            }),
        )
        .await;
    assert!(started.structured_content.is_null());
    let text = started.text_output();
    assert!(text.starts_with("Chunk ID:"));
    assert!(!text.contains("original-command-metadata-marker"));
    let id = text
        .split("Process running with session ID ")
        .nth(1)
        .unwrap()
        .lines()
        .next()
        .unwrap();
    let result = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id": id, "chars":"finish", "yield_time_ms":5000}),
        )
        .await;
    assert!(result.structured_content.is_null());
    assert!(result.text_output().starts_with("Chunk ID:"));
    assert!(result.text_output().contains("poll output"));
    assert!(
        !result
            .text_output()
            .contains("original-command-metadata-marker")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_forwards_pty_size_to_daemon_session() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let start = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "sleep 30",
                "tty": true,
                "yield_time_ms": 250,
            }),
        )
        .await;
    let session_id = start
        .structured_content
        .get("session_id")
        .and_then(|value| value.as_str())
        .expect("public session id");

    fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "next",
                "pty_size": {
                    "rows": 33,
                    "cols": 101,
                },
            }),
        )
        .await;

    let forwarded = fixture
        .last_exec_write_request()
        .await
        .expect("write request");
    assert_eq!(
        forwarded.pty_size,
        Some(remote_exec_proto::rpc::ExecPtySize {
            rows: 33,
            cols: 101
        })
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_uses_generated_daemon_session_id_from_stub() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let daemon_session_id = fixture.stub_daemon_session_id().await;
    assert!(
        daemon_session_id.starts_with("sess_"),
        "stub daemon session id should look like a real daemon session id: {daemon_session_id}"
    );

    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 2",
                "tty": true,
                "yield_time_ms": 10
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running session");

    fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "target": DEFAULT_TEST_TARGET,
                "chars": "next"
            }),
        )
        .await;

    let forwarded = fixture
        .last_exec_write_request()
        .await
        .expect("write request");
    assert_eq!(forwarded.daemon_session_id, daemon_session_id);
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_reports_stub_stale_daemon_session_as_unknown_process_id() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 2",
                "tty": true,
                "yield_time_ms": 10
            }),
        )
        .await;
    let public_session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running session")
        .to_string();

    fixture
        .set_stub_daemon_session_id("sess_replaced_by_test")
        .await;

    let error = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": public_session_id,
                "target": DEFAULT_TEST_TARGET,
                "chars": "next"
            }),
        )
        .await;

    support::assert_correlated_tool_error(
        &error,
        "write_stdin",
        Some(DEFAULT_TEST_TARGET),
        &format!(
            "unknown_session (not_found): The exec session is unknown. Unknown process id {public_session_id}"
        ),
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_reports_unknown_public_session_as_unknown_process_id() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let error = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": "sess_missing",
                "chars": "next",
                "yield_time_ms": 5000
            }),
        )
        .await;

    support::assert_correlated_tool_error(
        &error,
        "write_stdin",
        None,
        "unknown_session (not_found): The exec session is unknown. Unknown process id sess_missing",
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_reports_daemon_unknown_session_as_unknown_process_id() {
    let fixture = support::spawners::spawn_broker_with_unknown_session_exec_write_error().await;

    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 30",
                "tty": true,
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .unwrap()
        .to_string();

    let error = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "next",
                "yield_time_ms": 5000
            }),
        )
        .await;

    support::assert_correlated_tool_error(
        &error,
        "write_stdin",
        Some(DEFAULT_TEST_TARGET),
        &format!(
            "unknown_session (not_found): The exec session is unknown. Unknown process id {}",
            started.structured_content["session_id"].as_str().unwrap()
        ),
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_keeps_session_after_retryable_daemon_error() {
    let fixture = support::spawners::spawn_broker_with_retryable_exec_write_error().await;

    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 30",
                "tty": true,
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .unwrap()
        .to_string();

    let first = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "next",
                "yield_time_ms": 250
            }),
        )
        .await;
    support::assert_correlated_tool_error(
        &first,
        "write_stdin",
        Some(DEFAULT_TEST_TARGET),
        "request_timeout (timeout): The request timed out. temporary failure",
    );
    assert!(first.contains("request_timeout"));

    let second = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": started.structured_content["session_id"],
                "chars": "next",
                "yield_time_ms": 250
            }),
        )
        .await;
    assert_eq!(second.structured_content["target"], DEFAULT_TEST_TARGET);
    fixture.shutdown().await;
}

#[tokio::test]
async fn broker_waits_beyond_normal_rpc_timeout_without_holding_an_rpc_open() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_target_config(
        "[targets.builder-a.timeouts]\nrequest_ms = 500",
        None,
    )
    .await;
    let began = std::time::Instant::now();
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "stub", "yield_time_ms": 1000
            }),
        )
        .await;
    assert!(began.elapsed() >= std::time::Duration::from_millis(950));
    assert_eq!(started.structured_content["output"], "ready");
    let id = started.structured_content["session_id"].as_str().unwrap();
    let before = fixture.last_exec_write_request().await;
    let polled = tokio::time::timeout(
        std::time::Duration::from_secs(10),
        fixture.call_tool("write_stdin", serde_json::json!({"session_id": id, "yield_time_ms": 30000, "pty_size": {"rows": 40, "cols": 100}})),
    ).await.expect("the completed control must not wait for the 30s output budget");
    assert!(before.is_none());
    let wire = serde_json::to_value(fixture.last_exec_write_request().await.unwrap()).unwrap();
    assert!(wire.get("yield_time_ms").is_none());
    assert!(wire.get("max_output_tokens").is_none());
    assert!(
        polled.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("poll output")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn initial_output_setup_timeout_fails_before_publication_and_next_start_recovers() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_target_config(
        "[targets.builder-a.timeouts]\nrequest_ms = 2000",
        Some("max_exec_sessions = 1"),
    )
    .await;
    fixture.block_exec_attach(true);
    let request = fixture
        .cancellable_tool_call(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "stub", "yield_time_ms": 30000,
            }),
        )
        .await;
    // Ensure the injected stall is after ACK0, rather than accidentally testing
    // a slow process launch or metadata initialization on an overloaded runner.
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(5),
            std::time::Duration::from_millis(10),
            || async { fixture.exec_initial_ack_count() == 1 },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready,
    );
    let failed = tokio::time::timeout(std::time::Duration::from_secs(10), request.await_response())
        .await
        .expect("initialization deadline must finish the blocked request")
        .unwrap();
    let rmcp::model::ServerResult::CallToolResult(failed) = failed else {
        panic!("expected tool result");
    };
    let failed = support::fixture::ToolResult::from_call_tool_result(failed);
    assert!(failed.is_error, "{}", failed.text_output());
    assert_eq!(
        failed.structured_content["error"]["code"],
        "request_timeout"
    );
    assert!(failed.structured_content.get("session_id").is_none());

    fixture.block_exec_attach(false);
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(5),
            std::time::Duration::from_millis(10),
            || async { !fixture.exec_session_active() },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready,
    );
    let recovered = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target": DEFAULT_TEST_TARGET, "cmd": "next", "yield_time_ms": 300}),
        )
        .await;
    assert_eq!(recovered.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 2);
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_new_exec_reclaims_the_session_without_restart() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("max_exec_sessions = 1")
            .await;
    let request = fixture
        .cancellable_tool_call(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "stub", "yield_time_ms": 30000,
            }),
        )
        .await;
    let ready = support::test_helpers::poll_until_ready(
        std::time::Duration::from_secs(1),
        std::time::Duration::from_millis(10),
        || async { fixture.exec_attach_count() > 0 },
        || false,
    )
    .await;
    assert_eq!(ready, support::test_helpers::ReadinessWaitOutcome::Ready);
    request
        .cancel(Some("cancel unpublished exec".to_string()))
        .await
        .unwrap();
    let reclaimed = support::test_helpers::poll_until_ready(
        std::time::Duration::from_secs(1),
        std::time::Duration::from_millis(10),
        || async { !fixture.exec_session_active() },
        || false,
    )
    .await;
    assert_eq!(
        reclaimed,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "next", "yield_time_ms": 100,
            }),
        )
        .await;
    assert_eq!(result.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 2);
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_poll_keeps_existing_session_and_its_output() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "stub", "yield_time_ms": 100,
            }),
        )
        .await;
    let id = started.structured_content["session_id"].as_str().unwrap();
    assert_eq!(started.structured_content["output"], "ready");
    let request = fixture
        .cancellable_tool_call(
            "write_stdin",
            serde_json::json!({
                "session_id": id, "yield_time_ms": 30000,
            }),
        )
        .await;
    fixture
        .cancel_tool_call_and_wait(request, "stop waiting")
        .await;
    assert!(fixture.exec_session_active());
    fixture.finish_exec_session();
    let finished = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": id, "yield_time_ms": 1000,
            }),
        )
        .await;
    assert_eq!(
        finished.structured_content["output"], "poll output",
        "{}",
        finished.structured_content
    );
    assert_eq!(fixture.exec_start_calls().await, 1);
    fixture.shutdown().await;
}

#[tokio::test]
async fn unavailable_transcript_fails_before_spawn_and_recovers_without_restart() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let transcripts = fixture._tempdir.path().join("transcripts");
    assert!(!transcripts.exists(), "local store must open lazily");
    tokio::fs::write(&transcripts, b"not a directory")
        .await
        .unwrap();
    let failed = fixture
        .raw_call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "must not start",
            }),
        )
        .await;
    assert!(failed.is_error);
    assert_eq!(fixture.exec_start_calls().await, 0);
    tokio::fs::remove_file(&transcripts).await.unwrap();
    let next = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "recovered", "yield_time_ms": 100,
            }),
        )
        .await;
    assert_eq!(next.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_start_response_wait_drops_provisional_stream_promptly() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("max_exec_sessions = 1")
            .await;
    fixture
        .set_exec_start_delay(std::time::Duration::from_secs(30))
        .await;
    let request = fixture
        .cancellable_tool_call(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "delayed start", "yield_time_ms": 30000,
            }),
        )
        .await;
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(1),
            std::time::Duration::from_millis(10),
            || async { fixture.exec_start_calls().await == 1 },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    request
        .cancel(Some("cancel while Started is delayed".to_string()))
        .await
        .unwrap();
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(1),
            std::time::Duration::from_millis(10),
            || async { !fixture.exec_session_active() },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    fixture
        .set_exec_start_delay(std::time::Duration::ZERO)
        .await;
    let next = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "next", "yield_time_ms": 100,
            }),
        )
        .await;
    assert_eq!(next.structured_content["output"], "ready");
    fixture.shutdown().await;
}

#[tokio::test]
async fn mcp_cancelled_initial_replay_wait_starts_known_session_cleanup_promptly() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("max_exec_sessions = 1")
            .await;
    // Keep both the initial stream and any cleanup attach behind a live gate.
    // A copied sleep duration would leave cleanup asleep after this test unblocks it.
    fixture.block_exec_attach(true);
    let request = fixture
        .cancellable_tool_call(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "delayed replay", "yield_time_ms": 30000,
            }),
        )
        .await;
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(1),
            std::time::Duration::from_millis(10),
            || async { fixture.exec_initial_ack_count() == 1 },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    request
        .cancel(Some("cancel while ReplayInfo is delayed".to_string()))
        .await
        .unwrap();
    assert_eq!(
        support::test_helpers::poll_until_ready(
            std::time::Duration::from_secs(1),
            std::time::Duration::from_millis(10),
            || async { fixture.exec_terminate_count() > 0 || !fixture.exec_session_active() },
            || false,
        )
        .await,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    fixture.block_exec_attach(false);
    let next = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "next", "yield_time_ms": 100,
            }),
        )
        .await;
    assert_eq!(next.structured_content["output"], "ready");
    fixture.shutdown().await;
}

#[tokio::test]
async fn unusable_sink_does_not_evict_a_live_mapping_at_broker_capacity() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(
        "max_exec_sessions = 1\n",
    )
    .await;
    let first = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target":DEFAULT_TEST_TARGET,"cmd":"first","yield_time_ms":100}),
        )
        .await;
    let id = first.structured_content["session_id"].as_str().unwrap();
    let transcripts = fixture._tempdir.path().join("transcripts");
    let saved = fixture._tempdir.path().join("saved-transcripts");
    tokio::fs::rename(&transcripts, &saved).await.unwrap();
    tokio::fs::write(&transcripts, b"not a directory")
        .await
        .unwrap();
    let failed = fixture.raw_call_tool("exec_command", serde_json::json!({"target":DEFAULT_TEST_TARGET,"cmd":"never admitted","yield_time_ms":1})).await;
    assert!(failed.is_error);
    assert_eq!(fixture.exec_start_calls().await, 1);
    assert!(fixture.exec_session_active());
    tokio::fs::remove_file(&transcripts).await.unwrap();
    tokio::fs::rename(saved, transcripts).await.unwrap();
    let original = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id":id,"chars":"","yield_time_ms":1}),
        )
        .await;
    assert_eq!(original.structured_content["status"], "running");
    assert_eq!(original.structured_content["session_id"], id);
    fixture.shutdown().await;
}
