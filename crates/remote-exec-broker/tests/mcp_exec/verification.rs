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
    fixture.shutdown().await;
}

#[tokio::test]
async fn broker_recovers_from_initial_identity_rejection_without_restart() {
    let fixture = support::spawners::spawn_broker_with_initially_rejected_stub_daemon().await;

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
            result.text_output()
        );
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
    assert_eq!(fixture.exec_start_calls().await, 1);
    fixture.shutdown().await;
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
    assert!(healthy.text_output().contains("Success."));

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
    fixture.shutdown().await;
}

#[tokio::test]
async fn local_relay_routes_exec_and_replaces_backing_target_name() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("local = \"builder-a\"")
            .await;
    let unused_archive = fixture._tempdir.path().join("transcripts");
    assert!(
        !unused_archive.exists(),
        "relay startup must not open a broker archive"
    );
    tokio::fs::write(&unused_archive, b"poisoned unused local store")
        .await
        .unwrap();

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
    assert!(!listed.text_output().contains("- builder-a:"));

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
    assert_eq!(
        tokio::fs::read(&unused_archive).await.unwrap(),
        b"poisoned unused local store"
    );

    let error = fixture
        .call_tool_error(
            "exec_command",
            serde_json::json!({"target": "builder-a", "cmd": "printf bypass"}),
        )
        .await;
    assert!(error.contains("unknown target `builder-a`"), "{error}");
    fixture.shutdown().await;
}

#[tokio::test]
async fn request_failure_does_not_probe_for_daemon_instance_changes() {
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
                "chars": "next",
                "yield_time_ms": 10
            }),
        )
        .await;
    assert!(error.contains("request_timeout"), "{error}");

    let after = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(after.structured_content["targets"][0]["daemon_info"].is_object());
    fixture.shutdown().await;
}
