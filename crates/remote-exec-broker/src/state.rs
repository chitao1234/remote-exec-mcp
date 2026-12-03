use std::collections::BTreeMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, ImageReadRequest,
    PatchApplyRequest, PatchApplyResponse, RpcErrorCode,
};

use crate::{
    daemon_client::DaemonClientError,
    port_forward,
    session_store::{
        SessionDelivery, SessionRecord, SessionReservation, SessionStore, TranscriptEndpoint,
    },
    target::{TargetHandle, VerifiedTarget},
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum LocalEndpoint {
    None,
    Embedded,
    Relay(String),
}

pub(crate) struct BrokerStateInit {
    pub(crate) broker_id: String,
    pub(crate) admin_enabled: bool,
    pub(crate) admin_password: Option<String>,
    pub(crate) enable_transfer_compression: bool,
    pub(crate) exec_transcripts: Option<crate::exec_transcripts::ExecTranscripts>,
    pub(crate) connection_rotate_after: Option<Duration>,
    pub(crate) local_endpoint: LocalEndpoint,
    pub(crate) disable_structured_content: bool,
    pub(crate) prepend_tool_names: bool,
    pub(crate) tools: crate::config::BrokerToolsConfig,
    pub(crate) port_forward_limits: port_forward::BrokerPortForwardLimits,
    pub(crate) sessions: SessionStore,
    pub(crate) state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    pub(crate) targets: BTreeMap<String, TargetHandle>,
    pub(crate) reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

#[derive(Clone)]
pub struct BrokerState {
    pub(crate) broker_id: String,
    admin_enabled: bool,
    admin_password: Option<std::sync::Arc<str>>,
    started_at: std::time::Instant,
    pub(crate) enable_transfer_compression: bool,
    pub(crate) exec_transcripts: Option<crate::exec_transcripts::ExecTranscripts>,
    pub(crate) connection_rotate_after: Option<Duration>,
    pub(crate) local_endpoint: LocalEndpoint,
    pub(crate) disable_structured_content: bool,
    pub(crate) prepend_tool_names: bool,
    pub(crate) tools: crate::config::BrokerToolsConfig,
    pub(crate) port_forward_limits: port_forward::BrokerPortForwardLimits,
    pub(crate) sessions: SessionStore,
    exec_admission: Arc<tokio::sync::Mutex<()>>,
    owned_work: Arc<OwnedWork>,
    owner_work: std::sync::Weak<OwnedWork>,
    pub(crate) _state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    non_resumable_operations: Arc<AtomicUsize>,
    targets: BTreeMap<String, TargetHandle>,
    _reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

type OwnedWork = StdMutex<Option<tokio::task::JoinSet<()>>>;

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
    pub(crate) daemon_info: Option<Arc<remote_exec_proto::rpc::TargetInfoResponse>>,
}

pub(crate) struct StartedExecStream {
    pub(crate) public_session_id: String,
    pub(crate) view: std::sync::Arc<crate::exec_transcripts::ExecView>,
    pub(crate) warnings: Vec<remote_exec_proto::rpc::ExecWarning>,
    pub(crate) acknowledged_at: tokio::time::Instant,
    pub(crate) yield_policy: remote_exec_proto::wire_contract::ExecYieldPolicy,
}

pub(crate) struct ExecSessionWrite {
    pub(crate) response: ExecControlResponse,
}

enum DaemonEndpoint<'a> {
    Configured {
        name: &'a str,
        target: &'a TargetHandle,
    },
    Verified {
        name: String,
        target: VerifiedTarget<'a>,
    },
    AwaitingIdentity(Vec<(&'a str, &'a TargetHandle)>),
    Removed,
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
        let owned_work = Arc::new(StdMutex::new(Some(tokio::task::JoinSet::new())));
        let state = Self {
            broker_id: init.broker_id,
            admin_enabled: init.admin_enabled,
            admin_password: init.admin_password.map(std::sync::Arc::from),
            started_at: std::time::Instant::now(),
            enable_transfer_compression: init.enable_transfer_compression,
            exec_transcripts: init.exec_transcripts,
            connection_rotate_after: init.connection_rotate_after,
            local_endpoint: init.local_endpoint,
            disable_structured_content: init.disable_structured_content,
            prepend_tool_names: init.prepend_tool_names,
            tools: init.tools,
            port_forward_limits: init.port_forward_limits,
            sessions: init.sessions,
            exec_admission: Arc::new(tokio::sync::Mutex::new(())),
            owner_work: Arc::downgrade(&owned_work),
            owned_work,
            _state_lock: init.state_lock,
            port_forwards: init.port_forwards,
            non_resumable_operations: Arc::new(AtomicUsize::new(0)),
            targets: init.targets,
            _reverse_transport: init.reverse_transport,
        };
        state.restore_exec_retirements();
        state
    }

    fn restore_exec_retirements(&self) {
        if !self.sessions.needs_retirement_recovery() {
            return;
        }
        let state = self.owned_worker_state();
        self.spawn_owned_work(async move {
            futures_util::future::join_all(
                state
                    .sessions
                    .evicting_records()
                    .await
                    .into_iter()
                    .map(|record| state.retire_exec_mapping(record)),
            )
            .await;
        })
        .expect("initial broker owner accepts recovery work");
    }

    /// A task is owned by the caller's work group; its working state must not
    /// own that same group, otherwise a pending recovery keeps itself alive.
    pub(crate) fn owned_worker_state(&self) -> Self {
        let mut state = self.clone();
        state.owned_work = Arc::new(StdMutex::new(None));
        state
    }

    pub(crate) fn configured_target_count(&self) -> usize {
        self.targets.len()
    }

    pub(crate) async fn shutdown_connections(&self) {
        // Stop request continuations before closing their observer group. This
        // detaches broker streams; it does not stop resumable daemon commands.
        let work = self
            .owned_work
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        if let Some(mut work) = work {
            work.abort_all();
            while work.join_next().await.is_some() {}
        }
        if let Some(transcripts) = &self.exec_transcripts {
            transcripts.shutdown().await;
        }
        let backends: Vec<_> = self
            .targets
            .values()
            .map(|target| target.backend())
            .collect();
        futures_util::future::join_all(backends.iter().map(|backend| backend.shutdown())).await;
        if let Some(reverse) = &self._reverse_transport {
            reverse.shutdown().await;
        }
        if let Err(error) = self.sessions.shutdown().await {
            tracing::warn!(%error, "failed to save final exec session updates");
        }
    }

    pub(crate) async fn reserve_exec_mapping(
        &self,
        cancel: &tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<ExecMappingReservation> {
        let mut evicted = Vec::new();
        let deadline = crate::exec_transcripts::cleanup_deadline();
        let changes = self.sessions.capacity_changes();
        loop {
            let notified = changes.notified();
            tokio::pin!(notified);
            notified.as_mut().enable();
            let admission = tokio::select! { biased; _ = cancel.cancelled() => anyhow::bail!("exec creation was cancelled"), admission = self.exec_admission.lock() => admission };
            anyhow::ensure!(!cancel.is_cancelled(), "exec creation was cancelled");
            if self.sessions.len().await + self.sessions.pending_count() < self.sessions.capacity()
            {
                return Ok(ExecMappingReservation {
                    slot: Some(self.sessions.reserve_slot()),
                    evicted_session_ids: evicted,
                });
            }
            let Some(victim) = self.sessions.claim_eviction(cancel).await? else {
                drop(admission);
                tokio::select! {
                    biased;
                    _ = cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                    _ = &mut notified => continue,
                    _ = tokio::time::sleep_until(deadline) => return Err(Error::new(RpcErrorCode::RequestTimeout, "exec mapping admission is waiting for pending creation or retirement").into()),
                }
            };
            let state = self.owned_worker_state();
            let victim_id = victim.session_id.clone();
            let (done, completion) = tokio::sync::oneshot::channel();
            // The claim transfers cleanup to the broker even if the admission
            // request stops waiting for the slot.
            self.spawn_owned_work(async move {
                state.retire_exec_mapping(victim).await;
                let _ = done.send(());
            })?;
            drop(admission);
            tokio::select! {
                biased;
                _ = cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                result = tokio::time::timeout_at(deadline, completion) => {
                    result.map_err(|_| Error::new(RpcErrorCode::RequestTimeout, "exec mapping retirement is still pending; cleanup continues"))?.context("exec mapping retirement owner stopped")?;
                }
            }
            evicted.push(victim_id);
        }
    }

    async fn retire_exec_mapping(&self, victim: SessionRecord) {
        let id = &victim.session_id;
        let retirement_deadline = self.sessions.cleanup_deadline(id);
        let deadline =
            retirement_deadline.unwrap_or_else(crate::exec_transcripts::cleanup_deadline);
        let result = tokio::time::timeout_at(deadline, async {
            let mut backoff = Duration::from_millis(100);
            while self.sessions.snapshot(id).is_some() {
                if let Err(error) = self.exec_view_inner(id, true).await {
                    tracing::debug!(session_id = id, %error, "exec retirement initialization will retry");
                } else if let Some(transcripts) = &self.exec_transcripts {
                    transcripts.wait_closed(id, deadline.saturating_duration_since(tokio::time::Instant::now())).await;
                }
                if self.sessions.snapshot(id).is_none() {
                    break;
                }
                tokio::time::sleep(backoff).await;
                backoff = (backoff * 2).min(Duration::from_secs(5));
            }
        }).await;
        if result.is_err() && retirement_deadline.is_some() && self.sessions.snapshot(id).is_some()
        {
            tracing::warn!(
                session_id = id,
                "exec retirement deadline elapsed; relinquishing the mapping"
            );
            self.sessions.remove_after_cleanup(id).await;
        }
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

    pub(crate) fn admin_password_matches(&self, password: Option<&str>) -> bool {
        if !self.admin_enabled {
            return false;
        }
        self.admin_password.as_deref().is_none_or(|expected| {
            password.is_some_and(|password| expected.as_bytes() == password.as_bytes())
        })
    }

    pub(crate) async fn admin_status(&self) -> crate::admin::AdminStatus {
        let targets = self.target_status_snapshots().await;
        crate::admin::AdminStatus {
            broker_id: self.broker_id.clone(),
            version: env!("REMOTE_EXEC_BUILD_VERSION").to_string(),
            uptime_seconds: self.started_at.elapsed().as_secs(),
            configured_targets: targets.len(),
            connected_targets: targets.iter().filter(|target| target.healthy).count(),
            sessions: self.sessions.len().await,
            forwards: self
                .port_forwards
                .list(&crate::port_forward::PortForwardFilter {
                    listen_side: None,
                    connect_side: None,
                    forward_ids: Vec::new(),
                })
                .await
                .len(),
        }
    }

    pub(crate) fn admin_sessions(&self, target: Option<&str>) -> Vec<crate::admin::AdminSession> {
        let mut records = self
            .sessions
            .records()
            .into_iter()
            .filter(|record| target.is_none_or(|target| record.target == target))
            .collect::<Vec<_>>();
        records.sort_by_key(|record| std::cmp::Reverse(record.last_used_order));
        records.iter().map(admin_session).collect()
    }

    pub(crate) fn admin_session(&self, session_id: &str) -> Option<crate::admin::AdminSession> {
        self.sessions
            .snapshot(session_id)
            .map(|record| admin_session(&record))
    }

    pub(crate) async fn admin_stop_session(
        &self,
        session_id: &str,
    ) -> anyhow::Result<crate::admin::AdminStopResult> {
        let status = self.sessions.request_stop(session_id).await?;
        let status = match status {
            crate::session_store::StopRequestStatus::Accepted => {
                crate::admin::AdminStopStatus::Accepted
            }
            crate::session_store::StopRequestStatus::AlreadyStopping => {
                crate::admin::AdminStopStatus::AlreadyStopping
            }
            crate::session_store::StopRequestStatus::AlreadyFinished => {
                crate::admin::AdminStopStatus::AlreadyFinished
            }
        };
        Ok(crate::admin::AdminStopResult {
            session_id: session_id.to_string(),
            status,
        })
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

    async fn verified_target(&self, name: &str) -> anyhow::Result<VerifiedTarget<'_>> {
        self.configured_target(name)?.resolve_ready().await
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

    pub(crate) async fn record_exec_use(
        &self,
        session_id: &str,
        requested_target: Option<&str>,
        wants_control: bool,
    ) -> anyhow::Result<SessionRecord> {
        let record = self
            .sessions
            .record_for_request(session_id, wants_control)?;
        crate::request_context::set_current_target(&record.target);
        if let Some(target) = requested_target {
            let handle = self.configured_target(target)?;
            let daemon_id = if let Some(info) = handle.cached_daemon_info().await {
                info.daemon_id.clone()
            } else {
                handle.resolve_ready().await?.info().daemon_id.clone()
            };
            anyhow::ensure!(
                daemon_id == record.daemon_id,
                "session does not belong to target `{target}`"
            );
        }
        Ok(record)
    }

    pub(crate) async fn notify_exec_poll(&self, record: &SessionRecord) -> anyhow::Result<()> {
        // Polling already captured output must not wait for an unavailable
        // execution source. This notification is best effort on a live link.
        if record.completion.is_some() {
            return Ok(());
        }
        if let Some(name) = self.target_for_daemon_id(&record.daemon_id).await {
            if let Ok(target) = self.configured_target(&name) {
                let backend = target.backend();
                let identity = (record.daemon_id.clone(), record.daemon_instance_id.clone());
                let id = record.daemon_session_id.clone();
                self.spawn_owned_work(async move {
                    if let Ok(link) = crate::exec_transcripts::bound_exec_link(&backend, &identity)
                    {
                        let _ = link
                            .exec_write(
                                &ExecWriteRequest {
                                    daemon_session_id: id,
                                    chars: String::new(),
                                    pty_size: None,
                                },
                                crate::exec_transcripts::exec_request_timeout(&backend),
                            )
                            .await;
                    }
                })?;
            }
        }
        Ok(())
    }

    pub(crate) async fn patch_apply(
        &self,
        name: &str,
        req: PatchApplyRequest,
    ) -> anyhow::Result<PatchApplyResponse> {
        let target = self.verified_target(name).await?;
        let info = target.info();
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
    ) -> anyhow::Result<crate::image_data::ImageData> {
        let target = self.verified_target(name).await?;
        let info = target.info();
        if !info.supports_image_read {
            return Err(Error::new(
                RpcErrorCode::ImageDisabled,
                format!("target `{name}` does not support image reads"),
            )
            .into());
        }
        self.normalize_target_result(name, target.image_read(req).await)
    }

    async fn view_transcript_for(
        &self,
        record: &crate::session_store::SessionRecord,
    ) -> anyhow::Result<crate::exec_transcripts::ViewTranscript> {
        let transcripts = self
            .exec_transcripts
            .as_ref()
            .context("exec transcripts are disabled")?;
        if !transcripts.output_enabled() {
            return Ok(crate::exec_transcripts::ViewTranscript::Memory);
        }
        match &record.transcript_endpoint {
            TranscriptEndpoint::Daemon { daemon_id } => {
                let (_, local) = self
                    .ready_target_for_daemon(daemon_id)
                    .await?
                    .context("transcript endpoint daemon is not configured")?;
                if local.info().supports_transcript_sink {
                    Ok(crate::exec_transcripts::ViewTranscript::Remote(
                        transcripts.remote_sink(
                            local.backend(),
                            record.session_id.clone(),
                            record.delivery.through_offset(),
                        )?,
                    ))
                } else {
                    Ok(crate::exec_transcripts::ViewTranscript::Local(
                        transcripts.local_store().await?,
                    ))
                }
            }
            TranscriptEndpoint::EmbeddedLocal => Ok(
                crate::exec_transcripts::ViewTranscript::Local(transcripts.local_store().await?),
            ),
        }
    }

    /// Resolve the unique configured target for a stable daemon principal.
    pub(crate) async fn target_for_daemon_id(&self, daemon_id: &str) -> Option<String> {
        match self.classify_daemon_endpoint(daemon_id).await {
            DaemonEndpoint::Configured { name, .. } => Some(name.to_owned()),
            DaemonEndpoint::AwaitingIdentity(_) | DaemonEndpoint::Removed => None,
            DaemonEndpoint::Verified { .. } => unreachable!("classification is cache-only"),
        }
    }

    /// Classify an identity using only already-cached facts. Configured daemon
    /// identities win over unverified candidates; an unverified candidate is
    /// never evidence that a saved endpoint was removed.
    async fn classify_daemon_endpoint<'a>(&'a self, daemon_id: &str) -> DaemonEndpoint<'a> {
        let mut candidates = Vec::new();
        for (name, target) in &self.targets {
            match target.cached_daemon_info().await {
                Some(info) if info.daemon_id == daemon_id => {
                    return DaemonEndpoint::Configured { name, target };
                }
                None if target.could_resolve_daemon(daemon_id) => {
                    candidates.push((name.as_str(), target));
                }
                _ => {}
            }
        }
        if candidates.is_empty() {
            DaemonEndpoint::Removed
        } else {
            DaemonEndpoint::AwaitingIdentity(candidates)
        }
    }

    /// Resolve a cached classification. Unknown candidates are observed
    /// concurrently and the matching identity releases the caller immediately;
    /// unrelated slow endpoints do not form another startup barrier.
    async fn resolve_daemon_endpoint<'a>(
        &'a self,
        daemon_id: &str,
        endpoint: DaemonEndpoint<'a>,
    ) -> anyhow::Result<DaemonEndpoint<'a>> {
        use futures_util::{StreamExt, stream::FuturesUnordered};
        match endpoint {
            DaemonEndpoint::Configured { name, .. } => {
                let target = self.verified_target(name).await?;
                anyhow::ensure!(
                    target.info().daemon_id == daemon_id,
                    "daemon binding changed while connecting"
                );
                Ok(DaemonEndpoint::Verified {
                    name: name.to_owned(),
                    target,
                })
            }
            DaemonEndpoint::AwaitingIdentity(candidates) => {
                let pending = FuturesUnordered::new();
                for (name, target) in candidates {
                    pending.push(async move { (name, target.resolve_ready().await) });
                }
                tokio::pin!(pending);
                let mut unavailable = None;
                while let Some((name, resolved)) = pending.next().await {
                    match resolved {
                        Ok(target) if target.info().daemon_id == daemon_id => {
                            return Ok(DaemonEndpoint::Verified {
                                name: name.to_owned(),
                                target,
                            });
                        }
                        Ok(_) => {}
                        Err(error) => unavailable = Some(error),
                    }
                }
                if let Some(error) = unavailable {
                    return Err(error.context(
                        "saved daemon identity is not verified yet; recovery remains pending",
                    ));
                }
                Ok(DaemonEndpoint::Removed)
            }
            endpoint @ (DaemonEndpoint::Verified { .. } | DaemonEndpoint::Removed) => Ok(endpoint),
        }
    }

    /// Resolve a saved principal during cold startup.
    async fn ready_target_for_daemon(
        &self,
        daemon_id: &str,
    ) -> anyhow::Result<Option<(String, VerifiedTarget<'_>)>> {
        match self
            .resolve_daemon_endpoint(daemon_id, self.classify_daemon_endpoint(daemon_id).await)
            .await?
        {
            DaemonEndpoint::Verified { name, target } => Ok(Some((name, target))),
            DaemonEndpoint::Removed => Ok(None),
            DaemonEndpoint::Configured { .. } | DaemonEndpoint::AwaitingIdentity(_) => {
                unreachable!("resolution returns only verified or removed endpoints")
            }
        }
    }

    /// None means that the verified daemon has a new instance. Unavailable or
    /// unverified endpoints remain errors so a later request can recover them.
    async fn resolve_session_target(
        &self,
        record: &SessionRecord,
    ) -> anyhow::Result<Option<(String, VerifiedTarget<'_>)>> {
        let (name, target) = self
            .ready_target_for_daemon(&record.daemon_id)
            .await?
            .with_context(|| {
                format!(
                    "session `{}` is bound to daemon `{}`, which is not configured",
                    record.session_id, record.daemon_id
                )
            })?;
        let info = target.info();
        let (daemon_id, daemon_instance_id) = (&info.daemon_id, &info.daemon_instance_id);
        if daemon_id != &record.daemon_id {
            anyhow::bail!(
                "session `{}` daemon binding changed from `{}` to `{daemon_id}`",
                record.session_id,
                record.daemon_id
            );
        }
        if daemon_instance_id != &record.daemon_instance_id {
            return Ok(None);
        }
        Ok(Some((name, target)))
    }

    async fn transcript_endpoint_for(
        &self,
        deadline: tokio::time::Instant,
    ) -> anyhow::Result<TranscriptEndpoint> {
        if self
            .exec_transcripts
            .as_ref()
            .is_some_and(|transcripts| !transcripts.output_enabled())
        {
            return Ok(TranscriptEndpoint::EmbeddedLocal);
        }
        match &self.local_endpoint {
            LocalEndpoint::Relay(_) => {
                let relay = self
                    .configured_target("local")?
                    .resolve_until(deadline)
                    .await?;
                let info = relay.info();
                Ok(if info.supports_transcript_sink {
                    TranscriptEndpoint::Daemon {
                        daemon_id: info.daemon_id.clone(),
                    }
                } else {
                    TranscriptEndpoint::EmbeddedLocal
                })
            }
            LocalEndpoint::None | LocalEndpoint::Embedded => Ok(TranscriptEndpoint::EmbeddedLocal),
        }
    }

    fn spawn_owned_work(
        &self,
        work: impl std::future::Future<Output = ()> + Send + 'static,
    ) -> anyhow::Result<()> {
        let owner = self
            .owner_work
            .upgrade()
            .context("exec operation owner has ended")?;
        let mut group = owner.lock().unwrap_or_else(|p| p.into_inner());
        let tasks = group
            .as_mut()
            .context("exec operation owner is shutting down")?;
        while let Some(result) = tasks.try_join_next() {
            if let Err(error) = result {
                tracing::error!(%error, "operation owner stopped unexpectedly");
            }
        }
        tasks.spawn(work);
        Ok(())
    }

    pub(crate) async fn run_owned_work<T, F>(&self, work: F) -> anyhow::Result<T>
    where
        T: Send + 'static,
        F: std::future::Future<Output = anyhow::Result<T>> + Send + 'static,
    {
        let (send, result) = tokio::sync::oneshot::channel();
        self.spawn_owned_work(async move {
            let _ = send.send(work.await);
        })?;
        result
            .await
            .context("operation owner stopped before returning its result")?
    }

    pub(crate) async fn start_exec_command(
        &self,
        target: String,
        request: ExecStartRequest,
        startup_cancel: tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<StartedExecStream> {
        let state = self.owned_worker_state();
        self.run_owned_work(async move {
            state
                .start_exec_command_owned(
                    target,
                    request,
                    startup_cancel,
                    remote_exec_host::ids::new_public_session_id,
                )
                .await
        })
        .await
    }

    async fn start_exec_command_owned(
        &self,
        target_name: String,
        request: ExecStartRequest,
        startup_cancel: tokio_util::sync::CancellationToken,
        mut new_session_id: impl FnMut() -> String + Send,
    ) -> anyhow::Result<StartedExecStream> {
        let _setup = self.begin_non_resumable_operation();
        anyhow::ensure!(
            !startup_cancel.is_cancelled(),
            "exec creation was cancelled"
        );
        let target = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
            target = self.verified_target(&target_name) => target?,
        };
        let info = target.info();
        let yield_policy = info.exec_yield_policy;
        if !info.capabilities.supports_exec {
            return Err(Error::new(
                RpcErrorCode::ExecDisabled,
                format!("target `{target_name}` does not support command execution"),
            )
            .into());
        }
        let transcripts = self
            .exec_transcripts
            .as_ref()
            .context("exec transcripts are disabled")?;
        let mut record = SessionRecord {
            persistent_fields: Default::default(),
            session_id: new_session_id(),
            target: target_name.clone(),
            daemon_id: info.daemon_id.clone(),
            daemon_session_id: String::new(),
            daemon_instance_id: info.daemon_instance_id.clone(),
            captured_through: 0,
            completion: None,
            delivery: SessionDelivery::Pending(0),
            intent: None,
            last_used_order: 0,
            transcript_endpoint: tokio::select! {
                biased;
                _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                endpoint = self.transcript_endpoint_for(target.deadline()) => endpoint?,
            },
        };
        // Claim the actual archive before creating a process or evicting a
        // live mapping. History can outlive that mapping, so its owner must
        // distinguish new creation from reopening an earlier command.
        let view = loop {
            anyhow::ensure!(
                !startup_cancel.is_cancelled(),
                "exec creation was cancelled"
            );
            if self.sessions.get(&record.session_id).await.is_some() {
                record.session_id = new_session_id();
                continue;
            }
            let transcript = tokio::select! {
                biased;
                _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                transcript = tokio::time::timeout_at(target.deadline(), self.view_transcript_for(&record)) => transcript.map_err(|_| Error::new(RpcErrorCode::RequestTimeout, "exec transcript endpoint setup timed out"))??,
            };
            let created = tokio::select! {
                biased;
                _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                result = tokio::time::timeout_at(target.deadline(), transcripts.create_view(&record, self.sessions.clone(), transcript)) => result.map_err(|_| Error::new(RpcErrorCode::RequestTimeout, "exec transcript setup timed out"))?,
            };
            match created {
                Ok(view) => break view,
                Err(error)
                    if error.downcast_ref::<Error>().is_some_and(|error| {
                        error.code.as_str() == RpcErrorCode::TranscriptExists.wire_value()
                    }) =>
                {
                    record.session_id = new_session_id();
                }
                Err(error) => return Err(error),
            }
        };
        let unpublished_view = view.clone();
        let result = async {
        anyhow::ensure!(
            !startup_cancel.is_cancelled(),
            "exec creation was cancelled"
        );
        let mut admission = self.reserve_exec_mapping(&startup_cancel).await?;
        let backend = target.backend();
        let starting = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
            result = target.start_exec(request) => result,
        };
        let pending = starting.map_err(DaemonClientError::into_anyhow)?;
        let acknowledged_at = tokio::time::Instant::now();
        let response = pending.response().clone();
        anyhow::ensure!(
            !response.daemon_session_id.is_empty() && !response.daemon_instance_id.is_empty(),
            "daemon returned malformed exec acknowledgement: missing session or instance identifier"
        );
        record.daemon_session_id = response.daemon_session_id.clone();
        record.daemon_instance_id = response.daemon_instance_id;
        let record = self.sessions.insert_allocated(record).await?;
        admission.commit_slot();
        if startup_cancel.is_cancelled() {
            drop(pending);
            self.abandon_exec_start(&record, view, backend).await;
            anyhow::bail!("exec creation was cancelled");
        }
        let accepting = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => {
                self.abandon_exec_start(&record, view, backend).await;
                anyhow::bail!("exec creation was cancelled");
            }
            result = pending.accept() => result,
        };
        let stream = match accepting {
            Ok(stream) => stream,
            Err(error) => {
                // ACK0 may have reached the daemon. Keep the known ID and the
                // owner until explicit cleanup finishes; caller cancellation
                // cannot interrupt this continuation.
                self.abandon_exec_start(&record, view, backend).await;
                return Err(error.into_anyhow());
            }
        };
        let mut warnings = response.warnings;
        warnings.extend(
            admission
                .evicted_session_ids
                .iter()
                .map(|id| remote_exec_proto::rpc::ExecWarning::session_evicted(id)),
        );
        let runtime = crate::exec_transcripts::ExecRuntimeStart {
            view: view.clone(),
            backend: Some(backend),
            daemon_identity: (record.daemon_id, record.daemon_instance_id),
            daemon_session_id: record.daemon_session_id,
            stream: Some(stream),
            startup_cancel: Some(startup_cancel),
            sessions: self.sessions.clone(),
        };
        let view = transcripts
            .get_or_start(&record.session_id, async move { Ok(runtime) })
            .await?;
        Ok(StartedExecStream {
            public_session_id: record.session_id,
            view,
            warnings,
            acknowledged_at,
            yield_policy,
        })
        }.await;
        if result.is_err()
            && self
                .sessions
                .get(&unpublished_view.public_session_id)
                .await
                .is_none()
        {
            unpublished_view.discard_unpublished().await;
        }
        result
    }

    async fn abandon_exec_start(
        &self,
        record: &SessionRecord,
        view: Arc<crate::exec_transcripts::ExecView>,
        backend: crate::target::TargetBackend,
    ) {
        let Some(transcripts) = &self.exec_transcripts else {
            return;
        };
        let cancel = tokio_util::sync::CancellationToken::new();
        cancel.cancel();
        let runtime = crate::exec_transcripts::ExecRuntimeStart {
            view,
            backend: Some(backend),
            daemon_identity: (record.daemon_id.clone(), record.daemon_instance_id.clone()),
            daemon_session_id: record.daemon_session_id.clone(),
            stream: None,
            startup_cancel: Some(cancel),
            sessions: self.sessions.clone(),
        };
        let _ = transcripts
            .get_or_start(&record.session_id, async move { Ok(runtime) })
            .await;
    }

    async fn exec_view_inner(
        &self,
        public_session_id: &str,
        allow_evicting: bool,
    ) -> Result<Option<std::sync::Arc<crate::exec_transcripts::ExecView>>, Error> {
        let Some(record) = self.sessions.get(public_session_id).await else {
            return Ok(None);
        };
        self.exec_view_for_record(&record, allow_evicting).await
    }

    pub(crate) async fn exec_view_for_record(
        &self,
        record: &SessionRecord,
        allow_evicting: bool,
    ) -> Result<Option<std::sync::Arc<crate::exec_transcripts::ExecView>>, Error> {
        let Some(transcripts) = self.exec_transcripts.as_ref() else {
            return Ok(None);
        };
        if !allow_evicting && self.sessions.check_use(&record.session_id, false).is_err() {
            return Ok(None);
        }
        let record = record.clone();
        let public_session_id = record.session_id.clone();
        let state = self.clone();
        transcripts
            .get_or_start(&public_session_id, async move {
                state.prepare_exec_resume(record).await
            })
            .await
            .map(Some)
    }

    async fn prepare_exec_resume(
        &self,
        record: SessionRecord,
    ) -> Result<
        crate::exec_transcripts::ExecRuntimeStart,
        crate::exec_transcripts::ExecInitializationFailure,
    > {
        use crate::exec_transcripts::ExecInitializationFailure;
        let unavailable = |message: &str| {
            ExecInitializationFailure::retry(Error::new(RpcErrorCode::DaemonUnavailable, message))
        };
        // This runs only when creating/recovering an observer, not on ordinary
        // writes. Restore from current committed progress, since the request's
        // routing snapshot may predate delivery or completion.
        let mut record = self
            .sessions
            .snapshot(&record.session_id)
            .ok_or_else(|| unavailable("execution session was removed before observer recovery"))?;
        let transcripts = self
            .exec_transcripts
            .as_ref()
            .ok_or_else(|| unavailable("exec transcript recovery is unavailable"))?;
        let endpoint = self.classify_daemon_endpoint(&record.daemon_id).await;
        let endpoint = match (record.completion.is_none(), endpoint) {
            (true, endpoint @ DaemonEndpoint::AwaitingIdentity(_)) => self
                .resolve_daemon_endpoint(&record.daemon_id, endpoint)
                .await
                .map_err(|error| {
                    unavailable(&format!("execution endpoint is unavailable: {error:#}"))
                })?,
            (_, endpoint) => endpoint,
        };
        let (target_name, backend) = match endpoint {
            DaemonEndpoint::Configured { name, target } => {
                (Some(name.to_owned()), Some(target.backend()))
            }
            DaemonEndpoint::Verified { name, target } => (Some(name), Some(target.backend())),
            DaemonEndpoint::AwaitingIdentity(candidates) if record.completion.is_some() => {
                match candidates
                    .into_iter()
                    .find(|(name, _)| *name == record.target)
                {
                    Some((name, target)) => (Some(name.to_owned()), Some(target.backend())),
                    None => (None, None),
                }
            }
            DaemonEndpoint::AwaitingIdentity(_) => {
                return Err(unavailable(
                    "execution endpoint identity is not verified yet; recovery remains pending",
                ));
            }
            DaemonEndpoint::Removed => (None, None),
        };
        if let Some(name) = target_name {
            if record.target != name {
                self.sessions
                    .rebind_target(&record.session_id, &name)
                    .await
                    .map_err(|error| {
                        unavailable(&format!("cannot update recovered exec target: {error:#}"))
                    })?;
                record.target = name;
            }
        }
        let transcript = self.view_transcript_for(&record).await.map_err(|error| {
            unavailable(&format!("exec archive endpoint is unavailable: {error:#}"))
        })?;
        let view = transcripts
            .open_view(&record, self.sessions.clone(), transcript)
            .await
            .map_err(|error| {
                ExecInitializationFailure::archive(
                    error,
                    record.clone(),
                    self.sessions.clone(),
                    backend.clone(),
                )
            })?;
        Ok(crate::exec_transcripts::ExecRuntimeStart {
            view,
            backend,
            daemon_identity: (record.daemon_id, record.daemon_instance_id),
            daemon_session_id: record.daemon_session_id,
            stream: None,
            startup_cancel: None,
            sessions: self.sessions.clone(),
        })
    }

    pub(crate) async fn write_exec_session(
        &self,
        record: &SessionRecord,
        chars: String,
        pty_size: Option<remote_exec_proto::rpc::ExecPtySize>,
    ) -> anyhow::Result<ExecSessionWrite> {
        let Some((target_name, target)) = self.resolve_session_target(record).await? else {
            return Err(Error::new(RpcErrorCode::ExecSessionLost, "").into());
        };
        crate::request_context::set_current_target(target_name.as_str());
        // The binding was resolved once by the caller. Only mutable authority
        // needs rechecking after endpoint recovery; the snapshot is not a lease.
        self.sessions.check_use(&record.session_id, true)?;
        let info = target.info();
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
        let link = target.link();
        let response = link.exec_write(&request, target.request_timeout()).await;
        let response = match response {
            Ok(response) => response,
            Err(err) if err.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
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

    async fn file_tool_target(&self, name: &str) -> anyhow::Result<VerifiedTarget<'_>> {
        let target = self.verified_target(name).await?;
        let info = target.info();
        if !info.capabilities.supports_file_tools {
            return Err(Error::new(
                RpcErrorCode::FileToolsDisabled,
                format!("target `{name}` does not support file tools"),
            )
            .into());
        }
        Ok(target)
    }

    pub(crate) async fn file_read(
        &self,
        name: &str,
        req: &FileReadRequest,
    ) -> anyhow::Result<FileReadResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(
            name,
            target.file_read(req, self.tools.file.max_read_bytes).await,
        )
    }

    pub(crate) async fn file_write(
        &self,
        name: &str,
        req: FileWriteRequest,
    ) -> anyhow::Result<FileWriteResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(name, target.file_write(req).await)
    }

    pub(crate) async fn file_edit(
        &self,
        name: &str,
        req: FileEditRequest,
    ) -> anyhow::Result<FileEditResponse> {
        let target = self.file_tool_target(name).await?;
        self.normalize_target_result(name, target.file_edit(req).await)
    }

    pub(crate) async fn invalidate_target_exec_sessions(
        &self,
        target: &str,
        daemon_instance_id: &str,
    ) -> usize {
        let daemon_id = self.configured_target(target).ok();
        let Some(daemon_id) = daemon_id else {
            return 0;
        };
        let Some(info) = daemon_id.cached_daemon_info().await else {
            return 0;
        };
        let records = self
            .sessions
            .records_for_daemon_instance(&info.daemon_id, daemon_instance_id)
            .await;
        // The output owner resolves the verified source change and commits its
        // single result. Watchers only ensure a persisted mapping has that owner.
        for record in &records {
            let _ = self.exec_view_inner(&record.session_id, true).await;
        }
        records.len()
    }

    pub(crate) async fn transfer_endpoint(
        &self,
        name: &str,
    ) -> anyhow::Result<(
        Arc<crate::daemon_link::DaemonLink>,
        tokio::time::Instant,
        Duration,
    )> {
        let target = self.verified_target(name).await?;
        let timeout = target.backend().remote_client().map_or_else(
            || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
            crate::daemon_client::DaemonClient::request_timeout,
        );
        let link = target.link();
        Ok((link, target.deadline(), timeout))
    }

    pub(crate) async fn port_forward_side(
        &self,
        name: &str,
    ) -> anyhow::Result<port_forward::SideHandle> {
        let handle = self.verified_target(name).await?;
        let info = handle.info();
        if !info.capabilities.supports_compatible_port_forward() {
            return Err(Error::new(
                RpcErrorCode::ForwardUnsupported,
                format!("target `{name}` does not support port forwarding"),
            )
            .into());
        }
        Ok(port_forward::SideHandle::target(
            name.to_string(),
            handle.handle().clone(),
            info.daemon_id.clone(),
            info.daemon_instance_id.clone(),
        ))
    }
}

