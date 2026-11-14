use super::*;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use std::time::Duration;

#[tokio::test]
async fn broker_executes_through_an_alternative_after_identity_rejection() {
    let fixture = support::spawners::spawn_broker_with_alternative_stub_daemon().await;
    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target": DEFAULT_TEST_TARGET, "cmd": "pwd"}),
        )
        .await;
    assert_eq!(result.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);
}

#[tokio::test]
async fn broker_recovers_from_initial_identity_rejection_without_restart() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_target_config(
        "expected_daemon_id = \"stub-daemon\"",
        None,
    )
    .await;

    let rejected = fixture
        .raw_call_tool(
            "exec_command",
            serde_json::json!({"target": DEFAULT_TEST_TARGET, "cmd": "pwd"}),
        )
        .await;
    assert!(rejected.is_error, "wrong daemon must not receive commands");
    assert_eq!(fixture.exec_start_calls().await, 0);

    fixture.set_welcome_daemon_id("stub-daemon").await;
    let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
    loop {
        let result = fixture
            .raw_call_tool(
                "exec_command",
                serde_json::json!({"target": DEFAULT_TEST_TARGET, "cmd": "pwd"}),
            )
            .await;
        if !result.is_error {
            break;
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "{}",
            result.text_output
        );
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
    assert_eq!(fixture.exec_start_calls().await, 1);
}

#[tokio::test]
async fn broker_keeps_healthy_targets_available_when_one_target_is_down() {
    let fixture = support::spawners::spawn_broker_with_live_and_dead_targets().await;

    let healthy = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: ok.txt\n+ok\n*** End Patch\n"
            }),
        )
        .await;
    assert!(healthy.text_output.contains("Success."));

    let dead = fixture
        .call_tool_error(
            "exec_command",
            serde_json::json!({
                "target": "builder-b",
                "cmd": "pwd"
            }),
        )
        .await;
    assert!(dead.contains("daemon") || dead.contains("connection"));
}

#[tokio::test]
async fn local_relay_routes_exec_and_replaces_backing_target_name() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("local = \"builder-a\"")
            .await;

    let listed = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert_eq!(
        listed.structured_content["targets"]
            .as_array()
            .unwrap()
            .len(),
        1
    );
    assert_eq!(listed.structured_content["targets"][0]["name"], "local");
    assert!(!listed.text_output.contains("- builder-a:"));

    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": "printf relay",
                "yield_time_ms": 1000
            }),
        )
        .await;
    assert_eq!(result.structured_content["target"], "local");
    assert_eq!(result.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);

    let error = fixture
        .call_tool_error(
            "exec_command",
            serde_json::json!({"target": "builder-a", "cmd": "printf bypass"}),
        )
        .await;
    assert!(error.contains("unknown target `builder-a`"), "{error}");
}

#[tokio::test]
async fn daemon_client_error_does_not_trigger_health_recheck() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let before = fixture.health_call_count().await;

    let error = fixture
        .call_tool_error(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: missing-footer.txt\n+hello\n"
            }),
        )
        .await;
    assert!(error.contains("invalid patch footer"));

    let outcome = support::test_helpers::poll_until_ready(
        10,
        Duration::from_millis(20),
        || async { fixture.health_call_count().await > before },
        || false,
    )
    .await;
    assert_eq!(
        outcome,
        support::test_helpers::ReadinessWaitOutcome::TimedOut
    );
}

#[tokio::test]
async fn daemon_timeout_error_triggers_health_recheck() {
    let fixture = support::spawners::spawn_broker_with_retryable_exec_write_error().await;
    let before = fixture.health_call_count().await;
    let session_id = fixture.start_running_session().await;

    let error = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "",
                "yield_time_ms": 10
            }),
        )
        .await;
    assert!(error.contains("request_timeout"), "{error}");

    let outcome = support::test_helpers::poll_until_ready(
        50,
        Duration::from_millis(20),
        || async { fixture.health_call_count().await > before },
        || false,
    )
    .await;
    assert_eq!(outcome, support::test_helpers::ReadinessWaitOutcome::Ready);
}

#[tokio::test]
async fn list_targets_rechecks_cached_daemon_info_after_daemon_instance_mismatch() {
    let fixture = support::spawners::spawn_broker_with_retryable_exec_write_error().await;

    let before = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(before.structured_content["targets"][0]["daemon_info"].is_object());

    let session_id = fixture.start_running_session().await;
    fixture
        .set_stub_daemon_instance_id("daemon-instance-2")
        .await;

    let error = fixture
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "",
                "yield_time_ms": 10
            }),
        )
        .await;
    assert!(error.contains("Unknown process id"));

    let after = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(after.structured_content["targets"][0]["daemon_info"].is_object());
}
