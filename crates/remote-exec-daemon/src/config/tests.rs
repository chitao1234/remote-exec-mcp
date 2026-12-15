use std::path::Path;

use super::{
    DaemonConfig, DaemonTransport, ValidatedDaemonConfig, YieldTimeConfig, YieldTimeOperation,
};

fn neutral_toml_path(path: &Path) -> toml::Value {
    toml::Value::String(path.display().to_string())
}

fn neutral_workdir(dir: &tempfile::TempDir) -> toml::Value {
    neutral_toml_path(dir.path())
}

fn http_config(workdir: toml::Value, extra: &str) -> String {
    format!(
        r#"
target = "builder-a"
listen = "127.0.0.1:8080"
default_workdir = {workdir}
transport = "http"
{extra}"#
    )
}

async fn load_config(
    dir: &tempfile::TempDir,
    text: impl AsRef<str>,
) -> anyhow::Result<ValidatedDaemonConfig> {
    let config_path = dir.path().join("daemon.toml");
    tokio::fs::write(&config_path, text.as_ref()).await?;
    DaemonConfig::load(&config_path).await
}

async fn load_http_config_with_extra(
    dir: &tempfile::TempDir,
    extra: &str,
) -> anyhow::Result<ValidatedDaemonConfig> {
    load_config(dir, http_config(neutral_workdir(dir), extra)).await
}

async fn load_config_error(dir: &tempfile::TempDir, text: impl AsRef<str>) -> String {
    load_config(dir, text).await.unwrap_err().to_string()
}

async fn load_http_config_error(dir: &tempfile::TempDir, extra: &str) -> String {
    load_http_config_with_extra(dir, extra)
        .await
        .unwrap_err()
        .to_string()
}

#[tokio::test]
async fn bundled_daemon_example_loads_with_its_documented_tls_transport() {
    let dir = tempfile::tempdir().unwrap();
    let mut example: toml::Value =
        toml::from_str(include_str!("../../../../configs/daemon.example.toml")).unwrap();
    example["default_workdir"] = neutral_workdir(&dir);
    // load may persist an identity, so it must only see this temporary copy.
    let result = load_config(&dir, toml::to_string(&example).unwrap()).await;
    #[cfg(feature = "tls")]
    {
        let config = result.expect("the maintained daemon example should validate");
        assert!(matches!(config.transport, DaemonTransport::Tls));
        assert!(matches!(
            config.connection_mode,
            super::DaemonConnectionMode::Listen
        ));
        let tls = config
            .tls
            .as_ref()
            .expect("the example supplies mTLS credentials");
        assert!(!tls.cert_pem.as_os_str().is_empty());
        assert!(!tls.key_pem.as_os_str().is_empty());
        assert!(!tls.ca_pem.as_os_str().is_empty());
    }
    #[cfg(not(feature = "tls"))]
    assert!(
        result
            .unwrap_err()
            .to_string()
            .contains(crate::tls::FEATURE_REQUIRED_MESSAGE),
        "the mTLS example requires a TLS-enabled daemon build"
    );
}

#[tokio::test]
async fn daemon_id_is_optional_and_must_be_canonical_uuid_when_configured() {
    let dir = tempfile::tempdir().unwrap();
    let id = "00000000-0000-4000-8000-0000000000a1";
    let config = load_http_config_with_extra(&dir, &format!("daemon_id = \"{id}\"\n"))
        .await
        .unwrap();
    assert_eq!(config.daemon_id.as_deref(), Some(id));

    let malformed = load_http_config_error(&dir, "daemon_id = \"daemon-a\"\n").await;
    assert!(malformed.contains("daemon_id must be a lowercase, hyphenated UUID"));
    let noncanonical = load_http_config_error(
        &dir,
        "daemon_id = \"00000000-0000-4000-8000-0000000000A1\"\n",
    )
    .await;
    assert!(noncanonical.contains("daemon_id must be a lowercase, hyphenated UUID"));

    let generated = load_http_config_with_extra(&dir, "daemon_id = \"\"\n")
        .await
        .unwrap();
    assert!(
        generated
            .daemon_id
            .as_deref()
            .is_some_and(|id| !id.is_empty())
    );
}