fn admin_session(record: &crate::session_store::SessionRecord) -> crate::admin::AdminSession {
    use remote_exec_proto::wire_contract::{BrokerCompletion, ProcessExit, SourceOutcome};

    let (state, exit_code) = if let Some(completion) = &record.completion {
        match completion {
            BrokerCompletion::SourceLost(_) => (crate::admin::AdminSessionState::Lost, None),
            BrokerCompletion::Captured(terminal) => match &terminal.outcome {
                SourceOutcome::Exited(exit) => (
                    crate::admin::AdminSessionState::Exited,
                    Some(match exit {
                        ProcessExit::Code(code) => *code,
                        ProcessExit::Signal(signal) => 128 + *signal,
                    }),
                ),
                SourceOutcome::CaptureFailed(_) => (crate::admin::AdminSessionState::Lost, None),
            },
        }
    } else if record.intent.is_some() {
        (crate::admin::AdminSessionState::Stopping, None)
    } else {
        (crate::admin::AdminSessionState::ActiveOrUnconfirmed, None)
    };

    crate::admin::AdminSession {
        session_id: record.session_id.clone(),
        target: record.target.clone(),
        daemon_id: record.daemon_id.clone(),
        state,
        captured_through: record.captured_through,
        delivered_through: record.delivery.through_offset(),
        exit_code,
        close_cause: record.intent,
    }
}

