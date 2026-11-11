use super::*;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use std::time::Duration;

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
async fn consecutive_hanging_health_probes_transition_through_maybe_unhealthy() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_target_config(
        r#"[targets.builder-a.timeouts]
startup_probe_ms = 50
"#,
        Some(
            r#"[health_refresh]
healthy_interval_ms = 20
unhealthy_interval_ms = 5000
"#,
        ),
    )
    .await;

    let before = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert_eq!(before.structured_content["targets"][0]["healthy"], true);
    assert_eq!(
        before.structured_content["targets"][0]["health_status"],
        "healthy"
    );

    fixture
        .set_health_response(support::stub_daemon::StubHealthResponse::DelayedOk {
            delay: Duration::from_secs(5),
        })
        .await;

    let maybe_unhealthy = support::test_helpers::poll_until_ready(
        20,
        Duration::from_millis(5),
        || async {
            let result = fixture
                .call_tool("list_targets", serde_json::json!({}))
                .await;
            result.structured_content["targets"][0]["healthy"] == true
                && result.structured_content["targets"][0]["health_status"] == "maybe_unhealthy"
        },
        || false,
    )
    .await;
    assert_eq!(
        maybe_unhealthy,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );

    let unhealthy = support::test_helpers::poll_until_ready(
        30,
        Duration::from_millis(250),
        || async {
            let result = fixture
                .call_tool("list_targets", serde_json::json!({}))
                .await;
            result.structured_content["targets"][0]["healthy"] == false
                && result.structured_content["targets"][0]["health_status"] == "unhealthy"
        },
        || false,
    )
    .await;
    assert_eq!(
        unhealthy,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
}

#[tokio::test]
async fn broker_rejects_unverified_target_if_it_returns_as_the_wrong_daemon() {
    let fixture = support::spawners::spawn_broker_with_late_target().await;
    fixture
        .broker
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: ok.txt\n+ok\n*** End Patch\n"
            }),
        )
        .await;

    fixture.spawn_target("not-builder-b").await;

    let wrong = fixture
        .broker
        .call_tool_error(
            "apply_patch",
            serde_json::json!({
                "target": "builder-b",
                "input": "*** Begin Patch\n*** Add File: nope.txt\n+nope\n*** End Patch\n"
            }),
        )
        .await;

    assert!(wrong.contains("resolved to daemon `not-builder-b` instead of `builder-b`"));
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

#[tokio::test]
async fn list_targets_repopulates_cached_daemon_info_after_later_successful_verification() {
    let fixture = support::spawners::spawn_broker_with_late_target().await;

    let before = fixture
        .broker
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(before.structured_content["targets"][1]["daemon_info"].is_null());

    fixture.spawn_target("builder-b").await;
    let after = fixture
        .broker
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert_eq!(
        after.structured_content["targets"][1]["daemon_info"]["hostname"],
        "builder-b-host"
    );
}