#[tokio::test]
async fn connection_admission_has_a_positive_local_limit() {
    let dir = tempfile::tempdir().unwrap();
    assert_eq!(
        load_http_config_with_extra(&dir, "")
            .await
            .unwrap()
            .max_connections,
        256
    );
    assert_eq!(
        load_http_config_with_extra(&dir, "max_connections = 1\n")
            .await
            .unwrap()
            .max_connections,
        1
    );
    assert!(
        load_http_config_error(&dir, "max_connections = 0\n")
            .await
            .contains("max_connections must be greater than zero")
    );
}

#[tokio::test]
async fn disconnected_retention_is_independent_of_native_liveness() {
    let dir = tempfile::tempdir().unwrap();
    let defaults = load_http_config_with_extra(&dir, "").await.unwrap();
    assert_eq!(defaults.broker_disconnect_ttl_seconds, 3600);
    let tuned = load_http_config_with_extra(&dir,
        "broker_disconnect_ttl_seconds = 7200\n[liveness]\ninterval_ms = 25\ntimeout_ms = 40\nmissed_pongs = 2\n"
    ).await.unwrap();
    assert_eq!(tuned.broker_disconnect_ttl_seconds, 7200);
    assert_eq!(tuned.liveness.interval_ms, 25);
    assert!(
        load_http_config_error(&dir, "broker_disconnect_ttl_seconds = 0\n")
            .await
            .contains("broker_disconnect_ttl_seconds")
    );
    assert!(
        load_http_config_error(&dir, "[liveness]\ntimeout_ms = 0\n")
            .await
            .contains("liveness.timeout_ms")
    );
}

#[tokio::test]
async fn load_accepts_http_transport_without_tls_block() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(&dir, "").await.unwrap();
    assert!(matches!(config.transport, DaemonTransport::Http));
    assert!(config.tls.is_none());
    assert_eq!(config.yield_time, YieldTimeConfig::default());
    assert_eq!(
        config.max_open_sessions,
        remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS
    );
    assert!(config.allow_exec);
    assert!(config.allow_apply_patch);
    assert!(!config.experimental_apply_patch_target_encoding_autodetect);
}

#[tokio::test]
async fn reverse_alternative_addresses_keep_identity_optional() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(
        &dir,
        r#"connection_mode = "reverse"
[reverse]
broker_addr = "broker.example.com:9555"
alternative_addresses = ["broker-vpn.example.com:9555", "[2001:db8::20]:9555"]
transport = "http"
allow_insecure_http = true
"#,
    )
    .await
    .unwrap();
    assert!(config.expected_broker_id.is_none());
    let reverse = config.reverse.as_ref().unwrap();
    assert_eq!(reverse.alternative_addresses.len(), 2);
    assert_eq!(reverse.connect_timeout_ms, 5_000);
}

#[tokio::test]
async fn reverse_alternative_addresses_reject_invalid_host_port() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_http_config_error(
        &dir,
        r#"connection_mode = "reverse"
[reverse]
broker_addr = "broker.example.com:9555"
alternative_addresses = ["https://broker-vpn.example.com:9555"]
transport = "http"
allow_insecure_http = true
"#,
    )
    .await;
    assert!(err.contains("host:port"), "{err}");
}

#[tokio::test]
async fn load_accepts_disabling_exec_and_apply_patch_independently() {
    let dir = tempfile::tempdir().unwrap();
    let config =
        load_http_config_with_extra(&dir, "allow_exec = false\nallow_apply_patch = false\n")
            .await
            .unwrap();

    assert!(!config.allow_exec);
    assert!(!config.allow_apply_patch);
    let host = remote_exec_host::HostRuntimeConfig::from(config.as_ref());
    assert!(!host.allow_exec);
    assert!(!host.allow_apply_patch);
}

