//! Public exec behavior shared across native shell implementations.

use super::*;
use std::time::Duration;

#[cfg(unix)]
use super::unix as platform;
#[cfg(windows)]
use super::windows as platform;

pub(super) struct ConfiguredShellCase {
    pub shell: &'static str,
    pub environment: ProcessEnvironment,
    pub command: &'static str,
}

#[tokio::test]
async fn configured_default_shell_overrides_environment_when_request_omits_shell() {
    let case = platform::configured_shell_case();
    let fixture = support::spawn::spawn_daemon_with_extra_config_and_process_environment(
        DEFAULT_TEST_TARGET,
        &format!("default_shell = {}", toml::Value::String(case.shell.into())),
        case.environment,
    )
    .await;
    let response = fixture
        .exec_start_and_collect(
            &test_exec_start_request(None, case.command, false, Some(false)),
            std::time::Duration::from_millis(COMPLETED_COMMAND_WAIT_MS),
        )
        .await;
    assert_eq!(response.exit_code, Some(0), "{response:#?}");
    // cmd's echo adds a line ending; both platforms must run the configured
    // shell despite a deliberately unusable environment fallback.
    assert_eq!(response.output.trim_end(), "default-ready", "{response:#?}");
}

#[tokio::test]
async fn exec_policy_is_advertised_without_delaying_control_acknowledgements() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[yield_time.exec_command]\ndefault_ms = 30000\nmax_ms = 30000\nmin_ms = 30000\n",
    )
    .await;
    let info = fixture.metadata().await;
    let policy = info.exec_yield_policy.exec_command;
    assert_eq!(
        (policy.default_ms, policy.min_ms, policy.max_ms),
        (30000, 30000, 30000)
    );

    tokio::time::timeout(Duration::from_secs(10), async {
        let ack: remote_exec_proto::rpc::ExecControlResponse = fixture
            .exec_start(&platform::long_running_command()).await.unwrap();
        assert!(!ack.daemon_session_id.is_empty());
        let write: remote_exec_proto::rpc::ExecControlResponse = fixture
            .exec_write(&ExecWriteRequest {
                    daemon_session_id: ack.daemon_session_id.clone(),
                    chars: String::new(),
                    pty_size: None,
                }).await.unwrap();
        assert_eq!(write.daemon_session_id, ack.daemon_session_id);
    })
    .await
    .expect(
        "start and write control ACKs must not wait for process completion or the 30s output policy",
    );
}
