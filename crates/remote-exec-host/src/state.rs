use std::sync::Arc;

use remote_exec_proto::rpc::{DaemonIdentity, TargetCapabilities, TargetInfoResponse};
use tokio::sync::{Mutex, OnceCell};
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
        tasks.spawn(async move {
            if let Err(err) = task.await {
                tracing::warn!(task = name, ?err, "background task failed");
            }
        });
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
    transcript_store: std::sync::Arc<OnceCell<crate::exec::transcript_store::TranscriptStore>>,
    transcript_config:
        std::sync::Arc<std::sync::Mutex<Option<crate::exec::transcript_store::TranscriptConfig>>>,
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

    pub async fn exec_session_capacity(&self) -> (usize, usize, usize) {
        (
            self.sessions.len().await,
            self.sessions.pending_count(),
            self.sessions.limit(),
        )
    }

    pub async fn touch_exec_session(&self, session_id: &str) {
        self.sessions.touch(session_id).await;
    }

    /// Configure the daemon-side transcript sink store.
    pub fn set_transcript_config(&self, config: crate::exec::transcript_store::TranscriptConfig) {
        *self
            .transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner()) = Some(config);
    }

    pub fn has_transcript_config(&self) -> bool {
        self.transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .is_some()
    }

    /// Lazily open the daemon-side transcript sink store.
    pub async fn transcript_store(
        &self,
    ) -> std::io::Result<&crate::exec::transcript_store::TranscriptStore> {
        let config = self
            .transcript_config
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clone()
            .ok_or_else(|| std::io::Error::other("exec transcript store is not configured"))?;
        self.transcript_store
            .get_or_try_init(|| async move {
                crate::exec::transcript_store::TranscriptStore::open(config).await
            })
            .await
    }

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
        on_retired: impl FnOnce(&str) + Send + 'static,
    ) -> anyhow::Result<Option<crate::exec::store::ExecSourceRetirement>> {
        let sessions = self.sessions.clone();
        let id = session_id.to_string();
        let (publish, result) = tokio::sync::oneshot::channel();
        self.background_tasks
            .spawn("exec-source-release", async move {
                let claimed = match sessions.claim_release(&id, committed_offset).await {
                    Ok(claimed) => claimed,
                    Err(error) => {
                        let _ = publish.send(Err(error));
                        return Ok(());
                    }
                };
                let Some((receipt, work)) = claimed else {
                    let _ = publish.send(Ok(None));
                    on_retired(&id);
                    return Ok(());
                };
                let _ = publish.send(Ok(Some(receipt.clone())));
                if let Some(work) = work {
                    sessions.complete_retirement(work).await;
                } else {
                    receipt.wait().await;
                }
                on_retired(&id);
                Ok(())
            })
            .await;
        result
            .await
            .map_err(|_| anyhow::anyhow!("source release owner ended"))?
    }

    pub async fn exec_source_owner(&self, session_id: &str) -> Option<String> {
        self.sessions.owner(session_id).await
    }

    /// Once a victim is claimed, the existing host work group owns it and its
    /// completion callback even when the incoming admission drops its receipt.
    pub async fn begin_exec_capacity_retirement(
        &self,
        owner: &str,
        on_retired: impl FnOnce(&str) + Send + 'static,
    ) -> Option<crate::exec::store::ExecSourceRetirement> {
        let sessions = self.sessions.clone();
        let owner = owner.to_string();
        let (publish, result) = tokio::sync::oneshot::channel();
        self.background_tasks
            .spawn("exec-capacity-retirement", async move {
                if publish.is_closed() {
                    return Ok(());
                }
                let Some((receipt, victim)) = sessions.claim_capacity_retirement(&owner).await
                else {
                    let _ = publish.send(None);
                    return Ok(());
                };
                let _ = publish.send(Some(receipt.clone()));
                if let Some(victim) = victim {
                    sessions.complete_retirement(victim).await;
                } else {
                    receipt.wait().await;
                }
                on_retired(receipt.session_id());
                Ok(())
            })
            .await;
        result.await.ok().flatten()
    }

    pub async fn exec_session_ids_for_owner(&self, owner: &str) -> Vec<String> {
        self.sessions.ids_for_owner(owner).await
    }

    /// Accept source-session eviction independently of the requesting waiter.
    /// No offline ACK is required: this owner has abandoned replay rights.
    pub async fn evict_exec_session(&self, session_id: &str) -> anyhow::Result<bool> {
        if let Some(receipt) = self.begin_exec_release(session_id, None, |_| {}).await? {
            receipt.wait().await;
        }
        Ok(true)
    }

    /// Discard an unaccepted start after its physical process/capture has ended.
    pub async fn abandon_exec_session(&self, session_id: &str) {
        loop {
            match self.evict_exec_session(session_id).await {
                Ok(_) => return,
                Err(error) => {
                    tracing::error!(%error, session_id, "failed to retire abandoned source session; retrying");
                    tokio::time::sleep(std::time::Duration::from_millis(100)).await;
                }
            }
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
        daemon_instance_id.clone(),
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
        transcript_store: std::sync::Arc::new(OnceCell::new()),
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

        let join_handle = tokio::spawn({
            let tasks = tasks.clone();
            async move { tasks.join_all().await }
        });
        tokio::task::yield_now().await;

        tokio::time::timeout(Duration::from_millis(200), async {
            tasks.spawn("child", async move { Ok(()) }).await;
        })
        .await
        .expect("join_all should not hold the task set mutex while awaiting joins");

        allow_parent_tx.send(()).unwrap();
        tokio::time::timeout(Duration::from_secs(1), join_handle)
            .await
            .expect("join_all should finish after tracked tasks complete")
            .unwrap();
    }
}