#[tokio::test]
async fn load_accepts_max_open_sessions_override() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(&dir, "max_open_sessions = 7\n")
        .await
        .unwrap();
    assert_eq!(config.max_open_sessions, 7);
    assert_eq!(
        remote_exec_host::HostRuntimeConfig::from(config.as_ref()).max_open_sessions,
        7
    );
}

#[tokio::test]
async fn load_rejects_zero_max_open_sessions() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_http_config_error(&dir, "max_open_sessions = 0\n").await;
    assert!(
        err.contains("max_open_sessions must be greater than zero"),
        "unexpected error: {err}"
    );
}

#[cfg(windows)]
#[tokio::test]
async fn load_accepts_windows_posix_root() {
    let dir = tempfile::tempdir().unwrap();
    let synthetic_root = dir.path().join("msys64");
    let config = load_config(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:8080"
default_workdir = {}
windows_posix_root = {}
transport = "http"
"#,
            neutral_workdir(&dir),
            neutral_toml_path(&synthetic_root)
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.windows_posix_root, Some(synthetic_root));
}

#[cfg(windows)]
#[tokio::test]
async fn load_normalizes_default_workdir_through_windows_posix_root() {
    let dir = tempfile::tempdir().unwrap();
    let synthetic_root = dir.path().join("msys64");
    let posix_workdir_name = "tmp";
    let posix_workdir = format!("/{posix_workdir_name}");
    std::fs::create_dir_all(synthetic_root.join(posix_workdir_name)).unwrap();
    let (drive, tail) = synthetic_root.to_str().unwrap().split_once(':').unwrap();
    let root_alias = format!("/{drive}{}", tail.replace('\\', "/"));
    let config = load_config(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:8080"
default_workdir = "{posix_workdir}"
windows_posix_root = {}
transport = "http"
"#,
            neutral_toml_path(Path::new(&root_alias))
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.windows_posix_root.as_ref(), Some(&synthetic_root));
    assert_eq!(
        config.default_workdir,
        synthetic_root.join(posix_workdir_name)
    );
}

#[tokio::test]
async fn load_rejects_default_tls_transport_without_tls_block() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config_error(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:9443"
default_workdir = {}
"#,
            neutral_workdir(&dir)
        ),
    )
    .await;
    if cfg!(feature = "tls") {
        assert!(
            err.contains("tls config is required when transport = \"tls\""),
            "unexpected error: {err}"
        );
    } else {
        assert!(
            err.contains(crate::tls::FEATURE_REQUIRED_MESSAGE),
            "unexpected error: {err}"
        );
    }
}

#[tokio::test]
async fn load_rejects_missing_default_workdir() {
    let dir = tempfile::tempdir().unwrap();
    let missing_workdir = dir.path().join("missing-workdir");
    let err = load_config_error(&dir, http_config(neutral_toml_path(&missing_workdir), "")).await;
    assert!(
        err.contains("default_workdir") && err.contains("does not exist"),
        "unexpected error: {err}"
    );
}

#[test]
fn yield_time_defaults_preserve_existing_behavior() {
    let config = YieldTimeConfig::default();

    assert_eq!(
        config.resolve_ms(YieldTimeOperation::ExecCommand, None),
        10_000
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::ExecCommand, Some(1)),
        250
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::ExecCommand, Some(400_000)),
        300_000
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::WriteStdinPoll, None),
        5_000
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::WriteStdinPoll, Some(1)),
        5_000
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::WriteStdinPoll, Some(400_000)),
        300_000
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::WriteStdinInput, None),
        250
    );
    assert_eq!(
        config.resolve_ms(YieldTimeOperation::WriteStdinInput, Some(100_000)),
        100_000
    );
}

#[tokio::test]
async fn load_merges_partial_yield_time_overrides() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:8080"
default_workdir = {}
transport = "http"

[yield_time.exec_command]
max_ms = 60000

