use std::collections::BTreeMap;
use std::time::{Duration, SystemTime};

use anyhow::Context;
use remote_exec_proto::rpc::TargetInfoResponse;
use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

use crate::{
    BrokerState, config,
    daemon_client::{DaemonClient, DaemonClientError},
    local,
    local::backend::LocalDaemonClient,
    port_forward,
    reverse_transport::ReverseTransportManager,
    session_store::SessionStore,
    state::{BrokerStateInit, TargetHealthRefreshIntervals},
    target::{TargetBackend, TargetHandle, ensure_expected_daemon_name},
};

pub async fn run(config: config::ValidatedBrokerConfig) -> anyhow::Result<()> {
    crate::install_crypto_provider()?;
    let mcp = config.mcp.clone();
    tracing::info!(
        configured_targets = config.targets.len(),
        local_target_enabled = config.local.is_some(),
        disable_structured_content = config.disable_structured_content,
        mcp_transport = mcp_transport_name(&mcp),
        "starting broker"
    );
    let state = build_state(config).await?;
    let target_refresh = PeriodicTargetRefreshTask::spawn(&state);
    tracing::info!(
        configured_targets = state.configured_target_count(),
        "broker ready"
    );
    let serve_result = crate::mcp_server::serve(state, &mcp).await;
    let refresh_result = target_refresh.shutdown().await;

    if let Err(err) = &refresh_result {
        if serve_result.is_err() {
            tracing::warn!(
                error = %err,
                "periodic target refresh task shutdown failed after broker serve error"
            );
        }
    }

    serve_result?;
    refresh_result
}

pub async fn build_state(config: config::ValidatedBrokerConfig) -> anyhow::Result<BrokerState> {
    let config = config.into_inner();
    let identity = crate::identity::BrokerIdentity::derive(&config.broker_id);
    let state_lock = std::sync::Arc::new(remote_exec_host::state_lock::StateLock::acquire(
        &config.state_dir(),
    )?);
    let host_sandbox = compile_host_sandbox(&config)?;
    let reverse_transport = ReverseTransportManager::start(&config, &identity.broker_id).await?;
    let mut targets = BTreeMap::new();

    insert_remote_targets(
        &config.targets,
        reverse_transport.as_ref(),
        &identity.broker_id,
        config.liveness,
        &mut targets,
    )
    .await?;
    insert_local_target(&config, &identity.local_daemon_id, &mut targets).await?;
    let exec_transcripts =
        crate::exec_transcripts::ExecTranscripts::open(config.exec_output.clone())
            .await
            .context("failed to open exec transcript store")?;
    let sessions = SessionStore::load(
        config.state_dir().join("sessions.json"),
        &identity.broker_id,
        config.max_exec_sessions,
    )
    .await
    .context("failed to load broker session state")?;

    let state = BrokerState::new(BrokerStateInit {
        enable_transfer_compression: config.enable_transfer_compression,
        transfer_limits: local_transfer_limits(&config),
        exec_transcripts: Some(exec_transcripts),
        local_endpoint: match &config.local {
            None => crate::state::LocalEndpoint::None,
            Some(config::LocalConfig::Embedded(_)) => crate::state::LocalEndpoint::Embedded,
            Some(config::LocalConfig::Remote(target)) => {
                crate::state::LocalEndpoint::Relay(target.clone())
            }
        },
        connection_rotate_after: (config.connection_rotate_after_ms > 0)
            .then(|| Duration::from_millis(config.connection_rotate_after_ms)),
        disable_structured_content: config.disable_structured_content,
        prepend_tool_names: config.prepend_tool_names,
        health_refresh_intervals: TargetHealthRefreshIntervals {
            healthy: config.health_refresh.healthy_interval(),
            unhealthy: config.health_refresh.unhealthy_interval(),
        },
        tools: config.tools,
        port_forward_limits: config.port_forward_limits,
        host_sandbox,
        host_filesystem: crate::state::BrokerHostFilesystemConfig::from_local_config(
            config.local.as_ref(),
        ),
        sessions,
        state_lock,
        port_forwards: port_forward::PortForwardStore::default(),
        targets,
        reverse_transport,
    });
    Ok(state)
}

