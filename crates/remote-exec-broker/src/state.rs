use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::Duration;

use anyhow::Context;
use remote_exec_host::sandbox::CompiledFilesystemSandbox;
use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, ImageReadRequest,
    ImageReadResponse, PatchApplyRequest, PatchApplyResponse, RpcErrorCode,
};
use remote_exec_proto::transfer::TransferLimits;

use crate::{
    daemon_client::DaemonClientError,
    port_forward,
    session_store::{SessionRecord, SessionReservation, SessionStore, TranscriptEndpoint},
    target::{CachedDaemonInfo, RemoteTargetHandle, TargetHandle},
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum LocalEndpoint {
    None,
    Embedded,
    Relay(String),
}

pub(crate) struct BrokerStateInit {
    pub(crate) enable_transfer_compression: bool,
    pub(crate) transfer_limits: TransferLimits,
    pub(crate) exec_transcripts: Option<crate::exec_transcripts::ExecTranscripts>,
    pub(crate) connection_rotate_after: Option<Duration>,
    pub(crate) local_endpoint: LocalEndpoint,
    pub(crate) disable_structured_content: bool,
    pub(crate) prepend_tool_names: bool,
    pub(crate) tools: crate::config::BrokerToolsConfig,
    pub(crate) port_forward_limits: port_forward::BrokerPortForwardLimits,
    pub(crate) host_sandbox: Option<CompiledFilesystemSandbox>,
    pub(crate) host_filesystem: BrokerHostFilesystemConfig,
    pub(crate) sessions: SessionStore,
    pub(crate) state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    pub(crate) targets: BTreeMap<String, TargetHandle>,
    pub(crate) reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

#[derive(Clone, Debug, Default)]
pub(crate) struct BrokerHostFilesystemConfig {
    windows_posix_root: Option<PathBuf>,
}

impl BrokerHostFilesystemConfig {
    pub(crate) fn from_local_config(local: Option<&crate::config::LocalConfig>) -> Self {
        Self {
            windows_posix_root: local
                .and_then(crate::config::LocalConfig::embedded)
                .and_then(|config| config.windows_posix_root.clone()),
        }
    }

    pub(crate) fn windows_posix_root(&self) -> Option<&Path> {
        self.windows_posix_root.as_deref()
    }
}

#[derive(Clone)]
pub struct BrokerState {
    pub(crate) enable_transfer_compression: bool,
    pub(crate) transfer_limits: TransferLimits,
    pub(crate) exec_transcripts: Option<crate::exec_transcripts::ExecTranscripts>,
    pub(crate) connection_rotate_after: Option<Duration>,
    pub(crate) local_endpoint: LocalEndpoint,
    pub(crate) disable_structured_content: bool,
    pub(crate) prepend_tool_names: bool,
    pub(crate) tools: crate::config::BrokerToolsConfig,
    pub(crate) port_forward_limits: port_forward::BrokerPortForwardLimits,
    pub(crate) host_sandbox: Option<CompiledFilesystemSandbox>,
    pub(crate) host_filesystem: BrokerHostFilesystemConfig,
    pub(crate) sessions: SessionStore,
    exec_admission: Arc<tokio::sync::Mutex<()>>,
    pub(crate) _state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    non_resumable_operations: Arc<AtomicUsize>,
    targets: BTreeMap<String, TargetHandle>,
    _reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

pub(crate) struct OperationGuard {
    counter: Arc<AtomicUsize>,
}

impl Drop for OperationGuard {
    fn drop(&mut self) {
        self.counter.fetch_sub(1, Ordering::AcqRel);
    }
}

pub(crate) struct TargetStatusSnapshot {
    pub(crate) name: String,
    pub(crate) healthy: bool,
    pub(crate) health_status: Option<crate::target::CachedTargetHealthStatus>,
    pub(crate) daemon_info: Option<CachedDaemonInfo>,
}

pub(crate) struct StartedExecStream {
    pub(crate) public_session_id: String,
    pub(crate) view: std::sync::Arc<crate::exec_transcripts::ExecView>,
}

pub(crate) struct ExecSessionWrite {
    pub(crate) response: ExecControlResponse,
}

pub(crate) struct ExecMappingReservation {
    slot: Option<SessionReservation>,
    pub(crate) evicted_session_ids: Vec<String>,
}

impl ExecMappingReservation {
    pub(crate) fn commit_slot(&mut self) {
        if let Some(slot) = self.slot.take() {
            slot.commit();
        }
    }
}

impl BrokerState {
    pub(crate) fn new(init: BrokerStateInit) -> Self {
        Self {
            enable_transfer_compression: init.enable_transfer_compression,
            transfer_limits: init.transfer_limits,
            exec_transcripts: init.exec_transcripts,
            connection_rotate_after: init.connection_rotate_after,
            local_endpoint: init.local_endpoint,
            disable_structured_content: init.disable_structured_content,
            prepend_tool_names: init.prepend_tool_names,
            tools: init.tools,
            port_forward_limits: init.port_forward_limits,
            host_sandbox: init.host_sandbox,
            host_filesystem: init.host_filesystem,
            sessions: init.sessions,
            exec_admission: Arc::new(tokio::sync::Mutex::new(())),
            _state_lock: init.state_lock,
            port_forwards: init.port_forwards,
            non_resumable_operations: Arc::new(AtomicUsize::new(0)),
            targets: init.targets,
            _reverse_transport: init.reverse_transport,
        }
    }

    pub(crate) fn configured_target_count(&self) -> usize {
        self.targets.len()
    }

    pub(crate) async fn reserve_exec_mapping(&self) -> anyhow::Result<ExecMappingReservation> {
        let _admission = self.exec_admission.lock().await;
        let mut evicted = Vec::new();
        loop {
            let used = self.sessions.len().await + self.sessions.pending_count();
            if used < self.sessions.capacity() {
                return Ok(ExecMappingReservation {
                    slot: Some(self.sessions.reserve_slot()),
                    evicted_session_ids: evicted,
                });
            }
            let Some(victim) = self.sessions.eviction_candidate().await else {
                return Err(Error::new(
                    RpcErrorCode::ExecSessionLimitExceeded,
                    "exec session mapping capacity is exhausted",
                )
                .into());
            };
            self.evict_exec_mapping(&victim).await?;
            evicted.push(victim.session_id);
        }
    }

    pub(crate) async fn evict_lru_exec_mapping_for_daemon(
        &self,
        daemon_id: &str,
    ) -> anyhow::Result<Option<String>> {
        let _admission = self.exec_admission.lock().await;
        let Some(victim) = self.sessions.eviction_candidate_for_daemon(daemon_id).await else {
            return Ok(None);
        };
        self.evict_exec_mapping(&victim).await?;
        Ok(Some(victim.session_id))
    }

    async fn evict_exec_mapping(&self, victim: &SessionRecord) -> anyhow::Result<()> {
        let view = self
            .exec_view_inner(&victim.session_id, true)
            .await
            .with_context(|| {
                format!(
                    "could not attach while evicting session `{}`",
                    victim.session_id
                )
            })?;
        if !victim.finished {
            if view.status() == crate::exec_transcripts::ExecViewStatus::Running {
                self.sessions.set_evicting(&victim.session_id, true).await?;
                view.mark_capacity_evicted();
                if let Err(error) = self.terminate_mapped_session(victim).await {
                    view.clear_capacity_evicted();
                    let _ = self.sessions.set_evicting(&victim.session_id, false).await;
                    return Err(error);
                }
                if !view.wait_until_finished(Duration::from_secs(10)).await {
                    view.clear_capacity_evicted();
                    let _ = self.sessions.set_evicting(&victim.session_id, false).await;
                    anyhow::bail!(
                        "timed out waiting for evicted session `{}` to finish",
                        victim.session_id
                    );
                }
            } else {
                self.sessions.mark_finished(&victim.session_id).await?;
            }
        }
        if !view.wait_until_retired(Duration::from_secs(10)).await {
            view.clear_capacity_evicted();
            let _ = self.sessions.set_evicting(&victim.session_id, false).await;
            anyhow::bail!(
                "timed out waiting for evicted session `{}` retirement",
                victim.session_id
            );
        }
        self.sessions.remove(&victim.session_id).await?;
        if let Some(transcripts) = &self.exec_transcripts {
            transcripts.remove(&victim.session_id).await;
        }
        Ok(())
    }

    pub(crate) fn begin_non_resumable_operation(&self) -> OperationGuard {
        self.non_resumable_operations.fetch_add(1, Ordering::AcqRel);
        OperationGuard {
            counter: self.non_resumable_operations.clone(),
        }
    }

    /// Rotate mux connections that are old enough and currently idle.
    pub(crate) async fn rotate_connections_if_due(&self) {
        let Some(min_age) = self.connection_rotate_after else {
            return;
        };
        if self.non_resumable_operations.load(Ordering::Acquire) > 0 {
            return;
        }
        for (name, handle) in &self.targets {
            if self.port_forwards.has_forward_involving(name).await {
                continue;
            }
            if handle.rotate_connection_if_idle(min_age) {
                tracing::info!(target = %name, "broker mux connection rotation requested");
            }
        }
    }

    pub(crate) async fn target_status_snapshots(&self) -> Vec<TargetStatusSnapshot> {
        let mut snapshots = Vec::with_capacity(self.targets.len());
        for (name, handle) in &self.targets {
            let status = handle.cached_status().await;
            snapshots.push(TargetStatusSnapshot {
                name: name.clone(),
                healthy: status.healthy,
                health_status: status.health_status,
                daemon_info: status.daemon_info,
            });
        }
        snapshots
    }

    pub(crate) fn connection_watchers(
        &self,
    ) -> Vec<(
        String,
        tokio::sync::watch::Receiver<crate::daemon_client::ConnectionSnapshot>,
    )> {
        self.targets
            .iter()
            .filter_map(|(name, target)| {
                target
                    .backend()
                    .remote_client()
                    .map(|client| (name.clone(), client.subscribe_connection()))
            })
            .collect()
    }
    pub(crate) async fn retire_previous_instance(&self, name: &str, previous: &str) {
        self.invalidate_target_exec_sessions(name, previous).await;
        if let Err(error) = self
            .port_forwards
            .close_target_instance(name, previous, "target daemon instance changed")
            .await
        {
            tracing::warn!(target = name, %error, "failed to close forwards from previous daemon instance");
        }
    }

    fn configured_target(&self, name: &str) -> anyhow::Result<&TargetHandle> {
        self.targets
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))
    }

    async fn verified_target(&self, name: &str) -> anyhow::Result<&TargetHandle> {
        let handle = self.configured_target(name)?;
        handle.ensure_daemon_info_cached(name).await?;
        Ok(handle)
    }

    fn normalize_target_result<T>(
        &self,
        _name: &str,
        result: Result<T, DaemonClientError>,
    ) -> anyhow::Result<T> {
        result.map_err(DaemonClientError::into_anyhow)
    }

    pub(crate) async fn exec_yield_policy(
        &self,
        target: &str,
    ) -> anyhow::Result<remote_exec_proto::wire_contract::ExecYieldPolicy> {
        self.configured_target(target)?
            .cached_daemon_info()
            .await
            .map(|info| info.exec_yield_policy)
            .ok_or_else(|| anyhow::anyhow!("target `{target}` metadata is unavailable"))
    }

    pub(crate) async fn touch_exec_session(
        &self,
        session_id: &str,
        requested_target: Option<&str>,
    ) -> anyhow::Result<()> {
        let record = self.sessions.get(session_id).await.ok_or_else(|| {
            Error::new(
                RpcErrorCode::UnknownSession,
                format!(
                    "write_stdin failed: {}",
                    unknown_process_id_message(session_id)
                ),
            )
        })?;
        crate::request_context::set_current_target(&record.target);
        if let Some(target) = requested_target {
            let info = self.configured_target(target)?.cached_daemon_info().await;
            anyhow::ensure!(
                info.is_some_and(|info| info.daemon_id == record.daemon_id),
                "session does not belong to target `{target}`"
            );
        }
        anyhow::ensure!(!record.evicting, "session `{session_id}` is being retired");
        self.sessions.record_use(session_id).await?;
        Ok(())
    }

    pub(crate) async fn exec_start(
        &self,
        name: &str,
        req: &ExecStartRequest,
    ) -> anyhow::Result<ExecControlResponse> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        if !info.capabilities.supports_exec {
            return Err(Error::new(
                RpcErrorCode::ExecDisabled,
                format!("target `{name}` does not support command execution"),
            )
            .into());
        }
        self.normalize_target_result(name, target.exec_start(req).await)
    }

    pub(crate) async fn patch_apply(
        &self,
        name: &str,
        req: &PatchApplyRequest,
    ) -> anyhow::Result<PatchApplyResponse> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        if !info.capabilities.supports_apply_patch {
            return Err(Error::new(
                RpcErrorCode::PatchDisabled,
                format!("target `{name}` does not support apply_patch"),
            )
            .into());
        }
        self.normalize_target_result(name, target.patch_apply(req).await)
    }

    pub(crate) async fn image_read(
        &self,
        name: &str,
        req: &ImageReadRequest,
    ) -> anyhow::Result<ImageReadResponse> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        if !info.supports_image_read {
            return Err(Error::new(
                RpcErrorCode::ImageDisabled,
                format!("target `{name}` does not support image reads"),
            )
            .into());
        }
        self.normalize_target_result(name, target.image_read(req).await)
    }

    /// Attach to a daemon session's pushed output when the target supports it.
    pub(crate) async fn attach_exec(
        &self,
        name: &str,
        daemon_session_id: &str,
        from_offset: u64,
    ) -> anyhow::Result<Option<crate::exec_stream::ExecStream>> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        if !info.capabilities.supports_exec {
            return Err(Error::new(
                RpcErrorCode::ExecDisabled,
                format!("target `{name}` does not support command execution"),
            )
            .into());
        }
        let attach = remote_exec_proto::wire_contract::ExecAttach {
            daemon_session_id: daemon_session_id.to_string(),
            from_offset,
        };
        let stream = self.normalize_target_result(name, target.attach_exec(&attach).await)?;
        Ok(stream)
    }

    async fn view_transcript_for(
        &self,
        record: &crate::session_store::SessionRecord,
    ) -> anyhow::Result<crate::exec_transcripts::ViewTranscript> {
        let transcripts = self
            .exec_transcripts
            .as_ref()
            .context("exec transcripts are disabled")?;
        match &record.transcript_endpoint {
            TranscriptEndpoint::Daemon { daemon_id } => {
                let name = self
                    .target_for_daemon_id(daemon_id)
                    .await
                    .context("transcript endpoint daemon is not configured")?;
                let local = self.verified_target(&name).await?;
                Ok(crate::exec_transcripts::ViewTranscript::Remote(
                    crate::transcript_sink::RemoteTranscriptSink::spawn(
                        local.backend(),
                        record.session_id.clone(),
                    ),
                ))
            }
            TranscriptEndpoint::EmbeddedLocal => Ok(
                crate::exec_transcripts::ViewTranscript::Local(transcripts.local_store()),
            ),
        }
    }

    /// Resolve the unique configured target for a stable daemon principal.
    pub(crate) async fn target_for_daemon_id(&self, daemon_id: &str) -> Option<String> {
        for (name, target) in &self.targets {
            if target
                .cached_daemon_info()
                .await
                .is_some_and(|info| info.daemon_id == daemon_id)
            {
                return Some(name.clone());
            }
        }
        None
    }

    pub(crate) async fn target_daemon_identity(
        &self,
        name: &str,
    ) -> anyhow::Result<(String, String)> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        Ok((info.daemon_id.clone(), info.daemon_instance_id.clone()))
    }

    async fn resolve_session_target(&self, record: &SessionRecord) -> anyhow::Result<String> {
        let name = self
            .target_for_daemon_id(&record.daemon_id)
            .await
            .with_context(|| {
                format!(
                    "session `{}` is bound to daemon `{}`, which is not configured",
                    record.session_id, record.daemon_id
                )
            })?;
        let (daemon_id, daemon_instance_id) = self.target_daemon_identity(&name).await?;
        if daemon_id != record.daemon_id {
            anyhow::bail!(
                "session `{}` daemon binding changed from `{}` to `{daemon_id}`",
                record.session_id,
                record.daemon_id
            );
        }
        if daemon_instance_id != record.daemon_instance_id {
            self.remove_exec_session(&record.session_id).await?;
            return Err(Error::new(
                RpcErrorCode::UnknownSession,
                format!(
                    "write_stdin failed: {}",
                    unknown_process_id_message(&record.session_id)
                ),
            )
            .into());
        }
        Ok(name)
    }

    pub(crate) async fn transcript_endpoint_for(&self) -> anyhow::Result<TranscriptEndpoint> {
        match &self.local_endpoint {
            LocalEndpoint::Relay(_) => {
                let daemon_id = self
                    .configured_target("local")?
                    .cached_daemon_info()
                    .await
                    .context("local endpoint metadata is unavailable")?
                    .daemon_id;
                Ok(TranscriptEndpoint::Daemon { daemon_id })
            }
            LocalEndpoint::None | LocalEndpoint::Embedded => Ok(TranscriptEndpoint::EmbeddedLocal),
        }
    }

    /// Register a public session and start relaying its pushed output.
    #[allow(clippy::too_many_arguments)]
    pub(crate) async fn start_exec_stream(
        &self,
        target: &str,
        daemon_session_id: &str,
        daemon_instance_id: &str,
        session_command: &str,
        reservation: &mut ExecMappingReservation,
    ) -> anyhow::Result<Option<StartedExecStream>> {
        let Some(transcripts) = &self.exec_transcripts else {
            return Ok(None);
        };
        let backend = self.configured_target(target)?.backend();
        let record = self
            .register_exec_session(
                target,
                daemon_session_id,
                daemon_instance_id,
                session_command,
            )
            .await?;
        reservation.commit_slot();
        let transcript = match self.view_transcript_for(&record).await {
            Ok(transcript) => transcript,
            Err(error) => {
                tracing::warn!(%error, target, "failed to resolve exec transcript endpoint");
                let _ = self.remove_exec_session(&record.session_id).await;
                return Err(error);
            }
        };
        let view = match transcripts
            .open_view(
                &record.session_id,
                target,
                session_command,
                transcript,
                Some(record.delivered_offset),
            )
            .await
        {
            Ok(view) => view,
            Err(error) => {
                tracing::warn!(%error, target, "failed to open exec transcript");
                let _ = self.remove_exec_session(&record.session_id).await;
                return Err(error.into());
            }
        };
        crate::exec_transcripts::spawn_relay(
            backend,
            view.clone(),
            daemon_session_id.to_string(),
            None,
            self.sessions.clone(),
        );
        Ok(Some(StartedExecStream {
            public_session_id: record.session_id,
            view,
        }))
    }

    pub(crate) async fn exec_view(
        &self,
        public_session_id: &str,
    ) -> Option<std::sync::Arc<crate::exec_transcripts::ExecView>> {
        self.exec_view_inner(public_session_id, false).await
    }

    async fn exec_view_inner(
        &self,
        public_session_id: &str,
        allow_evicting: bool,
    ) -> Option<std::sync::Arc<crate::exec_transcripts::ExecView>> {
        let transcripts = self.exec_transcripts.as_ref()?;
        let record = self.sessions.get(public_session_id).await?;
        if record.evicting && !allow_evicting {
            return None;
        }
        if let Some(view) = transcripts.view(public_session_id).await {
            return Some(view);
        }
        let transcript = match self.view_transcript_for(&record).await {
            Ok(transcript) => transcript,
            Err(error) => {
                tracing::debug!(
                    session_id = %public_session_id,
                    target = %record.target,
                    %error,
                    "failed to open transcript while resuming exec stream"
                );
                return None;
            }
        };
        let view = match transcripts
            .open_view(
                &record.session_id,
                &record.target,
                &record.session_command,
                transcript,
                Some(record.delivered_offset),
            )
            .await
        {
            Ok(view) => view,
            Err(error) => {
                tracing::warn!(
                    session_id = %public_session_id,
                    target = %record.target,
                    %error,
                    "failed to resume exec transcript view"
                );
                return None;
            }
        };
        if let Some(exit) = &record.terminal_exit {
            let status = match exit.signal {
                Some(signal) => remote_exec_host::exec::session::SessionExit::Signaled(signal),
                None => remote_exec_host::exec::session::SessionExit::Exited(exit.code),
            };
            view.finish(status, exit.wall_time_ms).await;
            view.close("exited").await;
            if let Ok(target) = self.configured_target(&record.target) {
                crate::exec_transcripts::spawn_relay(
                    target.backend(),
                    view.clone(),
                    record.daemon_session_id.clone(),
                    None,
                    self.sessions.clone(),
                );
            } else {
                // There is no configured daemon slot to free in this broker.
                view.mark_retired();
            }
            return Some(view);
        }
        if record.finished {
            // Old state files only recorded completion. Preserve their output
            // without inventing an exit code or waiting on a retired daemon ID.
            view.mark_lost().await;
            view.mark_retired();
            view.close("lost").await;
            return Some(view);
        }
        let target_name = match self.resolve_session_target(&record).await {
            Ok(name) => name,
            Err(error) => {
                tracing::debug!(
                    session_id = %public_session_id,
                    target = %record.target,
                    %error,
                    "failed to resolve session daemon binding"
                );
                transcripts.remove(public_session_id).await;
                return None;
            }
        };
        let stream = match self
            .attach_exec(&target_name, &record.daemon_session_id, view.received())
            .await
        {
            Ok(Some(stream)) => stream,
            Ok(None) => {
                transcripts.remove(public_session_id).await;
                return None;
            }
            Err(error)
                if error.downcast_ref::<Error>().is_some_and(|error| {
                    error.code.as_str() == RpcErrorCode::UnknownSession.wire_value()
                }) =>
            {
                view.mark_lost().await;
                view.mark_retired();
                view.close("lost").await;
                if let Err(error) = self.sessions.mark_finished(public_session_id).await {
                    tracing::warn!(%error, session_id = public_session_id, "failed to persist lost exec completion");
                }
                return Some(view);
            }
            Err(error) => {
                transcripts.remove(public_session_id).await;
                tracing::debug!(
                    session_id = %public_session_id,
                    target = %record.target,
                    %error,
                    "failed to resume exec stream after broker restart"
                );
                return None;
            }
        };
        let backend = match self.verified_target(&target_name).await {
            Ok(target) => target.backend(),
            Err(error) => {
                transcripts.remove(public_session_id).await;
                tracing::debug!(
                    session_id = %public_session_id,
                    target = %record.target,
                    %error,
                    "failed to resolve target while resuming exec stream"
                );
                return None;
            }
        };
        view.set_acker(stream.acker());
        crate::exec_transcripts::spawn_relay(
            backend,
            view.clone(),
            record.daemon_session_id.clone(),
            Some(stream),
            self.sessions.clone(),
        );
        Some(view)
    }

    #[cfg(test)]
    pub(crate) async fn record_exec_delivered(
        &self,
        public_session_id: &str,
        offset: u64,
    ) -> anyhow::Result<()> {
        self.sessions
            .set_delivered_offset(public_session_id, offset)
            .await
    }

    pub(crate) async fn remove_exec_session(&self, public_session_id: &str) -> anyhow::Result<()> {
        self.sessions.remove(public_session_id).await?;
        if let Some(transcripts) = &self.exec_transcripts {
            transcripts.remove(public_session_id).await;
        }
        Ok(())
    }

    pub(crate) async fn register_exec_session(
        &self,
        target: &str,
        daemon_session_id: &str,
        daemon_instance_id: &str,
        session_command: &str,
    ) -> anyhow::Result<SessionRecord> {
        let daemon_id = self
            .configured_target(target)?
            .cached_daemon_info()
            .await
            .context("target metadata is unavailable")?
            .daemon_id;
        let transcript_endpoint = self.transcript_endpoint_for().await?;
        self.sessions
            .insert_new(
                target.to_string(),
                daemon_id,
                daemon_session_id.to_string(),
                daemon_instance_id.to_string(),
                session_command.to_string(),
                transcript_endpoint,
            )
            .await
    }

    pub(crate) async fn write_exec_session(
        &self,
        public_session_id: &str,
        requested_target: Option<&str>,
        chars: String,
        pty_size: Option<remote_exec_proto::rpc::ExecPtySize>,
    ) -> anyhow::Result<ExecSessionWrite> {
        let Some(mut record) = self.sessions.get(public_session_id).await else {
            return Err(Error::new(
                RpcErrorCode::UnknownSession,
                format!(
                    "write_stdin failed: {}",
                    unknown_process_id_message(public_session_id)
                ),
            )
            .into());
        };
        if record.evicting {
            return Err(Error::new(
                RpcErrorCode::UnknownSession,
                format!("session `{public_session_id}` is being retired"),
            )
            .into());
        }
        self.sessions.record_use(public_session_id).await?;
        let target_name = self.resolve_session_target(&record).await?;
        record.target = target_name.clone();
        crate::request_context::set_current_target(target_name.as_str());

        if let Some(requested_target) = requested_target {
            let (requested_daemon_id, _) = self.target_daemon_identity(requested_target).await?;
            anyhow::ensure!(
                requested_daemon_id == record.daemon_id,
                "session does not belong to target `{requested_target}`"
            );
        }

        let target = self.verified_target(&target_name).await?;
        let info = target
            .cached_daemon_info_after_verification(&target_name)
            .await?;
        if !info.capabilities.supports_exec {
            return Err(Error::new(
                RpcErrorCode::ExecDisabled,
                format!(
                    "target `{}` does not support command execution",
                    target_name
                ),
            )
            .into());
        }
        let request = ExecWriteRequest {
            daemon_session_id: record.daemon_session_id.clone(),
            chars,
            pty_size,
        };
        let response = target.exec_write(&request).await;
        let response = match response {
            Ok(response) => response,
            Err(err) if err.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
                if let Some(transcripts) = &self.exec_transcripts {
                    if let Some(view) = transcripts.view(&record.session_id).await {
                        if view.status() == crate::exec_transcripts::ExecViewStatus::Running {
                            view.mark_lost().await;
                            view.close("lost").await;
                        }
                    }
                }
                return Err(Error::new(
                    RpcErrorCode::UnknownSession,
                    format!(
                        "write_stdin failed: {}",
                        unknown_process_id_message(&record.session_id)
                    ),
                )
                .into());
            }
            Err(err) => return Err(err.into_anyhow()),
        };

        Ok(ExecSessionWrite { response })
    }

    pub(crate) async fn terminate_mapped_session(
        &self,
        record: &SessionRecord,
    ) -> anyhow::Result<()> {
        let target_name = self.resolve_session_target(record).await?;
        let target = self.verified_target(&target_name).await?;
        let info = target
            .cached_daemon_info_after_verification(&target_name)
            .await?;
        anyhow::ensure!(
            info.capabilities.supports_exec,
            "target `{target_name}` does not support command execution"
        );
        let result = target
            .exec_terminate(&remote_exec_proto::wire_contract::ExecTerminateRequest {
                daemon_session_id: record.daemon_session_id.clone(),
            })
            .await;
        match result {
            Ok(response) if response.terminated => {}
            Ok(_) => anyhow::bail!("daemon did not confirm exec termination"),
            Err(error) if error.is_rpc_error_code(RpcErrorCode::UnknownSession) => {}
            Err(error) => {
                self.normalize_target_result(&target_name, Err(error))?;
            }
        }
        Ok(())
    }

    async fn file_tool_target(&self, name: &str) -> anyhow::Result<&TargetHandle> {
        let target = self.verified_target(name).await?;
        let info = target.cached_daemon_info_after_verification(name).await?;
        if !info.capabilities.supports_file_tools {
            anyhow::bail!("target `{name}` does not support file tools");
        }
        Ok(target)
    }

    pub(crate) async fn file_read(
        &self,
        name: &str,
        req: &FileReadRequest,
    ) -> anyhow::Result<FileReadResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(name, target.file_read(req).await)
    }

    pub(crate) async fn file_write(
        &self,
        name: &str,
        req: &FileWriteRequest,
    ) -> anyhow::Result<FileWriteResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(name, target.file_write(req).await)
    }

    pub(crate) async fn file_edit(
        &self,
        name: &str,
        req: &FileEditRequest,
    ) -> anyhow::Result<FileEditResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(name, target.file_edit(req).await)
    }

    pub(crate) async fn invalidate_target_exec_sessions(
        &self,
        target: &str,
        daemon_instance_id: &str,
    ) -> usize {
        let removed = self
            .sessions
            .remove_target_instance(target, daemon_instance_id)
            .await
            .unwrap_or_else(|error| {
                tracing::warn!(%error, target, "failed to persist session invalidation");
                Vec::new()
            });
        let count = removed.len();
        if let Some(transcripts) = &self.exec_transcripts {
            for record in removed {
                transcripts.remove(&record.session_id).await;
            }
        }
        count
    }

    pub(crate) async fn transfer_remote_target<'a>(
        &'a self,
        name: &'a str,
    ) -> anyhow::Result<RemoteTargetHandle<'a>> {
        let target = self.verified_target(name).await?;
        target
            .as_remote()
            .with_context(|| format!("target `{name}` is not a remote target"))
    }

    pub(crate) fn local_is_relay(&self) -> bool {
        matches!(self.local_endpoint, LocalEndpoint::Relay(_))
    }

    pub(crate) async fn port_forward_side(
        &self,
        name: &str,
    ) -> anyhow::Result<port_forward::SideHandle> {
        let handle = self.verified_target(name).await?;
        let info = handle.cached_daemon_info_after_verification(name).await?;
        anyhow::ensure!(
            info.capabilities.supports_compatible_port_forward(),
            "target `{name}` does not support port forwarding"
        );
        Ok(port_forward::SideHandle::target(
            name.to_string(),
            handle.clone(),
            info.daemon_instance_id,
        ))
    }
}