[yield_time.write_stdin_poll]
default_ms = 12000
"#,
            neutral_workdir(&dir)
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.yield_time.exec_command.default_ms, 10_000);
    assert_eq!(config.yield_time.exec_command.min_ms, 250);
    assert_eq!(config.yield_time.exec_command.max_ms, 60_000);
    assert_eq!(config.yield_time.write_stdin_poll.default_ms, 12_000);
    assert_eq!(config.yield_time.write_stdin_poll.min_ms, 5_000);
    assert_eq!(config.yield_time.write_stdin_poll.max_ms, 300_000);
    assert_eq!(config.yield_time.write_stdin_input.default_ms, 250);
}

#[tokio::test]
async fn load_accepts_port_forward_connect_timeout_override() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(
        &dir,
        r#"
[port_forward_limits]
connect_timeout_ms = 7000
"#,
    )
    .await
    .unwrap();
    assert_eq!(config.port_forward_limits.connect_timeout_ms, 7_000);
}

#[tokio::test]
async fn load_rejects_zero_port_forward_limits() {
    let dir = tempfile::tempdir().unwrap();
    for setting in [
        "connect_timeout_ms",
        "max_udp_binds",
        "max_active_tcp_streams",
    ] {
        let err =
            load_http_config_error(&dir, &format!("[port_forward_limits]\n{setting} = 0\n")).await;
        assert!(
            err.contains(&format!(
                "port_forward_limits.{setting} must be greater than zero"
            )),
            "unexpected error: {err}"
        );
    }
}

#[tokio::test]
async fn load_rejects_invalid_transfer_limit_bounds() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_http_config_error(
        &dir,
        r#"
[transfer_limits]
max_archive_bytes = 8
max_entry_bytes = 16
"#,
    )
    .await;
    assert!(
        err.contains(
            "transfer_limits.max_entry_bytes must be less than or equal to transfer_limits.max_archive_bytes"
        ),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_rejects_invalid_yield_time_bounds() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_http_config_error(
        &dir,
        r#"
[yield_time.exec_command]
default_ms = 100
min_ms = 200
"#,
    )
    .await;
    assert!(
        err.contains("yield_time.exec_command.default_ms must be between"),
        "unexpected error: {err}"
    );
}

#[cfg(feature = "tls")]
#[tokio::test]
async fn load_accepts_tls_transport_with_pinned_client_cert() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("daemon.toml");
    let daemon_cert = dir.path().join("daemon.pem");
    let daemon_key = dir.path().join("daemon.key");
    let ca_cert = dir.path().join("ca.pem");
    let broker_cert = dir.path().join("broker.pem");
    tokio::fs::write(
        &config_path,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:9443"
default_workdir = {}

[tls]
cert_pem = {}
key_pem = {}
ca_pem = {}
pinned_client_cert_pem = {}
"#,
            neutral_workdir(&dir),
            neutral_toml_path(&daemon_cert),
            neutral_toml_path(&daemon_key),
            neutral_toml_path(&ca_cert),
            neutral_toml_path(&broker_cert)
        ),
    )
    .await
    .unwrap();

    let config = DaemonConfig::load(&config_path).await.unwrap();
    assert_eq!(
        config
            .tls
            .as_ref()
            .and_then(|tls| tls.pinned_client_cert_pem.as_ref()),
        Some(&broker_cert)
    );
}

#[tokio::test]
async fn load_accepts_experimental_apply_patch_target_encoding_autodetect() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(
        &dir,
        "experimental_apply_patch_target_encoding_autodetect = true\n",
    )
    .await
    .unwrap();
    assert!(config.experimental_apply_patch_target_encoding_autodetect);
}

