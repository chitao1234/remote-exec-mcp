use std::sync::Arc;

use futures_util::FutureExt;
use remote_exec_proto::rpc::{DaemonIdentity, TargetCapabilities, TargetInfoResponse};
use tokio::sync::Mutex;
#[cfg(feature = "transcript-store")]
use tokio::sync::OnceCell;
use tokio::task::JoinSet;
use tokio_util::sync::CancellationToken;

use crate::{HostRuntimeConfig, WindowsPtyBackendOverride, sandbox::CompiledFilesystemSandbox};

#[derive(Clone, Default)]
pub(crate) struct BackgroundTasks {
    tasks: Arc<Mutex<JoinSet<()>>>,
}

impl BackgroundTasks {
    pub(crate) async fn spawn<F>(&self, name: &'static str, task: F)
    where
        F: std::future::Future<Output = anyhow::Result<()>> + Send + 'static,
    {
        let mut tasks = self.tasks.lock().await;
        while let Some(result) = tasks.try_join_next() {
            if let Err(error) = result {
                tracing::warn!(%error, "background task join failed");
            }
        }
        tasks.spawn(task.map(move |result| {
            if let Err(err) = result {
                tracing::warn!(task = name, ?err, "background task failed");
            }
        }));
    }

    pub(crate) async fn join_all(&self) {
        loop {
            let mut tasks = {
                let mut tasks = self.tasks.lock().await;
                if tasks.is_empty() {
                    return;
                }
                std::mem::take(&mut *tasks)
            };
            while let Some(result) = tasks.join_next().await {
                if let Err(err) = result {
                    tracing::warn!(?err, "background task join failed");
                }
            }
        }
    }
}

#[derive(Clone)]
pub struct HostRuntimeState {
    pub(crate) config: Arc<HostRuntimeConfig>,
    pub(crate) default_shell: String,
    pub(crate) sandbox: Option<CompiledFilesystemSandbox>,
    pub(crate) supports_pty: bool,
    pub(crate) supports_transfer_compression: bool,
    pub(crate) windows_pty_backend_override: Option<WindowsPtyBackendOverride>,
    pub(crate) daemon_instance_id: String,
    pub(crate) shutdown: CancellationToken,
    pub(crate) sessions: crate::exec::store::SessionStore,
    pub(crate) replay_root: crate::exec::replay_root::ReplayRoot,
    pub(crate) background_tasks: BackgroundTasks,
    #[cfg(feature = "transcript-store")]
    transcript_store: std::sync::Arc<OnceCell<crate::exec::transcript_store::TranscriptStore>>,
    #[cfg(feature = "transcript-store")]
    transcript_config: std::sync::Arc<
        std::sync::Mutex<Option<(crate::exec::transcript_store::TranscriptConfig, u64)>>,
    >,
}

impl HostRuntimeState {
    pub fn default_shell(&self) -> &str {
        &self.default_shell
    }

    pub fn config(&self) -> &HostRuntimeConfig {
        &self.config
    }

    pub fn supports_pty(&self) -> bool {
        self.supports_pty
    }

    pub fn supports_transfer_compression(&self) -> bool {
        self.supports_transfer_compression
    }

    pub fn daemon_instance_id(&self) -> &str {
        &self.daemon_instance_id
    }

    /// Output capture for a stored exec session.
    pub async fn session_output(
        &self,
        session_id: &str,
    ) -> Option<crate::exec::session::SessionOutput> {
        self.sessions.output(session_id).await
    }

    pub async fn touch_exec_session(&self, session_id: &str) {
        self.sessions.touch(session_id).await;
    }

    /// Configure the daemon-side transcript sink store.
    #[cfg(feature = "transcript-store")]
    pub fn set_transcript_config(&self, config: crate::exec::transcript_store::TranscriptConfig) {
        self.set_transcript_config_with_owner_limit(config, u64::MAX);
    }