pub(crate) fn unknown_process_id_message(session_id: &str) -> String {
    format!("Unknown process id {session_id}")
}

#[cfg(test)]
mod recovery_tests {
    use remote_exec_proto::wire_contract::ExecExit;

    use crate::config::BrokerConfig;
    use crate::exec_transcripts::ExecViewStatus;
    use crate::session_store::TranscriptEndpoint;

    #[tokio::test]
    async fn restart_preserves_unfetched_terminal_output_without_a_daemon() {
        for terminal in [
            Some(ExecExit {
                code: 23,
                signal: None,
                wall_time_ms: 1234,
            }),
            None,
        ] {
            let dir = tempfile::tempdir().unwrap();
            let config: BrokerConfig = serde_json::from_value(serde_json::json!({
                "broker_id": "a30fbd32-9e0a-48ab-a42a-90cdf032596e",
                "state_dir": dir.path().join("state"),
                "exec_output": { "dir": dir.path().join("transcripts") },
            }))
            .unwrap();
            let config = config.into_validated().unwrap();
            let state = crate::build_state(config.clone()).await.unwrap();
            let record = state
                .sessions
                .insert_new(
                    "removed-target".to_string(),
                    "retired-daemon".to_string(),
                    "retired-daemon-session".to_string(),
                    "old-instance".to_string(),
                    "printf seen:tail; exit 23".to_string(),
                    TranscriptEndpoint::EmbeddedLocal,
                )
                .await
                .unwrap();
            let store = state.exec_transcripts.as_ref().unwrap().local_store();
            store
                .open_session(&record.session_id, "running")
                .await
                .unwrap();
            store
                .append(&record.session_id, 0, b"seen:tail")
                .await
                .unwrap();
            state
                .sessions
                .set_delivered_offset(&record.session_id, 5)
                .await
                .unwrap();
            if let Some(exit) = &terminal {
                state
                    .sessions
                    .mark_exited(&record.session_id, exit.clone())
                    .await
                    .unwrap();
            } else {
                // A pre-upgrade mapping knows completion but has no exit event.
                state
                    .sessions
                    .mark_finished(&record.session_id)
                    .await
                    .unwrap();
            }
            store.close(&record.session_id, "exited").await.unwrap();
            drop(store);
            drop(state);

            let restarted = crate::build_state(config).await.unwrap();
            let view = restarted.exec_view(&record.session_id).await.unwrap();
            let fetch = view
                .fetch_and_persist(Some(100), |offset| {
                    restarted.record_exec_delivered(&record.session_id, offset)
                })
                .await
                .unwrap();
            assert_eq!(fetch.text, "tail");
            assert_eq!(fetch.to_offset, 9);
            assert_eq!(fetch.total_bytes, 9);
            assert!(!fetch.running);
            if terminal.is_some() {
                assert_eq!(fetch.status, ExecViewStatus::Exited);
                assert_eq!(fetch.exit_code, Some(23));
                assert_eq!(fetch.wall_time_seconds, 1.234);
            } else {
                assert_eq!(fetch.status, ExecViewStatus::Lost);
                assert_eq!(fetch.exit_code, None);
            }
        }
    }
}