fn compile_host_sandbox(
    config: &config::BrokerConfig,
) -> anyhow::Result<Option<remote_exec_host::sandbox::CompiledFilesystemSandbox>> {
    Ok(config
        .host_sandbox
        .as_ref()
        .map(remote_exec_host::sandbox::compile_filesystem_sandbox)
        .transpose()?)
}

async fn insert_local_target(
    config: &config::BrokerConfig,
    local_daemon_id: &str,
    targets: &mut BTreeMap<String, TargetHandle>,
) -> anyhow::Result<()> {
    if let Some(config::LocalConfig::Remote(target_name)) = &config.local {
        let target = targets
            .remove(target_name)
            .with_context(|| format!("local relay target `{target_name}` is not configured"))?;
        tracing::info!(
            target = local::TARGET_NAME,
            backing_target = %target_name,
            "enabled local relay target"
        );
        targets.insert(local::TARGET_NAME.to_string(), target);
        return Ok(());
    }

    let (client, exec_capable) = match &config.local {
        Some(config::LocalConfig::Embedded(local_config)) => (
            LocalDaemonClient::new(
                local_daemon_id,
                local_config,
                config.host_sandbox.clone(),
                config.enable_transfer_compression,
            )
            .await?,
            true,
        ),
        Some(config::LocalConfig::Remote(_)) => unreachable!("local relay handled above"),
        None => (
            LocalDaemonClient::new_with_capabilities(
                local_daemon_id,
                &default_local_target_config(config),
                config.host_sandbox.clone(),
                config.enable_transfer_compression,
                false,
                false,
            )
            .await?,
            false,
        ),
    };

    let mut info = client.target_info().await?;
    if !exec_capable {
        info.capabilities.supports_exec = false;
        info.capabilities.supports_apply_patch = false;
        info.capabilities.supports_pty = false;
        info.supports_image_read = false;
    }
    log_local_target_enabled(&info);
    targets.insert(
        local::TARGET_NAME.to_string(),
        TargetHandle::verified(
            TargetBackend::local(client),
            Some(local::TARGET_NAME.to_string()),
            Some(info.daemon_id.clone()),
            &info,
        ),
    );
    Ok(())
}

fn local_transfer_limits(
    config: &config::BrokerConfig,
) -> remote_exec_proto::transfer::TransferLimits {
    config
        .local
        .as_ref()
        .and_then(config::LocalConfig::embedded)
        .map(|local| local.transfer_limits)
        .unwrap_or_default()
}

fn default_local_target_config(_config: &config::BrokerConfig) -> config::LocalTargetConfig {
    config::LocalTargetConfig {
        default_workdir: std::env::current_dir().unwrap_or_else(|_| std::path::PathBuf::from(".")),
        windows_posix_root: None,
        allow_login_shell: false,
        pty: remote_exec_host::PtyMode::None,
        default_shell: None,
        yield_time: remote_exec_host::YieldTimeConfig::default(),
        exec_replay: remote_exec_host::ExecReplayConfig::default(),
        transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
        port_forward_limits: remote_exec_host::HostPortForwardLimits::default(),
        experimental_apply_patch_target_encoding_autodetect: false,
    }
}

async fn insert_remote_targets(
    target_configs: &BTreeMap<String, config::TargetConfig>,
    reverse_transport: Option<&ReverseTransportManager>,
    broker_id: &str,
    liveness: config::LivenessConfig,
    targets: &mut BTreeMap<String, TargetHandle>,
) -> anyhow::Result<()> {
    let probes = target_configs
        .iter()
        .map(|(name, target_config)| async move {
            (
                name.clone(),
                build_remote_target_handle(
                    name,
                    target_config,
                    reverse_transport,
                    broker_id,
                    liveness,
                )
                .await,
            )
        });

    for (name, handle) in futures_util::future::join_all(probes).await {
        let handle = handle?;
        targets.insert(name, handle);
    }
    Ok(())
}