    #[cfg(feature = "transcript-store")]
    pub fn set_transcript_config_with_owner_limit(
        &self,
        config: crate::exec::transcript_store::TranscriptConfig,
        max_bytes_per_broker: u64,
    ) {
        *self
            .transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner()) =
            Some((config, max_bytes_per_broker));
    }

    #[cfg(feature = "transcript-store")]
    pub fn has_transcript_config(&self) -> bool {
        self.transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .as_ref()
            .is_some_and(|(config, _)| config.enabled)
    }

    #[cfg(not(feature = "transcript-store"))]
    pub fn has_transcript_config(&self) -> bool {
        false
    }

    /// Lazily open the daemon-side transcript sink store.
    #[cfg(feature = "transcript-store")]
    pub async fn transcript_store(
        &self,
    ) -> std::io::Result<&crate::exec::transcript_store::TranscriptStore> {
        let (config, max_bytes_per_broker) = self
            .transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clone()
            .ok_or_else(|| std::io::Error::other("exec transcript store is not configured"))?;
        if !config.enabled {
            return Err(std::io::Error::other("exec transcript store is disabled"));
        }
        self.transcript_store
            .get_or_try_init(|| async move {
                crate::exec::transcript_store::TranscriptStore::open_with_owner_limit(
                    config,
                    max_bytes_per_broker,
                )
                .await
            })
            .await
    }

    #[cfg(feature = "transcript-store")]
    pub fn initialized_transcript_store(
        &self,
    ) -> Option<&crate::exec::transcript_store::TranscriptStore> {
        self.transcript_store.get()
    }

    /// Accept one physical source retirement, shared by every release waiter.
    pub async fn begin_exec_release(
        &self,
        session_id: &str,
        committed_offset: Option<u64>,
    ) -> Result<Option<crate::exec::store::ExecSourceRetirement>, crate::HostRpcError> {
        self.accept_exec_release(session_id, committed_offset, None)
            .await
    }

    pub async fn begin_exec_release_for_owner(
        &self,
        session_id: &str,
        committed_offset: Option<u64>,
        owner: crate::exec::store::ExecOwner,
        connection: CancellationToken,
    ) -> Result<Option<crate::exec::store::ExecSourceRetirement>, crate::HostRpcError> {
        self.accept_exec_release(session_id, committed_offset, Some((owner, connection)))
            .await
    }

    async fn accept_exec_release(
        &self,
        session_id: &str,
        committed_offset: Option<u64>,
        authorization: Option<(crate::exec::store::ExecOwner, CancellationToken)>,
    ) -> Result<Option<crate::exec::store::ExecSourceRetirement>, crate::HostRpcError> {
        let sessions = self.sessions.clone();
        let id = session_id.to_string();
        let (publish, result) = tokio::sync::oneshot::channel();
        self.background_tasks
            .spawn("exec-source-release", async move {
                if authorization
                    .as_ref()
                    .is_some_and(|(_, connection)| connection.is_cancelled())
                {
                    let _ = publish.send(Err(crate::HostRpcError::new(
                        remote_exec_proto::rpc::RpcErrorCode::DaemonUnavailable,
                        "connection lease has ended",
                    )));
                    return Ok(());
                }
                let owner = authorization.as_ref().map(|(owner, _)| owner);
                let claimed = match sessions.claim_release(&id, committed_offset, owner).await {
                    Ok(claimed) => claimed,
                    Err(error) => {
                        let _ = publish.send(Err(error));
                        return Ok(());
                    }
                };
                let Some((receipt, work)) = claimed else {
                    let _ = publish.send(Ok(None));
                    return Ok(());
                };
                let _ = publish.send(Ok(Some(receipt.clone())));
                if let Some(work) = work {
                    sessions.complete_retirement(work).await;
                }
                Ok(())
            })
            .await;
        result.await.map_err(|_| {
            crate::HostRpcError::new(
                remote_exec_proto::rpc::RpcErrorCode::Internal,
                "source release owner ended",
            )
        })?
    }

    pub fn authorized_exec_output(
        &self,
        session_id: &str,
        owner: &crate::exec::store::ExecOwner,
    ) -> Result<Option<crate::exec::session::SessionOutput>, crate::HostRpcError> {
        self.sessions.authorized_output(session_id, owner)
    }