#[tokio::test]
async fn load_rejects_pinned_client_cert_for_http_transport() {
    let dir = tempfile::tempdir().unwrap();
    let daemon_cert = dir.path().join("daemon.pem");
    let daemon_key = dir.path().join("daemon.key");
    let ca_cert = dir.path().join("ca.pem");
    let broker_cert = dir.path().join("broker.pem");
    let err = load_config_error(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:8080"
default_workdir = {}
transport = "http"

[tls]
cert_pem = {}
key_pem = {}
ca_pem = {}
pinned_client_cert_pem = {}
"#,
            neutral_workdir(&dir),
            neutral_toml_path(&daemon_cert),
            neutral_toml_path(&daemon_key),
            neutral_toml_path(&ca_cert),
            neutral_toml_path(&broker_cert)
        ),
    )
    .await;
    assert!(
        err.contains("pinned_client_cert_pem requires transport = \"tls\""),
        "unexpected error: {err}"
    );
}

#[cfg(not(feature = "tls"))]
#[tokio::test]
async fn load_rejects_explicit_tls_transport_when_tls_feature_disabled() {
    let dir = tempfile::tempdir().unwrap();
    let daemon_cert = dir.path().join("daemon.pem");
    let daemon_key = dir.path().join("daemon.key");
    let ca_cert = dir.path().join("ca.pem");
    let err = load_config_error(
        &dir,
        format!(
            r#"
target = "builder-a"
listen = "127.0.0.1:9443"
default_workdir = {}
transport = "tls"

[tls]
cert_pem = {}
key_pem = {}
ca_pem = {}
"#,
            neutral_workdir(&dir),
            neutral_toml_path(&daemon_cert),
            neutral_toml_path(&daemon_key),
            neutral_toml_path(&ca_cert)
        ),
    )
    .await;
    assert!(
        err.contains(crate::tls::FEATURE_REQUIRED_MESSAGE),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn exec_replay_defaults_bound_the_store() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(&dir, "").await.unwrap();
    let replay = &config.exec_replay;
    assert_eq!(
        replay.window_bytes,
        remote_exec_host::config::DEFAULT_EXEC_REPLAY_WINDOW_BYTES
    );
    assert_eq!(
        replay.total_bytes,
        remote_exec_host::config::DEFAULT_EXEC_REPLAY_TOTAL_BYTES
    );
    assert!(!replay.dir.as_os_str().is_empty());
    let required = replay.window_bytes * config.max_open_sessions as u64;
    assert!(required <= replay.total_bytes);
}

#[tokio::test]
async fn exec_replay_accepts_explicit_bounds() {
    let dir = tempfile::tempdir().unwrap();
    let replay_dir = dir.path().join("replay");
    let config = load_http_config_with_extra(
        &dir,
        &format!(
            "max_open_sessions = 2\n[exec_replay]\ndir = {dir}\nwindow_bytes = 1024\ntotal_bytes = 4096\n",
            dir = neutral_toml_path(&replay_dir)
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.exec_replay.dir, replay_dir);
    assert_eq!(config.exec_replay.window_bytes, 1024);
    assert_eq!(config.exec_replay.total_bytes, 4096);
}

#[tokio::test]
async fn memory_exec_replay_requires_the_daemon_output_sink_to_be_disabled() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(
        &dir,
        "max_open_sessions = 2\n[exec_replay]\nstorage = \"memory\"\ntotal_bytes = 524288\n[exec_output]\nenabled = false\n",
    )
    .await
    .unwrap();
    assert_eq!(
        config.exec_replay.storage,
        remote_exec_host::ExecReplayStorage::Memory
    );
    assert!(!config.exec_output.enabled);
    assert_eq!(
        config.exec_replay.window_bytes,
        remote_exec_host::config::DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES
    );

    let error = load_http_config_error(
        &dir,
        "[exec_replay]\nstorage = \"memory\"\n[exec_output]\nenabled = true\n",
    )
    .await;
    assert!(
        error.contains(if cfg!(feature = "transcript-sink") {
            "requires exec_output.enabled = false"
        } else {
            "requires a daemon built with the transcript-sink feature"
        }),
        "{error}"
    );
}

#[tokio::test]
async fn exec_replay_rejects_an_oversubscribed_store() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(
        &dir,
        "[exec_replay]\nwindow_bytes = 1024\ntotal_bytes = 2048\n",
    )
    .await;
    assert!(
        error.contains("exec_replay.window_bytes * max_open_sessions"),
        "{error}"
    );
}

