use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{Duration, SystemTime};

use anyhow::Context;
use futures_util::future::join_all;
use remote_exec_host::sandbox::CompiledFilesystemSandbox;
use remote_exec_proto::error::Error;
use remote_exec_proto::generated::contract::ErrorKind;
use remote_exec_proto::rpc::{
    ExecResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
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
    pub(crate) health_refresh_intervals: TargetHealthRefreshIntervals,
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
    pub(crate) health_refresh_intervals: TargetHealthRefreshIntervals,
    pub(crate) tools: crate::config::BrokerToolsConfig,
    pub(crate) port_forward_limits: port_forward::BrokerPortForwardLimits,
    pub(crate) host_sandbox: Option<CompiledFilesystemSandbox>,
    pub(crate) host_filesystem: BrokerHostFilesystemConfig,
    pub(crate) sessions: SessionStore,
    exec_admission: Arc<tokio::sync::Mutex<()>>,
    pub(crate) _state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    transfers_in_flight: Arc<AtomicUsize>,
    targets: BTreeMap<String, TargetHandle>,
    _reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

pub(crate) struct TransferGuard {
    counter: Arc<AtomicUsize>,
}

impl Drop for TransferGuard {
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

const TARGET_STATUS_RECHECK_TIMEOUT: Duration = Duration::from_secs(1);
const DEFAULT_TARGET_HEALTH_PROBE_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Clone, Copy)]
pub(crate) struct TargetHealthRefreshIntervals {
    pub(crate) healthy: Duration,
    pub(crate) unhealthy: Duration,
}

impl TargetHealthRefreshIntervals {
    pub(crate) fn shortest(self) -> Duration {
        self.healthy.min(self.unhealthy)
    }

    pub(crate) fn is_due(
        self,
        health: Option<&crate::target::CachedTargetHealth>,
        now: SystemTime,
    ) -> bool {
        let Some(health) = health else {
            return true;
        };

        let interval = match health.status {
            crate::target::CachedTargetHealthStatus::Healthy => self.healthy,
            crate::target::CachedTargetHealthStatus::MaybeUnhealthy
            | crate::target::CachedTargetHealthStatus::Unhealthy => self.unhealthy,
        };
        now.duration_since(health.last_checked_at)
            .map(|elapsed| elapsed >= interval)
            .unwrap_or(false)
    }
}

pub(crate) struct StartedExecStream {
    pub(crate) public_session_id: String,
    pub(crate) view: std::sync::Arc<crate::exec_transcripts::ExecView>,
}

