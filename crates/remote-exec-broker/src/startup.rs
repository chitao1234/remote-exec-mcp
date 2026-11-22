use std::collections::BTreeMap;
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::rpc::TargetInfoResponse;
use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

use crate::{
    BrokerState, config,
    daemon_client::DaemonClient,
    local,
    local::backend::LocalDaemonClient,
    port_forward,
    reverse_transport::ReverseTransportManager,
    session_store::SessionStore,
    state::BrokerStateInit,
    target::{TargetBackend, TargetHandle},
};

pub async fn run(config: config::ValidatedBrokerConfig) -> anyhow::Result<()> {
    let mut shutdown = remote_exec_util::shutdown::ShutdownSignal::new()?;
    run_until(config, shutdown.wait()).await
}

pub async fn run_until(
    config: config::ValidatedBrokerConfig,
    shutdown: impl std::future::Future<Output = ()> + Send,
) -> anyhow::Result<()> {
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
    let admin_listener = if state.admin_enabled() {
        Some(crate::admin_ipc::bind(&state.broker_id).await?)
    } else {
        None
    };
    let maintenance = TargetMaintenanceTask::spawn(&state);
    let admin_cancel = CancellationToken::new();
    let mut admin_task = admin_listener.map(|listener| {
        let state = state.clone();
        let cancel = admin_cancel.clone();
        tokio::spawn(
            async move { crate::mcp_server::serve_local_admin(state, listener, cancel).await },
        )
    });
    tracing::info!(
        configured_targets = state.configured_target_count(),
        "broker ready"
    );
    let (serve_result, mut admin_result) = if let Some(task) = admin_task.as_mut() {
        tokio::select! {
            result = crate::mcp_server::serve(
                state.clone(),
                &mcp,
                async {
                    tokio::select! {
                        _ = shutdown => {},
                        _ = admin_cancel.cancelled() => {},
                    }
                },
            ) => (result, None),
            result = task => {
                admin_cancel.cancel();
                let error = match result {
                    Ok(Ok(())) => anyhow::anyhow!("local admin endpoint stopped unexpectedly"),
                    Ok(Err(error)) => error.context("local admin endpoint failed"),
                    Err(error) => anyhow::Error::new(error).context("local admin endpoint task failed"),
                };
                (Err(error), Some(Ok(())))
            }
        }
    } else {
        (
            crate::mcp_server::serve(state.clone(), &mcp, shutdown).await,
            None,
        )
    };
    admin_cancel.cancel();
    if admin_result.is_none() {
        admin_result = if let Some(task) = admin_task.take() {
            Some(match task.await {
                Ok(result) => result,
                Err(error) => {
                    Err(anyhow::Error::new(error).context("joining local admin endpoint"))
                }
            })
        } else {
            Some(Ok(()))
        };
    }
    let maintenance_result = maintenance.shutdown().await;
    state.shutdown_connections().await;

    if let Err(err) = &maintenance_result {
        if serve_result.is_err() {
            tracing::warn!(
                error = %err,
                "target maintenance task shutdown failed after broker serve error"
            );
        }
    }

    serve_result?;
    admin_result.expect("admin endpoint result was collected")?;
    maintenance_result
}