#[tokio::test]
async fn exec_replay_rejects_a_zero_window() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(&dir, "[exec_replay]\nwindow_bytes = 0\n").await;
    assert!(error.contains("exec_replay.window_bytes"), "{error}");
}

#[tokio::test]
async fn exec_output_defaults_bound_the_store() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(&dir, "").await.unwrap();
    assert_eq!(
        config.exec_output.per_session_bytes,
        remote_exec_host::config::DEFAULT_TRANSCRIPT_PER_SESSION_BYTES
    );
    assert_eq!(
        config.exec_output.max_entries,
        remote_exec_host::config::DEFAULT_TRANSCRIPT_MAX_ENTRIES
    );
    assert_eq!(
        config.exec_output.total_bytes,
        remote_exec_host::config::DEFAULT_TRANSCRIPT_TOTAL_BYTES
    );
    config.exec_output.validate().unwrap();
}

#[tokio::test]
async fn exec_output_accepts_independent_soft_thresholds() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(
        &dir,
        "[exec_output]\nper_session_bytes = 1024\nmax_entries = 64\ntotal_bytes = 1024\n",
    )
    .await
    .unwrap();
    assert_eq!(config.exec_output.per_session_bytes, 1024);
    assert_eq!(config.exec_output.max_entries, 64);
    assert_eq!(config.exec_output.total_bytes, 1024);
}

#[tokio::test]
async fn request_timeout_defaults_and_accepts_an_override() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_http_config_with_extra(&dir, "").await.unwrap();
    assert_eq!(
        config.request_timeout_ms,
        crate::config::DEFAULT_REQUEST_TIMEOUT_MS
    );

    let config = load_http_config_with_extra(&dir, "request_timeout_ms = 12345\n")
        .await
        .unwrap();
    assert_eq!(config.request_timeout_ms, 12345);
}

#[tokio::test]
async fn request_timeout_rejects_zero() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(&dir, "request_timeout_ms = 0\n").await;
    assert!(
        error.contains("request_timeout_ms must be greater than zero"),
        "{error}"
    );
}

#[tokio::test]
async fn generated_daemon_id_is_written_once_and_reused() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("daemon.toml");
    tokio::fs::write(&path, http_config(neutral_workdir(&dir), ""))
        .await
        .unwrap();
    let config = DaemonConfig::load(&path).await.unwrap();
    let first = config.daemon_id.clone().unwrap();
    let reloaded = DaemonConfig::load(&path).await.unwrap();
    assert_eq!(reloaded.daemon_id, Some(first.clone()));
    assert!(reloaded.state_dir().ends_with(&first));
}

#[tokio::test]
async fn separate_configs_keep_distinct_identities_with_one_directory_lock() {
    let dir = tempfile::tempdir().unwrap();
    let first_path = dir.path().join("first.cfg");
    let second_path = dir.path().join("second.cfg");
    for path in [&first_path, &second_path] {
        std::fs::write(path, http_config(neutral_workdir(&dir), "")).unwrap();
    }
    // This test uses one executor thread: waiting for the shared file lock
    // cannot stop the config that owns it from finishing its asynchronous read.
    let (first, second) = tokio::join!(
        DaemonConfig::load(&first_path),
        DaemonConfig::load(&second_path)
    );
    let (first, second) = (first.unwrap(), second.unwrap());
    assert_ne!(first.daemon_id, second.daemon_id);
    assert_eq!(
        DaemonConfig::load(&first_path).await.unwrap().daemon_id,
        first.daemon_id
    );
    assert_eq!(
        DaemonConfig::load(&second_path).await.unwrap().daemon_id,
        second.daemon_id
    );
    assert!(dir.path().join("identity.lck").is_file());
    assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 3);
}

