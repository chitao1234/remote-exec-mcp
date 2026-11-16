use remote_exec_daemon::config::{DaemonConfig, DaemonTransport, ProcessEnvironment, PtyMode};

use super::super::certs::{write_test_certs, write_test_certs_for_spec};
use super::super::fixture::{DaemonFixture, TlsClientConfig};

#[allow(dead_code, reason = "Shared across daemon integration test crates")]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PinnedClientCert {
    MatchingBrokerLeaf,
    MismatchedDaemonLeaf,
}

async fn spawn_daemon_with_tls_pty_mode(
    target: &str,
    pty: PtyMode,
    process_environment: ProcessEnvironment,
) -> DaemonFixture {
    super::install_test_crypto_provider();

    let tempdir = tempfile::tempdir().unwrap();
    let certs = write_test_certs(tempdir.path(), target);
    let (listener, addr) = super::bind_test_listener();
    let workdir = tempdir.path().join("workdir");
    std::fs::create_dir_all(&workdir).unwrap();
    let config = DaemonConfig {
        target: target.to_string(),
        daemon_id: None,
        state_dir: Some(
            std::env::temp_dir().join(format!("remote-exec-daemon-state-{}", uuid::Uuid::new_v4())),
        ),
        source_path: None,
        allowed_brokers: None,
        expected_broker_id: None,
        max_sessions_per_broker: 64,
        max_forward_streams_per_broker: 256,
        max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
        listen: addr,
        connection_mode: remote_exec_daemon::config::DaemonConnectionMode::Listen,
        reverse: None,
        default_workdir: workdir.clone(),
        windows_posix_root: None,
        transport: DaemonTransport::Tls,
        sandbox: None,
        enable_transfer_compression: true,
        transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
        max_open_sessions: remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
        allow_exec: true,
        allow_apply_patch: true,
        allow_login_shell: true,
        pty,
        default_shell: None,
        yield_time: remote_exec_daemon::config::YieldTimeConfig::default(),
        exec_replay: remote_exec_host::ExecReplayConfig {
            dir: tempdir.path().join("exec-replay"),
            ..Default::default()
        },
        exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
            dir: tempdir.path().join("transcripts"),
            ..Default::default()
        },
        request_timeout_ms: remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
        liveness: Default::default(),
        broker_disconnect_ttl_seconds: 3600,
        max_connections: 256,
        port_forward_limits: remote_exec_daemon::config::HostPortForwardLimits::default(),
        experimental_apply_patch_target_encoding_autodetect: false,
        process_environment,
        tls: Some(remote_exec_daemon::config::TlsConfig {
            cert_pem: certs.daemon_cert.clone(),
            key_pem: certs.daemon_key.clone(),
            ca_pem: certs.ca_cert.clone(),
            pinned_client_cert_pem: None,
        }),
    };

    let (shutdown, server_thread) = super::spawn_background_daemon(config, listener);
    let tls = TlsClientConfig::from_certs(&certs, "localhost");
    let startup = super::wait_until_ready(addr, Some(&tls), &server_thread).await;

    if startup == super::StartupWaitOutcome::Ready {
        return DaemonFixture::new(tempdir, addr, Some(tls), workdir, shutdown, server_thread);
    }

    let err = super::startup_failure_error(
        target,
        addr,
        "health endpoint",
        startup,
        shutdown,
        server_thread,
    );
    panic!("daemon test startup failed: {err:#}");
}

#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_daemon_over_tls(target: &str) -> DaemonFixture {
    spawn_daemon_with_tls_pty_mode(target, PtyMode::Auto, ProcessEnvironment::capture_current())
        .await
}