pub(crate) struct ExecSessionWrite {
    pub(crate) record: SessionRecord,
    pub(crate) response: ExecResponse,
    pub(crate) public_session_id: Option<String>,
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
            health_refresh_intervals: init.health_refresh_intervals,
            tools: init.tools,
            port_forward_limits: init.port_forward_limits,
            host_sandbox: init.host_sandbox,
            host_filesystem: init.host_filesystem,
            sessions: init.sessions,
            exec_admission: Arc::new(tokio::sync::Mutex::new(())),
            _state_lock: init.state_lock,
            port_forwards: init.port_forwards,
            transfers_in_flight: Arc::new(AtomicUsize::new(0)),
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
        if !victim.finished {
            let view = self
                .exec_view_inner(&victim.session_id, true)
                .await
                .with_context(|| {
                    format!(
                        "could not attach while evicting session `{}`",
                        victim.session_id
                    )
                })?;
            if view.status() == crate::exec_transcripts::ExecViewStatus::Running {
                self.sessions.set_evicting(&victim.session_id, true).await?;
                view.mark_capacity_evicted();
                if let Err(error) = self.terminate_mapped_session(victim).await {
                    view.clear_capacity_evicted();
                    let _ = self.sessions.set_evicting(&victim.session_id, false).await;
                    return Err(error);
                }
                if !view.wait_until_finished(Duration::from_secs(10)).await {
                    anyhow::bail!(
                        "timed out waiting for evicted session `{}` to finish",
                        victim.session_id
                    );
                }
            } else {
                self.sessions.mark_finished(&victim.session_id).await?;
            }
        }
        self.sessions.remove(&victim.session_id).await?;
        if let Some(transcripts) = &self.exec_transcripts {
            transcripts.remove(&victim.session_id).await;
        }
        Ok(())
    }

    pub(crate) fn begin_transfer(&self) -> TransferGuard {
        self.transfers_in_flight.fetch_add(1, Ordering::AcqRel);
        TransferGuard {
            counter: self.transfers_in_flight.clone(),
        }
    }

    /// Rotate mux connections that are old enough and currently idle.
    pub(crate) async fn rotate_connections_if_due(&self) {
        let Some(min_age) = self.connection_rotate_after else {
            return;
        };
        if self.transfers_in_flight.load(Ordering::Acquire) > 0 {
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
        self.refresh_status_targets().await;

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

    async fn refresh_status_targets(&self) {
        let mut names = Vec::new();
        for (name, handle) in &self.targets {
            if handle.as_remote().is_some() && handle.needs_status_recheck().await {
                names.push(name.clone());
            }
        }

        let refreshes = names.into_iter().map(|name| {
            let state = self.clone();
            async move {
                match state
                    .refresh_remote_target_health_and_dependents_with_timeout(
                        &name,
                        TARGET_STATUS_RECHECK_TIMEOUT,
                    )
                    .await
                {
                    Ok(()) => {}
                    Err(err) => {
                        tracing::debug!(
                            target = %name,
                            error = %err,
                            "target status recheck did not update cached daemon metadata"
                        );
                    }
                }
            }
        });
        join_all(refreshes).await;
    }

    pub(crate) async fn remote_targets_due_for_health_refresh(
        &self,
        now: SystemTime,
    ) -> Vec<String> {
        let mut names = Vec::new();
        for (name, handle) in &self.targets {
            if handle.as_remote().is_none() {
                continue;
            }
            let health = handle.cached_health().await;
            if self.health_refresh_intervals.is_due(health.as_ref(), now) {
                names.push(name.clone());
            }
        }
        names
    }

    pub(crate) async fn refresh_remote_target_health(
        &self,
        name: &str,
    ) -> anyhow::Result<Option<String>> {
        let handle = self.configured_target(name)?;
        anyhow::ensure!(
            handle.as_remote().is_some(),
            "target `{name}` is not a remote target"
        );
        handle.refresh_health_and_cache(name).await
    }

    pub(crate) async fn refresh_remote_target_health_and_dependents(
        &self,
        name: &str,
    ) -> anyhow::Result<()> {
        match self.refresh_remote_target_health(name).await {
            Ok(Some(previous_daemon_instance_id)) => {
                let invalidated_sessions = self
                    .invalidate_target_exec_sessions(name, &previous_daemon_instance_id)
                    .await;
                match self
                    .port_forwards
                    .close_target_instance(
                        name,
                        &previous_daemon_instance_id,
                        "target daemon instance changed",
                    )
                    .await
                {
                    Ok(closed) if !closed.is_empty() => {
                        tracing::info!(
                            target = %name,
                            previous_daemon_instance_id = %previous_daemon_instance_id,
                            closed_forwards = closed.len(),
                            "closed broker port forwards after daemon instance change"
                        );
                    }
                    Ok(_) => {}
                    Err(err) => {
                        tracing::warn!(
                            target = %name,
                            previous_daemon_instance_id = %previous_daemon_instance_id,
                            error = %err,
                            "failed to close broker port forwards after daemon instance change"
                        );
                    }
                }
                tracing::info!(
                    target = %name,
                    previous_daemon_instance_id = %previous_daemon_instance_id,
                    invalidated_sessions,
                    "invalidated broker sessions after daemon instance change"
                );
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(err) => Err(err),
        }
    }

    pub(crate) async fn refresh_remote_target_health_and_dependents_with_configured_timeout(
        &self,
        name: &str,
    ) -> anyhow::Result<()> {
        let timeout = self.remote_target_health_probe_timeout(name)?;
        self.refresh_remote_target_health_and_dependents_with_timeout(name, timeout)
            .await
    }

    async fn refresh_remote_target_health_and_dependents_with_timeout(
        &self,
        name: &str,
        timeout: Duration,
    ) -> anyhow::Result<()> {
        match tokio::time::timeout(
            timeout,
            self.refresh_remote_target_health_and_dependents(name),
        )
        .await
        {
            Ok(result) => result,
            Err(_) => {
                let handle = self.configured_target(name)?;
                let recovery = handle
                    .recover_connection_after_timeout()
                    .await
                    .unwrap_or_else(|| "request was not replayed".to_string());
                let error = format!(
                    "target health probe timed out after {} ms; {recovery}",
                    timeout.as_millis()
                );
                self.mark_remote_target_health_probe_timed_out(name, error.clone())
                    .await?;
                anyhow::bail!(error);
            }
        }
    }

    fn remote_target_health_probe_timeout(&self, name: &str) -> anyhow::Result<Duration> {
        let handle = self.configured_target(name)?;
        anyhow::ensure!(
            handle.as_remote().is_some(),
            "target `{name}` is not a remote target"
        );
        Ok(handle
            .health_probe_timeout()
            .unwrap_or(DEFAULT_TARGET_HEALTH_PROBE_TIMEOUT))
    }

    async fn mark_remote_target_health_probe_timed_out(
        &self,
        name: &str,
        error: String,
    ) -> anyhow::Result<()> {
        let handle = self.configured_target(name)?;
        anyhow::ensure!(
            handle.as_remote().is_some(),
            "target `{name}` is not a remote target"
        );
        handle.mark_health_probe_timed_out(name, error).await;
        Ok(())
    }

    pub(crate) fn trigger_remote_target_health_recheck(&self, name: &str) {
        let Ok(handle) = self.configured_target(name) else {
            return;
        };
        if handle.as_remote().is_none() {
            return;
        }

        let state = self.clone();
        let name = name.to_string();
        tokio::spawn(async move {
            if let Err(err) = state
                .refresh_remote_target_health_and_dependents_with_configured_timeout(&name)
                .await
            {
                tracing::debug!(
                    target = %name,
                    error = %err,
                    "triggered target health recheck did not update cached daemon metadata"
                );
            }
        });
    }

    pub(crate) fn trigger_remote_target_health_recheck_if_daemon_error(
        &self,
        name: &str,
        err: &anyhow::Error,
    ) {
        if anyhow_error_is_unavailable(err) {
            self.trigger_remote_target_health_recheck(name);
        }
    }

    fn configured_target(&self, name: &str) -> anyhow::Result<&TargetHandle> {
        self.targets
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))
    }

    async fn verified_target(&self, name: &str) -> anyhow::Result<&TargetHandle> {
        let handle = self.configured_target(name)?;
        if let Err(err) = handle.ensure_daemon_info_cached(name).await {
            self.trigger_remote_target_health_recheck_if_daemon_error(name, &err);
            return Err(err);
        }
        Ok(handle)
    }

    fn normalize_target_result<T>(
        &self,
        name: &str,
        result: Result<T, DaemonClientError>,
    ) -> anyhow::Result<T> {
        if let Err(err) = &result {
            if matches!(
                err.error_kind(),
                ErrorKind::Unavailable | ErrorKind::Timeout
            ) {
                self.trigger_remote_target_health_recheck(name);
            }
        }
        result.map_err(DaemonClientError::into_anyhow)
    }

    pub(crate) async fn exec_start(
        &self,
        name: &str,
        req: &ExecStartRequest,
    ) -> anyhow::Result<ExecResponse> {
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
                let (daemon_id, _) = self.target_daemon_identity("local").await?;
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
        stream: crate::exec_stream::ExecStream,
        reservation: &mut ExecMappingReservation,
    ) -> anyhow::Result<Option<StartedExecStream>> {
        let Some(transcripts) = &self.exec_transcripts else {
            return Ok(None);
        };
        let backend = self.verified_target(target).await?.backend();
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
        view.set_acker(stream.acker());
        crate::exec_transcripts::spawn_relay(
            backend,
            view.clone(),
            daemon_session_id.to_string(),
            stream,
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
            stream,
            self.sessions.clone(),
        );
        Some(view)
    }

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
        let (daemon_id, _) = self.target_daemon_identity(target).await?;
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
        yield_time_ms: Option<u64>,
        max_output_tokens: Option<u32>,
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
            yield_time_ms,
            max_output_tokens,
            pty_size,
        };
        let response = target.exec_write(&request).await;
        let response = match response {
            Ok(response) => response,
            Err(err) if err.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
                let _ = self.remove_exec_session(&record.session_id).await;
                return Err(Error::new(
                    RpcErrorCode::UnknownSession,
                    format!(
                        "write_stdin failed: {}",
                        unknown_process_id_message(&record.session_id)
                    ),
                )
                .into());
            }
            Err(err) => {
                if matches!(
                    err.error_kind(),
                    ErrorKind::Unavailable | ErrorKind::Timeout
                ) {
                    self.trigger_remote_target_health_recheck(&target_name);
                }
                if let Ok(info) = target.target_info().await {
                    if info.daemon_instance_id != record.daemon_instance_id {
                        target.invalidate_cached_daemon_info(&target_name).await;
                        let _ = self.remove_exec_session(&record.session_id).await;
                        return Err(Error::new(
                            RpcErrorCode::UnknownSession,
                            format!(
                                "write_stdin failed: {}",
                                unknown_process_id_message(&record.session_id)
                            ),
                        )
                        .into());
                    }
                }
                return Err(err.into_anyhow());
            }
        };

        // Keep the mapping and transcript view alive until the caller has
        // fetched the terminal output. Removing here cancels the relay before
        // it can observe the daemon's exit, which reports a false `running`.
        let public_session_id = if response.running() {
            Some(record.session_id.clone())
        } else {
            None
        };

        Ok(ExecSessionWrite {
            record,
            response,
            public_session_id,
        })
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