#[tokio::test]
async fn reserved_identity_lock_config_name_is_rejected_without_changing_the_file() {
    let dir = tempfile::tempdir().unwrap();
    let text = http_config(neutral_workdir(&dir), "");
    for name in ["identity.lck", "IDENTITY.LCK"] {
        let path = dir.path().join(name);
        std::fs::write(&path, &text).unwrap();
        let error = DaemonConfig::load(&path).await.unwrap_err();
        assert!(error.to_string().contains("reserved"), "{error}");
        assert_eq!(std::fs::read_to_string(path).unwrap(), text);
    }
}

#[tokio::test]
async fn generated_daemon_id_preserves_config_bytes_and_line_endings() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("daemon.toml");
    let body = http_config(neutral_workdir(&dir), "")
        .trim_start_matches('\n')
        .replace('\n', "\r\n");
    for empty in [false, true] {
        let root = if empty {
            "\"daemon_id\" = '' # keep\r\n"
        } else {
            ""
        };
        let text = format!(
            "# header\r\n{root}{body}[extra]\r\ndaemon_id = 'nested'\ncontent = '''\r\nkeep\r\n'''"
        );
        std::fs::write(&path, &text).unwrap();
        let config = DaemonConfig::load(&path).await.unwrap();
        let id = config.daemon_id.as_deref().unwrap();
        let expected = if empty {
            text.replacen("''", &format!("\"{id}\""), 1)
        } else {
            text.replacen(
                "# header\r\n",
                &format!("# header\r\ndaemon_id = \"{id}\"\r\n"),
                1,
            )
        };
        assert_eq!(std::fs::read_to_string(&path).unwrap(), expected);
        let reloaded = DaemonConfig::load(&path).await.unwrap();
        assert_eq!(reloaded.daemon_id, config.daemon_id);
        assert_eq!(std::fs::read_to_string(&path).unwrap(), expected);
    }
}

#[tokio::test]
async fn empty_allowed_brokers_is_rejected() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(&dir, "allowed_brokers = []\n").await;
    assert!(
        error.contains("allowed_brokers must not be empty"),
        "{error}"
    );
}

#[tokio::test]
async fn allowed_brokers_entries_must_be_uuids() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(&dir, "allowed_brokers = [\"not-a-uuid\"]\n").await;
    assert!(
        error.contains("allowed_brokers entries must be a lowercase, hyphenated UUID"),
        "{error}"
    );
    let error = load_http_config_error(
        &dir,
        "allowed_brokers = [\"00000000-0000-4000-8000-0000000000A1\"]\n",
    )
    .await;
    assert!(
        error.contains("allowed_brokers entries must be a lowercase, hyphenated UUID"),
        "{error}"
    );
}

#[tokio::test]
async fn expected_broker_id_must_be_a_canonical_uuid() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(&dir, "expected_broker_id = \"broker-a\"\n").await;
    assert!(error.contains("expected_broker_id must be a lowercase, hyphenated UUID"));
}

#[tokio::test]
async fn empty_state_dir_is_treated_as_unset() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("daemon.toml");
    tokio::fs::write(
        &path,
        http_config(neutral_workdir(&dir), "state_dir = \"\"\n"),
    )
    .await
    .unwrap();
    let config = DaemonConfig::load(&path).await.unwrap();
    assert!(!config.state_dir().as_os_str().is_empty());
    assert!(
        config
            .state_dir()
            .ends_with(config.daemon_id.as_deref().unwrap())
    );
}

#[tokio::test]
async fn generated_daemon_id_handles_no_trailing_newline_and_nested_keys() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("daemon.toml");
    let text = format!(
        "{}\n[extra]\ndaemon_id = \"nested-value\"",
        http_config(neutral_workdir(&dir), "")
    );
    tokio::fs::write(&path, text).await.unwrap();
    let first = DaemonConfig::load(&path).await.unwrap();
    let written: toml::Value =
        toml::from_str(&tokio::fs::read_to_string(&path).await.unwrap()).unwrap();
    assert_eq!(written["daemon_id"].as_str(), first.daemon_id.as_deref());
    assert_eq!(written["extra"]["daemon_id"].as_str(), Some("nested-value"));
    let second = DaemonConfig::load(&path).await.unwrap();
    assert_eq!(first.daemon_id, second.daemon_id);
}