async fn build_remote_target_handle(
    name: &str,
    target_config: &config::TargetConfig,
    reverse_transport: Option<&ReverseTransportManager>,
    broker_id: &str,
    liveness: config::LivenessConfig,
) -> anyhow::Result<TargetHandle> {
    let expected_name = target_config.expected_daemon_name.clone();
    let expected_id = target_config.expected_daemon_id.clone();
    let reverse_connection =
        reverse_transport.and_then(|transport| transport.target_connection(name));
    let client = DaemonClient::new(
        name.to_string(),
        target_config,
        reverse_connection,
        broker_id,
        liveness,
    )
    .await?;
    match tokio::time::timeout(
        target_config.timeouts.startup_probe_timeout(),
        client.target_info(),
    )
    .await
    {
        Err(_) => {
            let _ = client
                .recover_connection_after_timeout("startup identity probe")
                .await;
            log_remote_target_startup_probe_timeout(name, target_config);
            Ok(TargetHandle::unavailable(
                TargetBackend::remote(client),
                expected_name,
                expected_id,
            ))
        }
        Ok(Ok(info)) => {
            let identity_check = ensure_expected_daemon_name(
                name,
                target_config.expected_daemon_name.as_deref(),
                &info.target,
            )
            .and_then(|()| {
                crate::target::ensure_expected_daemon_id(
                    name,
                    target_config.expected_daemon_id.as_deref(),
                    &info.daemon_id,
                )
            });
            if let Err(error) = identity_check {
                tracing::error!(
                    target = %name,
                    %error,
                    "connected daemon failed target identity verification; reconnecting"
                );
                client.request_reconnect();
                return Ok(TargetHandle::unavailable(
                    TargetBackend::remote(client),
                    expected_name,
                    expected_id,
                ));
            }
            log_remote_target_available(name, target_config, &info);
            Ok(TargetHandle::verified(
                TargetBackend::remote(client),
                expected_name,
                expected_id,
                &info,
            ))
        }
        Ok(Err(DaemonClientError::Transport(err)))
        | Ok(Err(DaemonClientError::ConnectionRejected(err))) => {
            log_remote_target_unavailable(name, target_config, &err);
            Ok(TargetHandle::unavailable(
                TargetBackend::remote(client),
                expected_name,
                expected_id,
            ))
        }
        Ok(Err(err)) => {
            tracing::error!(target = %name, error = %err, "target probe failed; reconnecting");
            client.request_reconnect();
            Ok(TargetHandle::unavailable(
                TargetBackend::remote(client),
                expected_name,
                expected_id,
            ))
        }
    }
}

fn log_local_target_enabled(info: &TargetInfoResponse) {
    tracing::info!(
        target = local::TARGET_NAME,
        daemon_instance_id = %info.daemon_instance_id,
        platform = %info.identity.platform,
        arch = %info.identity.arch,
        hostname = %info.identity.hostname,
        supports_pty = info.capabilities.supports_pty,
        supports_transfer_compression = info.supports_transfer_compression,
        "enabled embedded local target"
    );
}

fn log_remote_target_available(
    name: &str,
    target_config: &config::TargetConfig,
    info: &TargetInfoResponse,
) {
    tracing::info!(
        target = %name,
        base_url = %target_config.base_url,
        daemon_name = %info.target,
        daemon_instance_id = %info.daemon_instance_id,
        platform = %info.identity.platform,
        arch = %info.identity.arch,
        hostname = %info.identity.hostname,
        supports_pty = info.capabilities.supports_pty,
        supports_transfer_compression = info.supports_transfer_compression,
        "target available during broker startup"
    );
}

fn log_remote_target_unavailable(
    name: &str,
    target_config: &config::TargetConfig,
    err: &anyhow::Error,
) {
    tracing::warn!(
        target = %name,
        base_url = %target_config.base_url,
        ?err,
        "target unavailable during broker startup"
    );
}