fn anyhow_error_is_unavailable(err: &anyhow::Error) -> bool {
    err.chain().any(|cause| {
        cause
            .downcast_ref::<DaemonClientError>()
            .is_some_and(|err| {
                matches!(
                    err.error_kind(),
                    ErrorKind::Unavailable | ErrorKind::Timeout
                )
            })
            || cause
                .downcast_ref::<Error>()
                .is_some_and(|err| matches!(err.kind, ErrorKind::Unavailable | ErrorKind::Timeout))
    })
}

pub(crate) fn unknown_process_id_message(session_id: &str) -> String {
    format!("Unknown process id {session_id}")
}

#[cfg(test)]
mod tests {
    use std::time::{Duration, SystemTime};

    use super::TargetHealthRefreshIntervals;
    use crate::target::{CachedTargetHealth, CachedTargetHealthStatus};

    #[test]
    fn maybe_unhealthy_uses_unhealthy_refresh_interval() {
        let checked_at = SystemTime::UNIX_EPOCH + Duration::from_secs(100);
        let now = checked_at + Duration::from_secs(20);
        let intervals = TargetHealthRefreshIntervals {
            healthy: Duration::from_secs(60),
            unhealthy: Duration::from_secs(15),
        };
        let health = CachedTargetHealth {
            status: CachedTargetHealthStatus::MaybeUnhealthy,
            daemon_version: Some("1.0.0".to_string()),
            daemon_instance_id: Some("daemon-1".to_string()),
            last_checked_at: checked_at,
            last_error: Some("temporary failure".to_string()),
        };

        assert!(intervals.is_due(Some(&health), now));
    }

    #[test]
    fn health_recheck_ignores_client_side_error_kinds() {
        use super::anyhow_error_is_unavailable;
        use remote_exec_proto::error::Error;
        use remote_exec_proto::rpc::RpcErrorCode;

        for code in [
            RpcErrorCode::NotFound,
            RpcErrorCode::BadRequest,
            RpcErrorCode::SandboxDenied,
            RpcErrorCode::StdinClosed,
        ] {
            let err = anyhow::Error::new(Error::new(code, "nope"));
            assert!(
                !anyhow_error_is_unavailable(&err),
                "{code:?} must not trigger a health probe"
            );
        }

        for code in [
            RpcErrorCode::RequestTimeout,
            RpcErrorCode::ForwardUnavailable,
        ] {
            let err = anyhow::Error::new(Error::new(code, "retry"));
            assert!(
                anyhow_error_is_unavailable(&err),
                "{code:?} must trigger a health probe"
            );
        }
    }
}
