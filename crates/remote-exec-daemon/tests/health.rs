mod support;

use std::net::{Ipv4Addr, SocketAddr};

use remote_exec_daemon::config::{DaemonConfig, ProcessEnvironment, PtyMode};
use remote_exec_proto::rpc::TargetInfoResponse;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn startup_validation_config() -> DaemonConfig {
    let mut config = support::spawn::base_daemon_config(
        DEFAULT_TEST_TARGET,
        SocketAddr::from((Ipv4Addr::LOCALHOST, 0)),
        &std::env::temp_dir(),
        PtyMode::Auto,
        ProcessEnvironment::capture_current(),
    );
    config.state_dir = Some(
        std::env::temp_dir().join(format!("remote-exec-daemon-state-{}", uuid::Uuid::new_v4())),
    );
    config
}

#[tokio::test]
async fn target_info_is_available_over_the_mux_connection() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let info = fixture
        .rpc::<serde_json::Value, TargetInfoResponse>("/v1/target-info", &serde_json::json!({}))
        .await;

    assert_eq!(info.target, DEFAULT_TEST_TARGET);
    assert_eq!(
        info.identity.hostname,
        gethostname::gethostname().to_string_lossy().into_owned()
    );
    assert_eq!(info.identity.platform, std::env::consts::OS);
    assert_eq!(info.identity.arch, std::env::consts::ARCH);
    assert_eq!(
        info.capabilities.supports_pty,
        remote_exec_daemon::exec::session::supports_pty_for_mode(PtyMode::Auto)
    );
    assert!(info.capabilities.supports_exec);
    assert!(info.capabilities.supports_apply_patch);
    assert!(info.supports_image_read);
    assert!(info.supports_transfer_compression);
    assert!(info.capabilities.supports_file_tools);
}

#[tokio::test]
async fn target_info_reports_disabled_exec_and_apply_patch_capabilities() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "allow_exec = false\nallow_apply_patch = false\n",
    )
    .await;

    let info = fixture
        .rpc::<serde_json::Value, TargetInfoResponse>("/v1/target-info", &serde_json::json!({}))
        .await;

    assert!(!info.capabilities.supports_exec);
    assert!(!info.capabilities.supports_apply_patch);
}

#[tokio::test]
async fn daemon_startup_rejects_unusable_default_shell() {
    let mut config = startup_validation_config();
    config.default_shell = Some("definitely-not-a-real-shell".to_string());

    let err =
        remote_exec_daemon::run_until(config.into_validated().unwrap(), std::future::ready(()))
            .await
            .unwrap_err();

    assert!(err.to_string().contains("configured default shell"));
}

#[cfg(not(windows))]
#[tokio::test]
async fn daemon_startup_rejects_non_windows_conpty_configuration() {
    let mut config = startup_validation_config();
    config.pty = PtyMode::Conpty;
    config.default_shell = Some("/bin/sh".to_string());

    let err =
        remote_exec_daemon::run_until(config.into_validated().unwrap(), std::future::ready(()))
            .await
            .unwrap_err();

    assert!(err.to_string().contains("conpty"));
}