#[cfg(feature = "tls")]
#[tokio::test]
async fn certificate_identity_is_persisted_once_and_survives_a_plaintext_transition() {
    let dir = tempfile::tempdir().unwrap();
    let certs = remote_exec_test_support::certs::write_test_certs(dir.path());
    let config = format!(
        "target = \"different-display-name\"\ndefault_workdir = {}\ntransport = \"tls\"\n[tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\n",
        neutral_workdir(&dir),
        neutral_toml_path(&certs.daemon_cert),
        neutral_toml_path(&certs.daemon_key),
        neutral_toml_path(&certs.ca_cert),
    );
    let first = load_config(&dir, config).await.unwrap();
    assert_eq!(
        first.daemon_id.as_deref(),
        Some("00000000-0000-4000-8000-0000000000b1")
    );
    let path = dir.path().join("daemon.toml");
    let mut persisted: toml::Value =
        toml::from_str(&std::fs::read_to_string(&path).unwrap()).unwrap();
    assert_eq!(persisted["daemon_id"].as_str(), first.daemon_id.as_deref());
    persisted["transport"] = toml::Value::String("http".into());
    persisted.as_table_mut().unwrap().remove("tls");
    std::fs::write(&path, toml::to_string(&persisted).unwrap()).unwrap();
    let second = DaemonConfig::load(&path).await.unwrap();
    assert_eq!(first.daemon_id, second.daemon_id);
}

#[tokio::test]
async fn reverse_route_must_be_nonempty_and_plaintext_rejects_tls_settings() {
    let dir = tempfile::tempdir().unwrap();
    let prefix = "connection_mode = \"reverse\"\n[reverse]\nbroker_addr = \"127.0.0.1:9555\"\ntransport = \"http\"\nallow_insecure_http = true\n";
    let config = load_http_config_with_extra(&dir, &format!("{prefix}route = \"build-linux\"\n"))
        .await
        .unwrap();
    assert_eq!(
        config.reverse.as_ref().unwrap().route.as_deref(),
        Some("build-linux")
    );
    let error = load_http_config_error(&dir, &format!("{prefix}route = \" \"\n")).await;
    assert!(error.contains("reverse.route must not be empty"), "{error}");
    let error = load_http_config_error(&dir, &format!("{prefix}[reverse.tls]\ncert_pem = \"unused\"\nkey_pem = \"unused\"\nca_pem = \"unused\"\n")).await;
    assert!(
        error.contains("reverse.tls requires reverse.transport"),
        "{error}"
    );
}

#[tokio::test]
async fn plaintext_listener_rejects_ignored_tls_credentials() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_http_config_error(
        &dir,
        "[tls]\ncert_pem = \"unused\"\nkey_pem = \"unused\"\nca_pem = \"unused\"\n",
    )
    .await;
    assert!(error.contains("tls config requires transport"), "{error}");
}

#[cfg(feature = "tls")]
#[tokio::test]
async fn invalid_provisioned_certificate_does_not_persist_a_random_identity() {
    let dir = tempfile::tempdir().unwrap();
    let certificate = dir.path().join("invalid.pem");
    std::fs::write(&certificate, "not a certificate").unwrap();
    let config = format!(
        "target = \"builder-a\"\ndefault_workdir = {}\ntransport = \"tls\"\n[tls]\ncert_pem = {}\nkey_pem = \"unused\"\nca_pem = \"unused\"\n",
        neutral_workdir(&dir),
        neutral_toml_path(&certificate),
    );
    let path = dir.path().join("daemon.toml");
    std::fs::write(&path, &config).unwrap();
    let error = DaemonConfig::load(&path).await.unwrap_err();
    assert!(
        error.to_string().contains("certificate chain is empty"),
        "{error:#}"
    );
    assert_eq!(std::fs::read_to_string(&path).unwrap(), config);
}