fn log_remote_target_startup_probe_timeout(name: &str, target_config: &config::TargetConfig) {
    tracing::warn!(
        target = %name,
        base_url = %target_config.base_url,
        timeout_ms = target_config.timeouts.startup_probe_ms,
        "target unavailable during broker startup: startup probe timed out"
    );
}

fn mcp_transport_name(config: &config::McpServerConfig) -> &'static str {
    match config {
        config::McpServerConfig::Stdio => "stdio",
        config::McpServerConfig::StreamableHttp { .. } => "streamable_http",
    }
}

struct PeriodicTargetRefreshTask {
    cancel: CancellationToken,
    handle: JoinHandle<()>,
}

impl PeriodicTargetRefreshTask {
    fn spawn(state: &BrokerState) -> Self {
        let cancel = CancellationToken::new();
        let handle = tokio::spawn(periodic_target_refresh_loop(state.clone(), cancel.clone()));
        Self { cancel, handle }
    }

    async fn shutdown(self) -> anyhow::Result<()> {
        self.cancel.cancel();
        self.handle
            .await
            .context("waiting for periodic target refresh task to stop")?;
        Ok(())
    }
}

async fn periodic_target_refresh_loop(state: BrokerState, cancel: CancellationToken) {
    let refresh_interval = state.health_refresh_intervals.shortest();
    let mut interval = tokio::time::interval_at(
        tokio::time::Instant::now() + refresh_interval,
        refresh_interval,
    );
    loop {
        tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            _ = interval.tick() => {}
        }

        state.rotate_connections_if_due().await;
        let names = state
            .remote_targets_due_for_health_refresh(SystemTime::now())
            .await;
        for name in names {
            let refresh =
                state.refresh_remote_target_health_and_dependents_with_configured_timeout(&name);
            let result = tokio::select! {
                biased;
                _ = cancel.cancelled() => return,
                result = refresh => result,
            };

            match result {
                Ok(()) => {}
                Err(err) => {
                    tracing::debug!(
                        target = %name,
                        error = %err,
                        "periodic target refresh did not update cached daemon metadata"
                    );
                }
            }
        }
    }

    tracing::debug!("periodic target refresh task stopped");
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;
    use std::time::Duration;

    use tokio::io::AsyncReadExt;

    use crate::config::{
        BrokerConfig, BrokerHealthRefreshConfig, DEFAULT_MAX_EXEC_SESSIONS, LocalConfig,
        LocalTargetConfig, TargetConfig, TargetTimeoutConfig,
    };
    #[cfg(not(feature = "broker-tls"))]
    use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

    use super::{PeriodicTargetRefreshTask, build_state};

    #[tokio::test]
    async fn build_state_rejects_unusable_local_default_shell() {
        let tempdir = tempfile::tempdir().unwrap();
        #[cfg(unix)]
        let missing_shell = "/definitely/missing/remote-exec-shell";
        #[cfg(windows)]
        let missing_shell = r"C:\definitely\missing\remote-exec-shell.exe";

        let err = match build_state(
            BrokerConfig {
                broker_id: String::new(),
                source_path: None,
                state_dir: Some(
                    std::env::temp_dir()
                        .join(format!("remote-exec-broker-state-{}", uuid::Uuid::new_v4())),
                ),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: std::env::temp_dir()
                        .join(format!("remote-exec-transcripts-{}", uuid::Uuid::new_v4())),
                    ..Default::default()
                },
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
                health_refresh: Default::default(),
                reverse: None,
                targets: BTreeMap::new(),
                local: Some(LocalConfig::Embedded(Box::new(LocalTargetConfig {
                    default_workdir: tempdir.path().to_path_buf(),
                    windows_posix_root: None,
                    allow_login_shell: true,
                    pty: remote_exec_host::PtyMode::Auto,
                    default_shell: Some(missing_shell.to_string()),
                    yield_time: remote_exec_host::YieldTimeConfig::default(),
                    exec_replay: remote_exec_host::ExecReplayConfig {
                        dir: tempdir.path().join("exec-replay"),
                        ..Default::default()
                    },
                    transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
                    port_forward_limits: remote_exec_host::HostPortForwardLimits::default(),
                    experimental_apply_patch_target_encoding_autodetect: false,
                }))),
            }
            .into_validated()
            .unwrap(),
        )
        .await
        {
            Ok(_) => panic!("expected local default shell validation to fail"),
            Err(err) => err,
        };

        assert!(
            err.to_string().contains("not found") || err.to_string().contains("usable"),
            "unexpected error: {err}"
        );
    }

    async fn spawn_hung_http_server(
        delay: Duration,
    ) -> (
        std::net::SocketAddr,
        tokio::sync::mpsc::UnboundedReceiver<()>,
    ) {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let (request_tx, request_rx) = tokio::sync::mpsc::unbounded_channel();
        tokio::spawn(async move {
            loop {
                let (mut stream, _) = match listener.accept().await {
                    Ok(value) => value,
                    Err(_) => return,
                };
                let request_tx = request_tx.clone();
                tokio::spawn(async move {
                    let mut buf = [0u8; 1024];
                    let _ = stream.read(&mut buf).await;
                    let _ = request_tx.send(());
                    tokio::time::sleep(delay).await;
                });
            }
        });
        (addr, request_rx)
    }

    fn remote_http_target(addr: std::net::SocketAddr, startup_probe_ms: u64) -> TargetConfig {
        TargetConfig {
            base_url: format!("http://{addr}"),
            alternative_addresses: Vec::new(),
            timeouts: TargetTimeoutConfig {
                startup_probe_ms,
                request_ms: 5_000,
                ..TargetTimeoutConfig::default()
            },
            ca_pem: None,
            client_cert_pem: None,
            client_key_pem: None,
            allow_insecure_http: true,
            skip_server_name_verification: false,
            pinned_server_cert_pem: None,
            expected_daemon_name: Some("refresh-target".to_string()),
            expected_daemon_id: None,
        }
    }

    #[tokio::test]
    async fn build_state_uses_local_windows_posix_root_for_broker_host_filesystem() {
        let tempdir = tempfile::tempdir().unwrap();
        let windows_posix_root = tempdir.path().join("msys64");
        std::fs::create_dir(&windows_posix_root).unwrap();

        let state = build_state(
            BrokerConfig {
                broker_id: String::new(),
                source_path: None,
                state_dir: Some(
                    std::env::temp_dir()
                        .join(format!("remote-exec-broker-state-{}", uuid::Uuid::new_v4())),
                ),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: std::env::temp_dir()
                        .join(format!("remote-exec-transcripts-{}", uuid::Uuid::new_v4())),
                    ..Default::default()
                },
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
                health_refresh: Default::default(),
                reverse: None,
                targets: BTreeMap::new(),
                local: Some(LocalConfig::Embedded(Box::new(LocalTargetConfig {
                    default_workdir: tempdir.path().to_path_buf(),
                    windows_posix_root: Some(windows_posix_root.clone()),
                    allow_login_shell: true,
                    pty: remote_exec_host::PtyMode::Auto,
                    default_shell: None,
                    yield_time: remote_exec_host::YieldTimeConfig::default(),
                    exec_replay: remote_exec_host::ExecReplayConfig {
                        dir: tempdir.path().join("exec-replay"),
                        ..Default::default()
                    },
                    transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
                    port_forward_limits: remote_exec_host::HostPortForwardLimits::default(),
                    experimental_apply_patch_target_encoding_autodetect: false,
                }))),
            }
            .into_validated()
            .unwrap(),
        )
        .await
        .unwrap();

        assert_eq!(
            state.host_filesystem.windows_posix_root(),
            Some(windows_posix_root.as_path())
        );
    }

    #[tokio::test]
    async fn periodic_target_refresh_task_stops_when_cancelled() {
        let state = build_state(
            BrokerConfig {
                broker_id: String::new(),
                source_path: None,
                state_dir: Some(
                    std::env::temp_dir()
                        .join(format!("remote-exec-broker-state-{}", uuid::Uuid::new_v4())),
                ),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: std::env::temp_dir()
                        .join(format!("remote-exec-transcripts-{}", uuid::Uuid::new_v4())),
                    ..Default::default()
                },
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
                health_refresh: BrokerHealthRefreshConfig {
                    healthy_interval_ms: 50,
                    unhealthy_interval_ms: 50,
                },
                targets: BTreeMap::new(),
                local: None,
                reverse: None,
            }
            .into_validated()
            .unwrap(),
        )
        .await
        .unwrap();

        let refresh = PeriodicTargetRefreshTask::spawn(&state);
        tokio::time::timeout(Duration::from_secs(1), refresh.shutdown())
            .await
            .expect("refresh task should stop promptly")
            .unwrap();
    }

    #[tokio::test]
    async fn periodic_target_refresh_shutdown_cancels_in_flight_health_probe() {
        let (addr, mut requests) = spawn_hung_http_server(Duration::from_secs(30)).await;
        let mut targets = BTreeMap::new();
        targets.insert("refresh-target".to_string(), remote_http_target(addr, 200));

        let state = build_state(
            BrokerConfig {
                broker_id: String::new(),
                source_path: None,
                state_dir: Some(
                    std::env::temp_dir()
                        .join(format!("remote-exec-broker-state-{}", uuid::Uuid::new_v4())),
                ),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: std::env::temp_dir()
                        .join(format!("remote-exec-transcripts-{}", uuid::Uuid::new_v4())),
                    ..Default::default()
                },
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
                health_refresh: BrokerHealthRefreshConfig {
                    healthy_interval_ms: 1,
                    unhealthy_interval_ms: 1,
                },
                targets,
                local: None,
                reverse: None,
            }
            .into_validated()
            .unwrap(),
        )
        .await
        .unwrap();
        requests
            .recv()
            .await
            .expect("startup health probe should reach server");

        let refresh = PeriodicTargetRefreshTask::spawn(&state);
        tokio::time::timeout(Duration::from_secs(1), requests.recv())
            .await
            .expect("periodic health probe should reach server")
            .expect("hung server should remain available");

        tokio::time::timeout(Duration::from_secs(1), refresh.shutdown())
            .await
            .expect("refresh shutdown should not wait for daemon request timeout")
            .unwrap();
    }

    #[cfg(not(feature = "broker-tls"))]
    #[tokio::test]
    async fn build_state_rejects_https_targets_when_broker_tls_feature_disabled() {
        let mut targets = BTreeMap::new();
        targets.insert(
            DEFAULT_TEST_TARGET.to_string(),
            TargetConfig {
                base_url: "https://127.0.0.1:9443".to_string(),
                alternative_addresses: Vec::new(),
                timeouts: TargetTimeoutConfig::default(),
                ca_pem: Some("/tmp/ca.pem".into()),
                client_cert_pem: Some("/tmp/broker.pem".into()),
                client_key_pem: Some("/tmp/broker.key".into()),
                allow_insecure_http: false,
                skip_server_name_verification: false,
                pinned_server_cert_pem: None,
                expected_daemon_name: None,
                expected_daemon_id: None,
            },
        );

        let err = match build_state(
            BrokerConfig {
                broker_id: String::new(),
                source_path: None,
                state_dir: Some(
                    std::env::temp_dir()
                        .join(format!("remote-exec-broker-state-{}", uuid::Uuid::new_v4())),
                ),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: std::env::temp_dir()
                        .join(format!("remote-exec-transcripts-{}", uuid::Uuid::new_v4())),
                    ..Default::default()
                },
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
                health_refresh: Default::default(),
                reverse: None,
                targets,
                local: None,
            }
            .into_validated()
            .unwrap(),
        )
        .await
        {
            Ok(_) => panic!("expected HTTPS target construction to fail without broker-tls"),
            Err(err) => err,
        };

        assert!(
            err.to_string().contains(
                "https:// support requires the remote-exec-broker `broker-tls` Cargo feature"
            ),
            "unexpected error: {err}"
        );
    }
}