    /// Decide admission inside an owned task so accepting retirement and owning
    /// its cleanup cannot be separated by cancellation of the start waiter.
    pub(crate) async fn reserve_exec_slot(
        &self,
        owner: &crate::exec::store::ExecOwner,
        connection: &CancellationToken,
    ) -> Result<crate::exec::store::SessionReservation, crate::HostRpcError> {
        use crate::exec::store::SessionAdmission;
        loop {
            let sessions = self.sessions.clone();
            let owner = owner.clone();
            let connection = connection.clone();
            let (publish, result) = tokio::sync::oneshot::channel();
            self.background_tasks
                .spawn("exec-admission", async move {
                    if publish.is_closed() {
                        return Ok(());
                    }
                    if connection.is_cancelled() {
                        let _ = publish.send(Err(crate::HostRpcError::new(
                            remote_exec_proto::rpc::RpcErrorCode::DaemonUnavailable,
                            "connection lease has ended",
                        )));
                        return Ok(());
                    }
                    match sessions.admit(&owner) {
                        Ok(SessionAdmission::Retiring(receipt, work)) => {
                            let _ = publish.send(Ok(SessionAdmission::Retiring(receipt, None)));
                            if let Some(work) = work {
                                sessions.complete_retirement(work).await;
                            }
                        }
                        other => {
                            let _ = publish.send(other);
                        }
                    }
                    Ok(())
                })
                .await;
            match result.await.map_err(|_| {
                crate::HostRpcError::new(
                    remote_exec_proto::rpc::RpcErrorCode::Internal,
                    "exec admission owner ended",
                )
            })?? {
                SessionAdmission::Reserved(reservation) => return Ok(reservation),
                SessionAdmission::Retiring(receipt, _) => {
                    let _ = tokio::time::timeout(std::time::Duration::from_secs(10), receipt.wait())
                        .await
                        .map_err(|_| crate::HostRpcError::new(
                            remote_exec_proto::rpc::RpcErrorCode::RequestTimeout,
                            format!("timed out waiting for exec session `{}` eviction acknowledgement; cleanup continues", receipt.session_id()),
                        ))?;
                }
            }
        }
    }

    pub async fn exec_session_ids_for_owner(&self, owner: &str) -> Vec<String> {
        self.sessions.ids_for_owner(owner).await
    }

    /// Accept source-session eviction independently of the requesting waiter.
    /// No offline ACK is required: this owner has abandoned replay rights.
    pub async fn evict_exec_session(&self, session_id: &str) -> anyhow::Result<bool> {
        if let Some(receipt) = self.begin_exec_release(session_id, None).await? {
            receipt.wait().await?;
        }
        Ok(true)
    }

    /// Discard an unaccepted start after its physical process/capture has ended.
    pub async fn abandon_exec_session(&self, session_id: &str) {
        if let Err(error) = self.evict_exec_session(session_id).await {
            tracing::debug!(%error, session_id, "abandoned source retirement ended with an error");
        }
    }

    pub fn shutdown_token(&self) -> CancellationToken {
        self.shutdown.clone()
    }

    pub fn cancel_shutdown(&self) {
        self.shutdown.cancel();
    }

