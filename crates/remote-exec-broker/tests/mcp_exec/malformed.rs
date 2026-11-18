use super::*;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn exec_command_reports_malformed_acknowledgement_without_daemon_session_id() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture.set_malformed_exec_start_missing_session_id().await;

    let error = fixture
        .call_tool_error(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf ready; sleep 2",
                "tty": true,
                "yield_time_ms": 250
            }),
        )
        .await;

    support::assert_correlated_tool_error(
        &error,
        "exec_command",
        Some(DEFAULT_TEST_TARGET),
        "daemon returned malformed exec acknowledgement: missing session or instance identifier",
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_reports_malformed_acknowledgement_without_instance_id() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let session_id = fixture.start_running_session().await;
    fixture.set_malformed_exec_write_missing_instance_id().await;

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

    assert!(error.contains("tool=remote_write_stdin"), "{error}");
    assert!(error.contains("missing required field 2"), "{error}");
    fixture.shutdown().await;
}