pub async fn build_state(config: config::ValidatedBrokerConfig) -> anyhow::Result<BrokerState> {
    let config = config.into_inner();
    let identity = crate::identity::BrokerIdentity::derive(&config.broker_id);
    let state_lock = std::sync::Arc::new(remote_exec_host::state_lock::StateLock::acquire(
        &config.state_dir(),
    )?);
    let exec_transcripts = crate::exec_transcripts::ExecTranscripts::open(
        config.exec_output.resolve(&config.state_dir()),
        &identity.broker_id,
    )
    .await
    .context("failed to open exec transcript store")?;
    let sessions = SessionStore::load(
        config
            .state_dir()
            .join(crate::session_store::STORE_FILE_NAME),
        &identity.broker_id,
        config.max_exec_sessions,
    )
    .await
    .context("failed to load broker session state")?;

    // Complete fallible local preparation before launching remote supervisors.
    // No remote handshake participates in broker readiness.
    let mut targets = BTreeMap::new();
    if !matches!(config.local, Some(config::LocalConfig::Remote(_))) {
        insert_local_target(&config, &identity.local_daemon_id, &mut targets).await?;
    }
    let directory = crate::daemon_client::DaemonIdentityDirectory::default();
    let bindings: BTreeMap<_, _> = config
        .targets
        .keys()
        .map(|name| (name.clone(), directory.target(name)))
        .collect();
    let reverse_transport =
        ReverseTransportManager::start(&config, &identity.broker_id, &bindings).await?;
    let configured = insert_remote_targets(
        &config.targets,
        reverse_transport.as_ref(),
        &identity.broker_id,
        config.liveness,
        &bindings,
        &mut targets,
    );
    if let Err(error) = configured {
        let backends: Vec<_> = targets.values().map(TargetHandle::backend).collect();
        futures_util::future::join_all(backends.iter().map(TargetBackend::shutdown)).await;
        if let Some(reverse) = &reverse_transport {
            reverse.shutdown().await;
        }
        return Err(error);
    }
    if matches!(config.local, Some(config::LocalConfig::Remote(_))) {
        // Validation already established that the relay target exists.
        insert_local_target(&config, &identity.local_daemon_id, &mut targets).await?;
    }

    let state = BrokerState::new(BrokerStateInit {
        broker_id: config.broker_id.clone(),
        admin_password: config.admin.as_ref().map(|admin| admin.password.clone()),
        enable_transfer_compression: config.enable_transfer_compression,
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
        tools: config.tools,
        port_forward_limits: config.port_forward_limits,
        sessions,
        state_lock,
        port_forwards: port_forward::PortForwardStore::default(),
        targets,
        reverse_transport,
    });
    Ok(state)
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

    let (client, local_enabled) = match &config.local {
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
    if !local_enabled {
        info.capabilities.supports_exec = false;
        info.capabilities.supports_apply_patch = false;
        info.capabilities.supports_pty = false;
        info.supports_image_read = false;
        info.capabilities.supports_file_tools = false;
    }
    log_local_target_enabled(&info);
    targets.insert(
        local::TARGET_NAME.to_string(),
        TargetHandle::verified(
            TargetBackend::local(client),
            Some(info.daemon_id.clone()),
            &info,
        ),
    );
    Ok(())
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

fn insert_remote_targets(
    target_configs: &BTreeMap<String, config::TargetConfig>,
    reverse_transport: Option<&ReverseTransportManager>,
    broker_id: &str,
    liveness: config::LivenessConfig,
    bindings: &BTreeMap<String, crate::daemon_client::TargetIdentityBinding>,
    targets: &mut BTreeMap<String, TargetHandle>,
) -> anyhow::Result<()> {
    for (name, target_config) in target_configs {
        let handle = build_remote_target_handle(
            name,
            target_config,
            reverse_transport,
            broker_id,
            liveness,
            bindings[name].clone(),
        )?;
        targets.insert(name.clone(), handle);
    }
    Ok(())
}

fn build_remote_target_handle(
    name: &str,
    target_config: &config::TargetConfig,
    reverse_transport: Option<&ReverseTransportManager>,
    broker_id: &str,
    liveness: config::LivenessConfig,
    identity: crate::daemon_client::TargetIdentityBinding,
) -> anyhow::Result<TargetHandle> {
    let client = DaemonClient::new(
        name.to_string(),
        target_config,
        reverse_transport.and_then(|transport| transport.target_connection(name)),
        broker_id,
        liveness,
        identity,
    )?;
    Ok(TargetHandle::unavailable(
        TargetBackend::remote(client),
        target_config.expected_daemon_id.clone(),
    ))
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

fn mcp_transport_name(config: &config::McpServerConfig) -> &'static str {
    match config {
        config::McpServerConfig::Stdio => "stdio",
        config::McpServerConfig::StreamableHttp { .. } => "streamable_http",
    }
}

struct TargetMaintenanceTask {
    cancel: CancellationToken,
    handle: JoinHandle<()>,
}

impl TargetMaintenanceTask {
    fn spawn(state: &BrokerState) -> Self {
        let cancel = CancellationToken::new();
        let handle = tokio::spawn(periodic_maintenance_loop(state.clone(), cancel.clone()));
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

async fn periodic_maintenance_loop(state: BrokerState, cancel: CancellationToken) {
    let mut tasks = tokio::task::JoinSet::new();
    for (name, mut changes) in state.connection_watchers() {
        let state = state.clone();
        let cancel = cancel.clone();
        tasks.spawn(async move {
            let mut previous: Option<String> = None;
            loop {
                let snapshot = changes.borrow_and_update().clone();
                if let Some(info) = snapshot.last_info {
                    if let Some(old) = previous.as_ref() {
                        if old != &info.daemon_instance_id { state.retire_previous_instance(&name, old).await; }
                    }
                    previous = Some(info.daemon_instance_id.clone());
                }
                tokio::select! { _ = cancel.cancelled() => return, changed = changes.changed() => if changed.is_err() { return; } }
            }
        });
    }
    let period = state
        .connection_rotate_after
        .map(|age| age.min(Duration::from_secs(1)))
        .unwrap_or(Duration::from_secs(1));
    let mut rotation_timer = tokio::time::interval(period.max(Duration::from_millis(1)));
    rotation_timer.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    // History TTL is coarse; append already handles quota pressure immediately.
    // A short connection-rotation setting must not turn this into a hot scan.
    let mut history_timer = tokio::time::interval(Duration::from_secs(15));
    history_timer.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    loop {
        tokio::select! {
            _ = cancel.cancelled() => break,
            _ = rotation_timer.tick(), if state.connection_rotate_after.is_some() => {
                state.rotate_connections_if_due().await;
            },
            _ = history_timer.tick(), if state.exec_transcripts.is_some() => {
                if let Some(transcripts) = &state.exec_transcripts {
                    if let Err(error) = transcripts.maintain_local_if_initialized().await {
                        tracing::warn!(%error, "exec transcript history maintenance failed");
                    }
                }
            },
        }
    }
    tasks.abort_all();
    while tasks.join_next().await.is_some() {}
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;

    use crate::config::{BrokerConfig, DEFAULT_MAX_EXEC_SESSIONS, LocalConfig, LocalTargetConfig};
    #[cfg(not(feature = "broker-tls"))]
    use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

    use super::build_state;
    #[cfg(not(feature = "broker-tls"))]
    use crate::config::{TargetConfig, TargetTimeoutConfig};

    #[tokio::test]
    async fn brokers_isolate_default_archive_roots_and_reject_shared_store_owners() {
        let root = tempfile::tempdir().unwrap();
        for shared in [false, true] {
            let mut states = Vec::new();
            let mut paths = Vec::new();
            for (id, name, text) in [
                ("00000000-0000-4000-8000-000000000001", "one", b"one"),
                ("00000000-0000-4000-8000-000000000002", "two", b"two"),
            ] {
                let state_dir = root.path().join(format!("state-{shared}-{name}"));
                let mut config = serde_json::json!({"broker_id": id, "state_dir": state_dir});
                let archive_root = if shared {
                    let shared_root = root.path().join("shared");
                    config["exec_output"] = serde_json::json!({"dir": shared_root});
                    shared_root
                } else {
                    state_dir.join("transcripts")
                };
                let config: BrokerConfig = serde_json::from_value(config).unwrap();
                let state = build_state(config.into_validated().unwrap()).await.unwrap();
                let opening = state.exec_transcripts.as_ref().unwrap().local_store().await;
                if shared && !states.is_empty() {
                    assert!(
                        opening.is_err(),
                        "two broker catalogs must not maintain the same store root"
                    );
                    state.shutdown_connections().await;
                    continue;
                }
                let store = opening.unwrap();
                let opened = store.create_session("same-session").await.unwrap();
                store.append("same-session", 0, text).await.unwrap();
                assert!(opened.path.starts_with(&archive_root));
                assert_eq!(opened.path.parent().unwrap(), archive_root);
                assert_eq!(opened.path.file_name().unwrap(), "same-session.log");
                paths.push(opened.path);
                states.push(state);
            }
            if !shared {
                assert_ne!(paths[0], paths[1]);
            }
            for state in &states {
                state
                    .exec_transcripts
                    .as_ref()
                    .unwrap()
                    .maintain_local_if_initialized()
                    .await
                    .unwrap();
            }
            assert_eq!(tokio::fs::read(&paths[0]).await.unwrap(), b"one");
            if !shared {
                assert_eq!(tokio::fs::read(&paths[1]).await.unwrap(), b"two");
            }
            for state in states {
                state.shutdown_connections().await;
            }
        }
    }

    #[tokio::test]
    async fn relay_startup_and_maintenance_leave_unused_local_archive_untouched() {
        let root = tempfile::tempdir().unwrap();
        let poison = root.path().join("not-a-directory");
        tokio::fs::write(&poison, b"unused local archive")
            .await
            .unwrap();
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "state_dir": root.path().join("state"), "local": "relay",
            "exec_output": {"dir": poison},
            "targets": {"relay": {"base_url": format!("http://{}", listener.local_addr().unwrap()),
                "allow_insecure_http": true, "timeouts": {"connect_ms": 50, "startup_probe_ms": 50}}}
        }))
        .unwrap();
        let state = build_state(config.into_validated().unwrap()).await.unwrap();
        state
            .exec_transcripts
            .as_ref()
            .unwrap()
            .maintain_local_if_initialized()
            .await
            .unwrap();
        assert_eq!(
            tokio::fs::read(&poison).await.unwrap(),
            b"unused local archive"
        );
        state.shutdown_connections().await;
    }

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
                state_dir: Some(tempdir.path().join("state")),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: tempdir.path().join("transcripts"),
                    ..Default::default()
                }
                .into(),
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                admin: None,
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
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

    #[tokio::test]
    async fn build_state_uses_one_stable_local_transfer_runtime() {
        let tempdir = tempfile::tempdir().unwrap();
        let windows_posix_root = tempdir.path().join("msys64");
        std::fs::create_dir(&windows_posix_root).unwrap();

        let state = build_state(
            BrokerConfig {
                broker_id: String::new(),
                state_dir: Some(tempdir.path().join("state")),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: tempdir.path().join("transcripts"),
                    ..Default::default()
                }
                .into(),
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                admin: None,
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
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

        let source = tempdir.path().join("source.txt");
        std::fs::write(&source, b"local source").unwrap();
        let (first, _, _) = state.transfer_endpoint("local").await.unwrap();
        let (second, _, _) = state.transfer_endpoint("local").await.unwrap();
        assert!(std::sync::Arc::ptr_eq(&first, &second));
        let open = remote_exec_proto::wire_contract::ExportOpen {
            transfer_id: "stable-local".into(),
            sources: vec![source.display().to_string()],
            symlink_mode: remote_exec_proto::transfer::TransferSymlinkMode::Preserve,
            exclude: vec![],
            compression: remote_exec_proto::transfer::TransferCompression::None,
        };
        let deadline = tokio::time::Instant::now() + std::time::Duration::from_secs(5);
        let (one, roots_one) = first.open_transfer_export(&open, deadline).await.unwrap();
        let (two, roots_two) = second.open_transfer_export(&open, deadline).await.unwrap();
        assert_eq!(roots_one.source_endpoint_id, roots_two.source_endpoint_id);
        drop((one, two));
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
                state_dir: Some(tempdir.path().join("state")),
                connection_rotate_after_ms: 0,
                liveness: Default::default(),
                mcp: Default::default(),
                host_sandbox: None,
                enable_transfer_compression: true,
                exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                    dir: tempdir.path().join("transcripts"),
                    ..Default::default()
                }
                .into(),
                disable_structured_content: false,
                prepend_tool_names: true,
                tools: Default::default(),
                port_forward_limits: Default::default(),
                max_exec_sessions: DEFAULT_MAX_EXEC_SESSIONS,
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