    pub async fn spawn_background_task<F>(&self, name: &'static str, task: F)
    where
        F: std::future::Future<Output = anyhow::Result<()>> + Send + 'static,
    {
        self.background_tasks.spawn(name, task).await;
    }

    pub async fn join_background_tasks(&self) {
        self.background_tasks.join_all().await;
    }
}

pub fn build_runtime_state(config: HostRuntimeConfig) -> anyhow::Result<HostRuntimeState> {
    let config = config.into_normalized_validated()?;
    let sandbox = config
        .sandbox
        .as_ref()
        .map(crate::sandbox::compile_filesystem_sandbox)
        .transpose()?;
    let default_shell = crate::exec::shell::resolve_default_shell(
        config.default_shell.as_deref(),
        &config.process_environment,
        config.windows_posix_root.as_deref(),
    )?;
    crate::exec::session::validate_pty_mode(config.pty)?;
    let supports_pty = crate::exec::session::supports_pty_for_mode(config.pty);
    let supports_transfer_compression = config.enable_transfer_compression;
    let windows_pty_backend_override =
        crate::exec::session::windows_pty_backend_override_for_mode(config.pty)?;

    let max_open_sessions = config.max_open_sessions;
    let daemon_instance_id = crate::ids::new_instance_id();
    let replay_root = crate::exec::replay_root::ReplayRoot::new(
        config.exec_replay.clone(),
        config.daemon_id.clone(),
    );

    Ok(HostRuntimeState {
        config: Arc::new(config),
        default_shell,
        sandbox,
        supports_pty,
        supports_transfer_compression,
        windows_pty_backend_override,
        daemon_instance_id,
        shutdown: CancellationToken::new(),
        sessions: crate::exec::store::SessionStore::new(max_open_sessions),
        replay_root,
        background_tasks: BackgroundTasks::default(),
        #[cfg(feature = "transcript-store")]
        transcript_store: std::sync::Arc::new(OnceCell::new()),
        #[cfg(feature = "transcript-store")]
        transcript_config: std::sync::Arc::new(std::sync::Mutex::new(None)),
    })
}

pub fn target_info_response(state: &HostRuntimeState, daemon_version: &str) -> TargetInfoResponse {
    TargetInfoResponse {
        exec_yield_policy: state.config.yield_time.into(),
        daemon_id: state.config.daemon_id.clone(),
        target: state.config.target.clone(),
        daemon_instance_id: state.daemon_instance_id.clone(),
        identity: DaemonIdentity {
            daemon_version: daemon_version.to_string(),
            hostname: gethostname::gethostname().to_string_lossy().into_owned(),
            platform: std::env::consts::OS.to_string(),
            arch: std::env::consts::ARCH.to_string(),
        },
        capabilities: TargetCapabilities {
            supports_exec: state.config.allow_exec,
            supports_apply_patch: state.config.allow_apply_patch,
            supports_pty: state.supports_pty,
            supports_port_forward: true,
            supports_file_tools: true,
            supports_transfer: Some(true),
        },
        supports_image_read: true,
        supports_transcript_sink: state.has_transcript_config(),
        supports_transfer_compression: state.supports_transfer_compression,
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::oneshot;

    use super::BackgroundTasks;

    #[tokio::test]
    #[cfg(feature = "transcript-store")]
    async fn disabled_transcript_store_is_not_advertised_or_initialized() {
        let root = tempfile::tempdir().unwrap();
        let state = super::build_runtime_state(crate::HostRuntimeConfig {
            target: "memory-daemon".into(),
            daemon_id: "memory-daemon".into(),
            default_workdir: root.path().to_path_buf(),
            windows_posix_root: None,
            sandbox: None,
            enable_transfer_compression: false,
            transfer_limits: Default::default(),
            max_open_sessions: 4,
            allow_login_shell: false,
            allow_exec: true,
            allow_apply_patch: true,
            pty: crate::PtyMode::None,
            default_shell: None,
            yield_time: Default::default(),
            exec_replay: crate::ExecReplayConfig {
                storage: crate::ExecReplayStorage::Memory,
                dir: root.path().join("replay-must-not-exist"),
                window_bytes: crate::config::DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES,
                total_bytes: 4 * crate::config::DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES,
            },
            port_forward_limits: Default::default(),
            experimental_apply_patch_target_encoding_autodetect: false,
            process_environment: crate::ProcessEnvironment::capture_current(),
        })
        .unwrap();
        let output_dir = root.path().join("output-must-not-exist");
        state.set_transcript_config(crate::exec::transcript_store::TranscriptConfig {
            enabled: false,
            dir: output_dir.clone(),
            ..Default::default()
        });

        let metadata = super::target_info_response(&state, "test-version");
        assert!(!metadata.supports_transcript_sink);
        assert!(state.transcript_store().await.is_err());
        assert!(!output_dir.exists());
        assert!(!root.path().join("replay-must-not-exist").exists());
    }

    #[cfg(unix)]
    #[tokio::test(flavor = "current_thread")]
    async fn cancelled_stop_before_task_admission_preserves_the_source_and_allows_retry() {
        use crate::{
            HostRuntimeConfig,
            exec::{exec_start_local, exec_stop_local},
        };
        use remote_exec_proto::rpc::ExecStartRequest;
        use std::{sync::Arc, task::Poll};

        let dir = tempfile::tempdir().unwrap();
        let state = Arc::new(
            super::build_runtime_state(HostRuntimeConfig {
                target: "stop-admission".into(),
                daemon_id: "stop-admission".into(),
                default_workdir: dir.path().to_path_buf(),
                windows_posix_root: None,
                sandbox: None,
                enable_transfer_compression: false,
                transfer_limits: Default::default(),
                max_open_sessions: 1,
                allow_login_shell: false,
                allow_exec: true,
                allow_apply_patch: false,
                pty: crate::PtyMode::None,
                default_shell: Some("/bin/sh".into()),
                yield_time: Default::default(),
                exec_replay: crate::ExecReplayConfig {
                    dir: dir.path().join("replay"),
                    ..Default::default()
                },
                port_forward_limits: Default::default(),
                experimental_apply_patch_target_encoding_autodetect: false,
                process_environment: crate::ProcessEnvironment::capture_current(),
            })
            .unwrap(),
        );
        let response = exec_start_local(
            state.clone(),
            ExecStartRequest {
                cmd: "sleep 30".into(),
                workdir: None,
                shell: None,
                tty: false,
                login: Some(false),
            },
        )
        .await
        .unwrap();
        let output = state
            .session_output(&response.daemon_session_id)
            .await
            .unwrap();
        let admission = state.background_tasks.tasks.lock().await;
        {
            let stop = exec_stop_local(state.clone(), response.daemon_session_id.clone());
            tokio::pin!(stop);
            std::future::poll_fn(|cx| {
                assert!(stop.as_mut().poll(cx).is_pending());
                Poll::Ready(())
            })
            .await;
            // Cancellation while waiting for the existing work-group lock
            // cannot close stdin without an owned task to stop the process.
        }
        assert!(!output.control_is_closed());
        assert!(!output.state().finished());
        drop(admission);

        // Once admitted, the work group finishes Stop independently of the
        // caller's wait; no source lock or output consumer drives that work.
        exec_stop_local(state.clone(), response.daemon_session_id.clone())
            .await
            .unwrap();
        assert!(output.wait_finished(Duration::from_secs(3)).await);
        state
            .evict_exec_session(&response.daemon_session_id)
            .await
            .unwrap();
        state.join_background_tasks().await;
    }

    #[tokio::test(flavor = "current_thread")]
    async fn join_all_does_not_block_spawn_while_waiting_for_tracked_tasks() {
        let tasks = BackgroundTasks::default();
        let (allow_parent_tx, allow_parent_rx) = oneshot::channel();

        tasks
            .spawn("parent", async move {
                let _ = allow_parent_rx.await;
                Ok(())
            })
            .await;

        let joining = tasks.join_all();
        tokio::pin!(joining);
        std::future::poll_fn(|cx| {
            // Enter the actual join wait while the parent is still held. A
            // yield after spawning does not prove this precondition occurred.
            assert!(joining.as_mut().poll(cx).is_pending());
            std::task::Poll::Ready(())
        })
        .await;

        tokio::time::timeout(Duration::from_secs(3), async {
            tasks.spawn("child", async move { Ok(()) }).await;
        })
        .await
        .expect("join_all should not hold the task set mutex while awaiting joins");

        allow_parent_tx.send(()).unwrap();
        tokio::time::timeout(Duration::from_secs(3), joining)
            .await
            .expect("join_all should finish after tracked tasks complete");
    }
}
