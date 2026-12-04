mod support;

use std::net::{Ipv4Addr, SocketAddr};

use remote_exec_daemon::config::{DaemonConfig, ProcessEnvironment, PtyMode};
use support::test_helpers::DEFAULT_TEST_TARGET;

fn startup_validation_config(root: &std::path::Path) -> DaemonConfig {
    let workdir = root.join("workdir");
    std::fs::create_dir_all(&workdir).unwrap();
    support::spawn::base_daemon_config(
        DEFAULT_TEST_TARGET,
        SocketAddr::from((Ipv4Addr::LOCALHOST, 0)),
        &workdir,
        PtyMode::Auto,
        ProcessEnvironment::capture_current(),
    )
}

#[cfg(not(feature = "transcript-sink"))]
#[tokio::test]
async fn compiled_out_sink_rejects_only_its_stream_and_does_not_create_storage() {
    use remote_exec_mux::{read_frame, write_frame};
    use remote_exec_proto::generated::contract::MessageKind;
    use tokio::io::AsyncWriteExt;

    let mut fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    assert!(!mux.welcome.metadata.supports_transcript_sink);
    let mut request = mux.write_raw(MessageKind::TranscriptOpen, &[0xff]).await;
    request.shutdown().await.unwrap();
    let (kind, body) = read_frame(&mut request).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: remote_exec_proto::wire_contract::ErrorReply =
        remote_exec_test_support::wire::decode(&body, request.protocol_minor()).unwrap();
    assert_eq!(error.code, "transcript_sink_disabled");
    assert_eq!(error.kind, "unsupported");
    assert!(matches!(
        read_frame(&mut request).await,
        Err(remote_exec_mux::FrameError::Eof)
    ));
    let mut later = mux.open_stream().await.unwrap();
    write_frame(&mut later, MessageKind::FileReadRequest, &[0xff])
        .await
        .unwrap();
    later.shutdown().await.unwrap();
    let (kind, _) = read_frame(&mut later).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    assert!(
        !fixture
            .workdir
            .parent()
            .unwrap()
            .join("transcripts")
            .exists()
    );
    mux.client.close();
    mux.client.wait_closed().await;
    fixture.shutdown().await;
}

#[cfg(not(feature = "transcript-sink"))]
#[test]
fn compiled_out_sink_config_defaults_off_and_rejects_explicit_enable() {
    let root = tempfile::tempdir().unwrap();
    let mut config: DaemonConfig = serde_json::from_value(serde_json::json!({
        "target": "no-sink", "default_workdir": root.path(), "transport": "http",
    }))
    .unwrap();
    assert!(!config.exec_output.enabled);
    config.validate().unwrap();
    config.exec_output.enabled = true;
    assert!(
        config
            .validate()
            .unwrap_err()
            .to_string()
            .contains("transcript-sink")
    );
}

#[tokio::test]
async fn welcome_metadata_advertises_daemon_capabilities() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let info = fixture.metadata().await;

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
    assert_eq!(
        info.supports_transcript_sink,
        cfg!(feature = "transcript-sink")
    );
    assert!(info.supports_transfer_compression);
    assert_eq!(info.capabilities.supports_transfer, Some(true));
    assert!(info.capabilities.supports_file_tools);
}

#[tokio::test]
async fn welcome_metadata_reports_disabled_exec_and_apply_patch_capabilities() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "allow_exec = false\nallow_apply_patch = false\n",
    )
    .await;

    let info = fixture.metadata().await;

    assert!(!info.capabilities.supports_exec);
    assert!(!info.capabilities.supports_apply_patch);
    assert!(info.supports_image_read);
    assert_eq!(
        info.supports_transcript_sink,
        cfg!(feature = "transcript-sink")
    );
}

#[tokio::test]
async fn daemon_startup_rejects_unusable_default_shell() {
    let root = tempfile::tempdir().unwrap();
    let mut config = startup_validation_config(root.path());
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
    let root = tempfile::tempdir().unwrap();
    let mut config = startup_validation_config(root.path());
    config.pty = PtyMode::Conpty;
    config.default_shell = Some("/bin/sh".to_string());

    let err =
        remote_exec_daemon::run_until(config.into_validated().unwrap(), std::future::ready(()))
            .await
            .unwrap_err();

    assert!(err.to_string().contains("conpty"));
}

#[tokio::test]
async fn extra_config_fixture_owns_and_removes_its_state_directory() {
    let mut fixture =
        support::spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, "allow_exec = false\n")
            .await;
    let root = fixture._tempdir.path().to_path_buf();
    let text = std::fs::read_to_string(root.join("daemon.toml")).unwrap();
    let options: toml::Table = toml::from_str(&text).unwrap();
    for (name, path) in [
        ("state_dir", options["state_dir"].as_str().unwrap()),
        (
            "exec_replay.dir",
            options["exec_replay"]["dir"].as_str().unwrap(),
        ),
        (
            "exec_output.dir",
            options["exec_output"]["dir"].as_str().unwrap(),
        ),
    ] {
        assert!(
            std::path::Path::new(path).starts_with(&root),
            "{name}: {path}"
        );
    }
    assert!(root.join("daemon-state/state.lck").is_file());
    fixture.shutdown().await;
    drop(fixture);
    assert!(
        !root.exists(),
        "the fixture must own all generated filesystem state"
    );
}

#[tokio::test]
async fn extra_config_fixture_preserves_an_explicit_state_directory() {
    let explicit = tempfile::tempdir().unwrap();
    let path = explicit.path().join("chosen-state");
    let mut fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        &format!(
            "state_dir = {}\n",
            support::test_helpers::toml_string(&path.display().to_string())
        ),
    )
    .await;
    assert!(path.join("state.lck").is_file());
    fixture.shutdown().await;
}