pub(crate) fn unknown_process_id_message(session_id: &str) -> String {
    format!("Unknown process id {session_id}")
}

#[cfg(test)]
mod recovery_tests {
    use remote_exec_proto::wire_contract::*;

    use crate::config::BrokerConfig;
    use crate::exec_transcripts::ExecViewStatus;
    use crate::session_store::TranscriptEndpoint;

    #[tokio::test]
    async fn stdin_checks_the_saved_daemon_and_current_exec_capability_before_dispatch() {
        use crate::{
            config::TargetConfig,
            daemon_client::{DaemonClient, DaemonIdentityDirectory},
            daemon_link::health_tests::peer_link_with_exec_support,
            reverse_transport::ReverseTargetConnection,
            target::{TargetBackend, TargetHandle},
        };
        use remote_exec_proto::{error::Error, rpc::RpcErrorCode};

        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")},
        })).unwrap();
        let mut state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let (link, _peer, mut inbound, _gate) = peer_link_with_exec_support(false).await;
        let info = link.cached_info();
        let config: TargetConfig = toml::from_str(r#"base_url = "reverse""#).unwrap();
        let client = DaemonClient::new(
            "test",
            &config,
            Some(ReverseTargetConnection::from_test_link(link)),
            "broker",
            Default::default(),
            DaemonIdentityDirectory::default().target("test"),
        )
        .unwrap();
        state.targets.insert(
            "test".into(),
            TargetHandle::unavailable(TargetBackend::remote(client), None),
        );
        for daemon in ["removed-daemon", &info.daemon_id] {
            let record = state
                .sessions
                .insert_new(
                    "test".into(),
                    daemon.into(),
                    "private".into(),
                    info.daemon_instance_id.clone(),
                    TranscriptEndpoint::EmbeddedLocal,
                )
                .await
                .unwrap();
            let Err(error) = state
                .write_exec_session(&record, "must not be sent".into(), None)
                .await
            else {
                panic!("stdin accepted a session with unavailable exec");
            };
            if daemon == "removed-daemon" {
                assert!(error.to_string().contains("not configured"), "{error}");
            } else {
                let error = error.downcast_ref::<Error>().unwrap();
                assert_eq!(error.code.as_str(), RpcErrorCode::ExecDisabled.wire_value());

                // Resolved metadata remains a snapshot. Reusing it must still
                // observe a later close/removal in the authority before send.
                assert!(record.intent.is_none());
                state
                    .sessions
                    .set_intent(&record.session_id, ExecCloseCause::Abandoned)
                    .await
                    .unwrap();
                let error = state
                    .write_exec_session(&record, "must not be sent".into(), None)
                    .await
                    .err()
                    .expect("stale snapshot ignored close intent");
                assert_eq!(
                    error.downcast_ref::<Error>().unwrap().code.as_str(),
                    RpcErrorCode::ExecSessionClosing.wire_value()
                );
                state.sessions.remove(&record.session_id).await.unwrap();
                let error = state
                    .write_exec_session(&record, "must not be sent".into(), None)
                    .await
                    .err()
                    .expect("stale snapshot ignored removal");
                assert_eq!(
                    error.downcast_ref::<Error>().unwrap().code.as_str(),
                    RpcErrorCode::UnknownSession.wire_value()
                );
            }
            assert!(matches!(
                inbound.try_recv(),
                Err(tokio::sync::mpsc::error::TryRecvError::Empty)
            ));
        }
    }

    #[tokio::test]
    async fn new_exec_retries_a_retained_archive_name_before_starting_a_source() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")},
            "local": {"default_workdir":dir.path(), "allow_login_shell":false, "pty":"none",
                "exec_replay":{"dir":dir.path().join("replay")}}
        })).unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let store = state
            .exec_transcripts
            .as_ref()
            .unwrap()
            .local_store()
            .await
            .unwrap();
        let occupied = "sess_0123456789abcdef";
        let old = store.create_session(occupied).await.unwrap();
        store
            .append(occupied, 0, b"previous command")
            .await
            .unwrap();
        let available = "sess_fedcba9876543210";
        let mut ids = [occupied, available].into_iter();
        let started = state
            .start_exec_command_owned(
                "local".into(),
                remote_exec_proto::rpc::ExecStartRequest {
                    cmd: if cfg!(windows) {
                        "echo fresh"
                    } else {
                        "printf fresh"
                    }
                    .into(),
                    workdir: None,
                    shell: None,
                    tty: false,
                    login: Some(false),
                },
                tokio_util::sync::CancellationToken::new(),
                || {
                    ids.next()
                        .expect("a collision must retry before spawning")
                        .to_string()
                },
            )
            .await
            .unwrap();
        assert_eq!(started.public_session_id, available);
        assert!(state.sessions.get(occupied).await.is_none());
        assert!(state.sessions.get(available).await.is_some());
        assert_eq!(std::fs::read(old.path).unwrap(), b"previous command");
        started
            .view
            .wait_until_finished(std::time::Duration::from_secs(5))
            .await;
        let fetch = started.view.prepare_fetch(Some(100)).await.unwrap();
        assert!(fetch.fetch().text.contains("fresh"));
        fetch.accept();
        state.shutdown_connections().await;
    }

    #[tokio::test]
    async fn cancelled_waiter_retains_rotation_guard_until_owned_cleanup_finishes() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id": "a30fbd32-9e0a-48ab-a42a-90cdf032596e",
            "state_dir": dir.path().join("state"),
            "exec_output": { "dir": dir.path().join("transcripts") },
        }))
        .unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let owner_state = state.owned_worker_state();
        let caller_state = state.clone();
        let (started, started_rx) = tokio::sync::oneshot::channel();
        let (cleanup, cleanup_rx) = tokio::sync::oneshot::channel();
        let (finished, finished_rx) = tokio::sync::oneshot::channel();
        let waiter = tokio::spawn(async move {
            caller_state
                .run_owned_work(async move {
                    let guard = owner_state.begin_non_resumable_operation();
                    let _ = started.send(());
                    let _ = cleanup_rx.await;
                    drop(guard);
                    let _ = finished.send(());
                    Ok(())
                })
                .await
        });
        started_rx.await.unwrap();
        waiter.abort();
        assert!(waiter.await.unwrap_err().is_cancelled());
        assert_eq!(
            state
                .non_resumable_operations
                .load(std::sync::atomic::Ordering::Acquire),
            1
        );
        cleanup.send(()).unwrap();
        finished_rx.await.unwrap();
        assert_eq!(
            state
                .non_resumable_operations
                .load(std::sync::atomic::Ordering::Acquire),
            0
        );
    }

    #[tokio::test]
    async fn dropping_state_cancels_unavailable_retirement_recovery_without_a_reference_cycle() {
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
                "missing".to_string(),
                "missing-daemon".to_string(),
                "missing-session".to_string(),
                "old-instance".to_string(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        state
            .sessions
            .set_intent(
                &record.session_id,
                remote_exec_proto::wire_contract::ExecCloseCause::CapacityEvicted,
            )
            .await
            .unwrap();
        drop(state);
        let state = crate::build_state(config).await.unwrap();
        let released = std::sync::Arc::downgrade(&state._state_lock);
        drop(state);
        for _ in 0..100 {
            if released.upgrade().is_none() {
                return;
            }
            tokio::task::yield_now().await;
        }
        panic!("retirement recovery retained the broker state after its owner was dropped");
    }

    #[tokio::test]
    async fn shutdown_joins_sink_manager_and_pending_initialization_with_handles_retained() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")},
        })).unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        // Cancellation can drop a producer which tries to hand work back to
        // the root. Shutdown must already have closed that same admission lock.
        struct SpawnOnDrop {
            state: super::BrokerState,
            rejected: std::sync::Arc<std::sync::atomic::AtomicBool>,
        }
        impl Drop for SpawnOnDrop {
            fn drop(&mut self) {
                self.rejected.store(
                    self.state.spawn_owned_work(std::future::pending()).is_err(),
                    std::sync::atomic::Ordering::SeqCst,
                );
            }
        }
        let rejected = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
        let late_submit = SpawnOnDrop {
            state: state.owned_worker_state(),
            rejected: rejected.clone(),
        };
        let producer_entered = tokio_util::sync::CancellationToken::new();
        let producer = producer_entered.clone();
        state
            .spawn_owned_work(async move {
                let _late_submit = late_submit;
                producer.cancel();
                std::future::pending::<()>().await;
            })
            .unwrap();
        producer_entered.cancelled().await;
        let transcripts = state.exec_transcripts.as_ref().unwrap().clone();
        let sink = transcripts
            .remote_sink(state.targets["local"].backend(), "idle-archive".into(), 0)
            .unwrap();
        let sink_error = sink.open().await.unwrap_err();
        let sink_error = sink_error
            .downcast_ref::<remote_exec_proto::error::Error>()
            .expect("unsupported local sink is structured");
        assert_eq!(sink_error.code.as_str(), "internal_error");
        assert_eq!(sink_error.operation.as_deref(), Some("transcript_sink"));
        assert_eq!(
            sink_error
                .details
                .get("reason")
                .and_then(|value| value.as_str()),
            Some("sink_unsupported")
        );
        let entered = tokio_util::sync::CancellationToken::new();
        let initialization = entered.clone();
        let pending_owner = transcripts.clone();
        let waiter = tokio::spawn(async move {
            pending_owner
                .get_or_start("pending-initialization", async move {
                    initialization.cancel();
                    std::future::pending().await
                })
                .await
        });
        entered.cancelled().await;
        tokio::time::timeout(
            std::time::Duration::from_secs(2),
            state.shutdown_connections(),
        )
        .await
        .expect("shutdown must join even when callers retain sink and runtime handles");
        assert!(
            rejected.load(std::sync::atomic::Ordering::SeqCst),
            "a retiring producer must not create an unjoined shutdown task"
        );
        assert!(state.run_owned_work(async { Ok(()) }).await.is_err());
        assert!(waiter.await.unwrap().is_err());
        let closed_error = sink.open().await.unwrap_err();
        let closed_error = closed_error
            .downcast_ref::<remote_exec_proto::error::Error>()
            .expect("closed sink errors stay structured");
        assert_eq!(closed_error.code.as_str(), "internal_error");
        assert_eq!(closed_error.operation.as_deref(), Some("transcript_sink"));
        assert_eq!(
            closed_error
                .details
                .get("reason")
                .and_then(|value| value.as_str()),
            Some("sink_closed")
        );
        let resumed = transcripts
            .get_or_start("new-work", async {
                panic!("shutdown cannot accept another initializer")
            })
            .await;
        assert!(resumed.is_err());
    }

    #[tokio::test]
    async fn unverified_optional_identity_is_pending_and_never_proof_of_endpoint_removal() {
        for expected in [None, Some("another-daemon")] {
            let dir = tempfile::tempdir().unwrap();
            let mut config: serde_json::Value = serde_json::json!({
                "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
                "exec_output":{"dir":dir.path().join("transcripts")},
                "targets":{"unverified":{"base_url":"http://127.0.0.1:1", "allow_insecure_http":true}},
            });
            if let Some(expected) = expected {
                config["targets"]["unverified"]["expected_daemon_id"] = expected.into();
            }
            let config: BrokerConfig = serde_json::from_value(config).unwrap();
            let state = crate::build_state(config.into_validated().unwrap())
                .await
                .unwrap();
            assert!(
                matches!(
                    state.classify_daemon_endpoint("missing-daemon").await,
                    super::DaemonEndpoint::AwaitingIdentity(_)
                ) == expected.is_none()
            );
            state.shutdown_connections().await;
        }
    }

    #[tokio::test]
    async fn removed_source_retirement_reclaims_its_mapping_after_restart() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")}, "max_exec_sessions":1,
        })).unwrap();
        let config = config.into_validated().unwrap();
        let state = crate::build_state(config.clone()).await.unwrap();
        let record = state
            .sessions
            .insert_new(
                "removed".into(),
                "removed-daemon".into(),
                "private".into(),
                "old-instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        state
            .sessions
            .set_intent(&record.session_id, ExecCloseCause::CapacityEvicted)
            .await
            .unwrap();
        drop(state);
        let state = crate::build_state(config).await.unwrap();
        let mut changes = state.sessions.subscribe();
        tokio::time::timeout(std::time::Duration::from_secs(2), async {
            while state.sessions.snapshot(&record.session_id).is_some() {
                changes.changed().await.unwrap();
            }
        })
        .await
        .expect("a removed endpoint cannot leave a retirement permanently occupying capacity");
        let cancel = tokio_util::sync::CancellationToken::new();
        let reservation = state.reserve_exec_mapping(&cancel).await.unwrap();
        assert!(reservation.evicted_session_ids.is_empty());
    }

    #[tokio::test]
    async fn restart_preserves_embedded_archive_after_switching_to_relay() {
        for terminal in [
            Some(SourceTerminal {
                final_offset: 9,
                outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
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
                    TranscriptEndpoint::EmbeddedLocal,
                )
                .await
                .unwrap();
            let store = state
                .exec_transcripts
                .as_ref()
                .unwrap()
                .local_store()
                .await
                .unwrap();
            store.create_session(&record.session_id).await.unwrap();
            store
                .append(&record.session_id, 0, b"seen:tail")
                .await
                .unwrap();
            state
                .sessions
                .set_delivered_offset(&record.session_id, 5)
                .await
                .unwrap();
            let completion = match &terminal {
                Some(terminal) => BrokerCompletion::Captured(terminal.clone()),
                None => BrokerCompletion::SourceLost(ExecSourceLost {
                    reason: ExecLossReason::SourceGone,
                    error: None,
                    known_terminal: None,
                }),
            };
            let seal = TranscriptSeal {
                completion: completion.clone(),
                captured_through: 9,
            };
            store.seal(&record.session_id, &seal).await.unwrap();
            state
                .sessions
                .complete(&record.session_id, 9, completion)
                .await
                .unwrap();
            drop(store);
            let released = std::sync::Arc::downgrade(&state._state_lock);
            drop(state);
            assert!(
                released.upgrade().is_none(),
                "broker state lock still has a runtime owner"
            );

            let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            let mut config = config.into_inner();
            config.local = Some(crate::config::LocalConfig::Remote("new-relay".into()));
            config.targets.insert(
                "new-relay".into(),
                serde_json::from_value(serde_json::json!({
                    "base_url": format!("http://{}", listener.local_addr().unwrap()),
                    "allow_insecure_http": true,
                    "expected_daemon_id": "unrelated-new-daemon",
                    "timeouts": {"connect_ms": 50, "startup_probe_ms": 50}
                }))
                .unwrap(),
            );
            let restarted = crate::build_state(config.into_validated().unwrap())
                .await
                .unwrap();
            let view = restarted
                .exec_view_for_record(&record, false)
                .await
                .unwrap()
                .unwrap();
            let offered = view.prepare_fetch(Some(100)).await.unwrap();
            let fetch = offered.fetch().clone();
            offered.accept();
            assert_eq!(fetch.text, "tail");
            assert_eq!(fetch.to_offset, 9);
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
    #[tokio::test]
    async fn cancelled_admission_waiter_does_not_claim_or_retire_an_existing_mapping() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")}, "max_exec_sessions":1,
        })).unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let record = state
            .sessions
            .insert_new(
                "missing".into(),
                "missing-daemon".into(),
                "private".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let admission = state.exec_admission.lock().await;
        let cancel = tokio_util::sync::CancellationToken::new();
        let waiter_state = state.clone();
        let waiter_cancel = cancel.clone();
        let waiter =
            tokio::spawn(async move { waiter_state.reserve_exec_mapping(&waiter_cancel).await });
        tokio::task::yield_now().await;
        cancel.cancel();
        drop(admission);
        assert!(waiter.await.unwrap().is_err());
        assert!(
            state
                .sessions
                .get(&record.session_id)
                .await
                .unwrap()
                .intent
                .is_none()
        );
        assert_eq!(state.sessions.len().await, 1);
        assert_eq!(state.sessions.pending_count(), 0);
    }
    #[tokio::test]
    async fn cancelled_start_waiter_keeps_claimed_retirement_in_the_root_work_group() {
        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")}, "max_exec_sessions":1,
        })).unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let record = state
            .sessions
            .insert_new(
                "missing".into(),
                "missing-daemon".into(),
                "private".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let worker = state.owned_worker_state();
        let cancel = tokio_util::sync::CancellationToken::new();
        let waiter_cancel = cancel.clone();
        let waiter = tokio::spawn(async move { worker.reserve_exec_mapping(&waiter_cancel).await });
        let deadline = tokio::time::Instant::now() + std::time::Duration::from_secs(1);
        while state
            .sessions
            .get(&record.session_id)
            .await
            .unwrap()
            .intent
            .is_none()
        {
            assert!(
                tokio::time::Instant::now() < deadline,
                "retirement was never claimed"
            );
            tokio::task::yield_now().await;
        }
        cancel.cancel();
        assert!(waiter.await.unwrap().is_err());
        {
            let mut group = state.owned_work.lock().unwrap();
            let tasks = group.as_mut().unwrap();
            assert_eq!(
                tasks.len(),
                1,
                "retirement belongs to the broker, not the cancelled setup state"
            );
            assert!(
                tasks.try_join_next().is_none(),
                "retirement was aborted with the caller"
            );
        }
        // Simulate the endpoint's recovery confirming that this claimed record
        // has retired; its existing owner must now complete successfully.
        state.sessions.remove(&record.session_id).await.unwrap();
        let result = loop {
            if let Some(result) = state
                .owned_work
                .lock()
                .unwrap()
                .as_mut()
                .unwrap()
                .try_join_next()
            {
                break result;
            }
            assert!(
                tokio::time::Instant::now() < deadline,
                "retirement owner did not complete"
            );
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        };
        assert!(
            result.is_ok(),
            "retirement task was aborted instead of completing"
        );
    }
}