#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_daemon_with_pinned_client_cert(
    target: &str,
    pinned_client_cert: PinnedClientCert,
) -> DaemonFixture {
    super::install_test_crypto_provider();

    let tempdir = tempfile::tempdir().unwrap();
    let certs = write_test_certs(tempdir.path(), target);
    let (listener, addr) = super::bind_test_listener();
    let workdir = tempdir.path().join("workdir");
    std::fs::create_dir_all(&workdir).unwrap();
    let pinned_client_cert_pem = match pinned_client_cert {
        PinnedClientCert::MatchingBrokerLeaf => certs.client_cert.clone(),
        PinnedClientCert::MismatchedDaemonLeaf => certs.daemon_cert.clone(),
    };
    let config = DaemonConfig {
        target: target.to_string(),
        daemon_id: None,
        state_dir: Some(
            std::env::temp_dir().join(format!("remote-exec-daemon-state-{}", uuid::Uuid::new_v4())),
        ),
        source_path: None,
        allowed_brokers: None,
        expected_broker_id: None,
        max_sessions_per_broker: 64,
        max_forward_streams_per_broker: 256,
        max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
        listen: addr,
        connection_mode: remote_exec_daemon::config::DaemonConnectionMode::Listen,
        reverse: None,
        default_workdir: workdir.clone(),
        windows_posix_root: None,
        transport: DaemonTransport::Tls,
        sandbox: None,
        enable_transfer_compression: true,
        transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
        max_open_sessions: remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
        allow_exec: true,
        allow_apply_patch: true,
        allow_login_shell: true,
        pty: PtyMode::Auto,
        default_shell: None,
        yield_time: remote_exec_daemon::config::YieldTimeConfig::default(),
        exec_replay: remote_exec_host::ExecReplayConfig {
            dir: tempdir.path().join("exec-replay"),
            ..Default::default()
        },
        exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
            dir: tempdir.path().join("transcripts"),
            ..Default::default()
        },
        request_timeout_ms: remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
        liveness: Default::default(),
        broker_disconnect_ttl_seconds: 3600,
        max_connections: 256,
        port_forward_limits: remote_exec_daemon::config::HostPortForwardLimits::default(),
        experimental_apply_patch_target_encoding_autodetect: false,
        process_environment: ProcessEnvironment::capture_current(),
        tls: Some(remote_exec_daemon::config::TlsConfig {
            cert_pem: certs.daemon_cert.clone(),
            key_pem: certs.daemon_key.clone(),
            ca_pem: certs.ca_cert.clone(),
            pinned_client_cert_pem: Some(pinned_client_cert_pem),
        }),
    };

    let (shutdown, server_thread) = super::spawn_background_daemon(config, listener);
    let tls = TlsClientConfig::from_certs(&certs, "localhost");

    let startup = match pinned_client_cert {
        PinnedClientCert::MatchingBrokerLeaf => {
            super::wait_until_ready(addr, Some(&tls), &server_thread).await
        }
        PinnedClientCert::MismatchedDaemonLeaf => {
            super::wait_until_listener_ready(addr, &server_thread).await
        }
    };

    if startup == super::StartupWaitOutcome::Ready {
        return DaemonFixture::new(tempdir, addr, Some(tls), workdir, shutdown, server_thread);
    }

    let readiness_target = match pinned_client_cert {
        PinnedClientCert::MatchingBrokerLeaf => "health endpoint",
        PinnedClientCert::MismatchedDaemonLeaf => "listener",
    };
    let err = super::startup_failure_error(
        target,
        addr,
        readiness_target,
        startup,
        shutdown,
        server_thread,
    );
    panic!("daemon test startup failed: {err:#}");
}

#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_daemon_with_principals(
    target: &str,
    broker_id: &str,
    daemon_id: &str,
) -> DaemonFixture {
    super::install_test_crypto_provider();

    let tempdir = tempfile::tempdir().unwrap();
    let daemon_spec = remote_exec_pki::DaemonCertSpec {
        daemon_id: Some(daemon_id.to_string()),
        ..remote_exec_pki::DaemonCertSpec::localhost(target)
    };
    let spec = remote_exec_pki::DevInitSpec {
        broker_id: Some(broker_id.to_string()),
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![daemon_spec],
    };
    let certs = write_test_certs_for_spec(tempdir.path(), &spec);
    let (listener, addr) = super::bind_test_listener();
    let workdir = tempdir.path().join("workdir");
    std::fs::create_dir_all(&workdir).unwrap();
    let config = DaemonConfig {
        target: target.to_string(),
        daemon_id: Some(daemon_id.to_string()),
        state_dir: Some(tempdir.path().join("daemon-state")),
        source_path: None,
        allowed_brokers: Some(vec![broker_id.to_string()]),
        expected_broker_id: None,
        max_sessions_per_broker: 64,
        max_forward_streams_per_broker: 256,
        max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
        listen: addr,
        connection_mode: remote_exec_daemon::config::DaemonConnectionMode::Listen,
        reverse: None,
        default_workdir: workdir.clone(),
        windows_posix_root: None,
        transport: DaemonTransport::Tls,
        sandbox: None,
        enable_transfer_compression: true,
        transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
        max_open_sessions: remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
        allow_exec: true,
        allow_apply_patch: true,
        allow_login_shell: true,
        pty: PtyMode::Auto,
        default_shell: None,
        yield_time: remote_exec_daemon::config::YieldTimeConfig::default(),
        exec_replay: remote_exec_host::ExecReplayConfig {
            dir: tempdir.path().join("exec-replay"),
            ..Default::default()
        },
        exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
            dir: tempdir.path().join("transcripts"),
            ..Default::default()
        },
        request_timeout_ms: remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
        liveness: Default::default(),
        broker_disconnect_ttl_seconds: 3600,
        max_connections: 256,
        port_forward_limits: remote_exec_daemon::config::HostPortForwardLimits::default(),
        experimental_apply_patch_target_encoding_autodetect: false,
        process_environment: ProcessEnvironment::capture_current(),
        tls: Some(remote_exec_daemon::config::TlsConfig {
            cert_pem: certs.daemon_cert.clone(),
            key_pem: certs.daemon_key.clone(),
            ca_pem: certs.ca_cert.clone(),
            pinned_client_cert_pem: None,
        }),
    };

    let (shutdown, server_thread) = super::spawn_background_daemon(config, listener);
    let tls = TlsClientConfig::from_certs(&certs, "localhost");
    let startup = super::wait_until_ready_as(addr, Some(&tls), &server_thread, broker_id).await;
    if startup == super::StartupWaitOutcome::Ready {
        return DaemonFixture::new_with_broker_id(
            tempdir,
            addr,
            Some(tls),
            workdir,
            shutdown,
            server_thread,
            broker_id.to_string(),
        );
    }
    let err = super::startup_failure_error(
        target,
        addr,
        "health endpoint",
        startup,
        shutdown,
        server_thread,
    );
    panic!("daemon test startup failed: {err:#}");
}
