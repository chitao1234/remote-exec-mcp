use super::*;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use std::time::Duration;

#[tokio::test]
async fn reconnect_rejections_are_logged_once_per_address_and_recovery_is_visible() {
    use support::broker_process::BrokerProcess;
    use support::stub_daemon::{spawn_plain_mux_stub_daemon, stub_daemon_id};
    use support::test_helpers::{ReadinessWaitOutcome, poll_until_ready, toml_string};

    let root = tempfile::tempdir().unwrap();
    let (primary, primary_state) = spawn_plain_mux_stub_daemon().await;
    let (alternative, alternative_state) = spawn_plain_mux_stub_daemon().await;
    let expected_id = stub_daemon_id(DEFAULT_TEST_TARGET);
    let wrong_primary =
        uuid::Uuid::new_v5(&uuid::Uuid::NAMESPACE_OID, b"wrong-primary").to_string();
    let wrong_alternative =
        uuid::Uuid::new_v5(&uuid::Uuid::NAMESPACE_OID, b"wrong-alternative").to_string();
    primary_state.set_welcome_identity(&wrong_primary).await;
    alternative_state
        .set_welcome_identity(&wrong_alternative)
        .await;
    let config = root.path().join("broker.toml");
    std::fs::write(&config, format!(
        "state_dir = {}\n[exec_output]\ndir = {}\n[targets.{DEFAULT_TEST_TARGET}]\nbase_url = \"http://{primary}\"\nalternative_addresses = [\"http://{alternative}\"]\nallow_insecure_http = true\nexpected_daemon_id = \"{expected_id}\"\n",
        toml_string(&root.path().join("state").display().to_string()),
        toml_string(&root.path().join("transcripts").display().to_string()),
    )).unwrap();
    let mut broker = BrokerProcess::spawn(&config, &root.path().join("broker.log")).await;
    assert_eq!(
        poll_until_ready(
            Duration::from_secs(10),
            Duration::from_millis(20),
            || async { alternative_state.metadata_calls().await >= 4 },
            || false
        )
        .await,
        ReadinessWaitOutcome::Ready,
        "the broker must actually retry both rejected candidates"
    );
    let logs = broker.logs();
    let rejected: Vec<_> = logs
        .lines()
        .filter(|line| line.contains("daemon address candidate rejected"))
        .collect();
    assert_eq!(rejected.len(), 2, "{logs}");
    assert!(
        rejected
            .iter()
            .any(|line| line.contains(&primary.to_string())),
        "{logs}"
    );
    assert!(
        rejected
            .iter()
            .any(|line| line.contains(&alternative.to_string())),
        "{logs}"
    );

    alternative_state.set_welcome_identity(&expected_id).await;
    assert_eq!(
        poll_until_ready(
            Duration::from_secs(15),
            Duration::from_millis(20),
            || async {
                broker.logs().lines().any(|line| {
                    line.contains("daemon connection ready") && line.contains("recovered=true")
                })
            },
            || false
        )
        .await,
        ReadinessWaitOutcome::Ready,
        "a successful activation must publish recovery: {}",
        broker.logs()
    );
    let logs = broker.logs();
    assert_eq!(
        logs.lines()
            .filter(|line| line.contains("daemon address candidate rejected"))
            .count(),
        2,
        "{logs}"
    );
    let recovered = logs
        .lines()
        .find(|line| line.contains("daemon connection ready") && line.contains("recovered=true"))
        .unwrap();
    assert!(
        recovered.contains(&alternative.to_string()) && recovered.contains("suppressed_attempts="),
        "{logs}"
    );
    let result = broker
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "cmd": "pwd", "yield_time_ms": 1000,
            }),
        )
        .await
        .unwrap();
    assert!(!result.is_error, "{}", result.text_output());
    broker.close().await.unwrap();
}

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

    fixture
        .set_welcome_daemon_id(&support::stub_daemon::stub_daemon_id(DEFAULT_TEST_TARGET))
        .await;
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
    let session_id = fixture.start_running_session().await;

    let before = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(before.structured_content["targets"][0]["daemon_info"].is_object());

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
