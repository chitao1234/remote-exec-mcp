use std::sync::{Arc, Mutex as StdMutex, Weak};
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
    target::{DaemonEndpoint, InstanceConnection, TargetHandle, TargetRoutes, VerifiedTarget},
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
    pub(crate) routes: Arc<TargetRoutes>,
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
    owned_work: OwnedWork,
    pub(crate) _state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    pub(crate) port_forwards: port_forward::PortForwardStore,
    routes: Arc<TargetRoutes>,
    _reverse_transport: Option<crate::reverse_transport::ReverseTransportManager>,
}

type WorkGroup = StdMutex<Option<tokio::task::JoinSet<()>>>;

#[derive(Clone)]
enum OwnedWork {
    Owner(Arc<WorkGroup>),
    Worker(Weak<WorkGroup>),
}

impl OwnedWork {
    fn group(&self) -> Option<Arc<WorkGroup>> {
        match self {
            Self::Owner(group) => Some(group.clone()),
            Self::Worker(group) => group.upgrade(),
        }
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

pub(crate) struct ExecMappingReservation {
    slot: SessionReservation,
    pub(crate) evicted_session_ids: Vec<String>,
}

impl BrokerState {
    pub(crate) fn new(init: BrokerStateInit) -> Self {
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
            owned_work: OwnedWork::Owner(Arc::new(StdMutex::new(
                Some(tokio::task::JoinSet::new()),
            ))),
            _state_lock: init.state_lock,
            port_forwards: init.port_forwards,
            routes: init.routes,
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
        if let OwnedWork::Owner(group) = &self.owned_work {
            state.owned_work = OwnedWork::Worker(Arc::downgrade(group));
        }
        state
    }

    pub(crate) fn configured_target_count(&self) -> usize {
        self.routes.len()
    }

    pub(crate) async fn shutdown_connections(&self) {
        // Stop request continuations before closing their observer group. This
        // detaches broker streams; it does not stop resumable daemon commands.
        let work = match &self.owned_work {
            OwnedWork::Owner(group) => group.lock().unwrap().take(),
            OwnedWork::Worker(_) => None,
        };
        if let Some(mut work) = work {
            work.abort_all();
            while work.join_next().await.is_some() {}
        }
        if let Some(transcripts) = &self.exec_transcripts {
            transcripts.shutdown().await;
        }
        if let Some(reverse) = &self._reverse_transport {
            reverse.shutdown().await;
        }
        let backends: Vec<_> = self
            .routes
            .snapshot()
            .values()
            .map(TargetHandle::backend)
            .collect();
        futures_util::future::join_all(backends.iter().map(|backend| backend.shutdown())).await;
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
            if self.sessions.occupied_slots() < self.sessions.capacity() {
                return Ok(ExecMappingReservation {
                    slot: self.sessions.reserve_slot(),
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

    /// Rotate mux connections that are old enough and currently idle.
    pub(crate) async fn rotate_connections_if_due(&self) {
        let Some(min_age) = self.connection_rotate_after else {
            return;
        };
        for (name, handle) in self.routes.snapshot() {
            if handle.backend().remote_client().is_some_and(|client| {
                client.rotate_connection_if_idle(min_age, |instance| {
                    self.port_forwards.has_forward_involving(instance)
                })
            }) {
                tracing::info!(target = %name, "rotating idle daemon connection");
            }
        }
    }

    pub(crate) async fn target_status_snapshots(&self) -> Vec<TargetStatusSnapshot> {
        let targets = self.routes.snapshot();
        let mut snapshots = Vec::with_capacity(targets.len());
        for (name, handle) in targets {
            let status = handle.cached_status().await;
            snapshots.push(TargetStatusSnapshot {
                name,
                healthy: status.healthy,
                health_status: status.health_status,
                daemon_info: status.daemon_info,
            });
        }
        snapshots
    }

    pub(crate) fn expire_dynamic_targets(&self) {
        if !self.routes.has_dynamic_reverse() {
            return;
        }
        let mut protected = self.port_forwards.live_dynamic_daemons();
        self.sessions.protect_dynamic_targets(&mut protected);
        // Match the daemon's disconnected-owner retention for idle routes.
        let Some(cutoff) = tokio::time::Instant::now().checked_sub(Duration::from_secs(3600))
        else {
            // A fresh monotonic clock may not have an hour of representable history yet.
            return;
        };
        self.routes.expire_dynamic(&protected, cutoff);
    }

    pub(crate) fn admin_password_matches(&self, password: Option<&str>) -> bool {
        if !self.admin_enabled {
            return false;
        }
        self.admin_password.as_deref().is_none_or(|expected| {
            password.is_some_and(|password| expected.as_bytes() == password.as_bytes())
        })
    }

    pub(crate) fn admin_enabled(&self) -> bool {
        self.admin_enabled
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

    pub(crate) fn admin_targets(&self) -> Vec<crate::admin::AdminTarget> {
        self.routes
            .snapshot()
            .into_iter()
            .map(|(name, target)| admin_target(&name, &target))
            .collect()
    }

    pub(crate) fn admin_target(&self, name: &str) -> anyhow::Result<crate::admin::AdminTarget> {
        let target = self
            .routes
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))?;
        Ok(admin_target(name, &target))
    }

    pub(crate) fn admin_reconnect_target(
        &self,
        name: &str,
    ) -> anyhow::Result<crate::admin::AdminTargetActionResult> {
        let target = self
            .routes
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))?;
        let action = match target.request_reconnect() {
            Some(true) => crate::admin::AdminTargetAction::ReconnectStarted,
            Some(false) => crate::admin::AdminTargetAction::AlreadyDisconnected,
            None => anyhow::bail!("target `{name}` does not have a reconnectable remote link"),
        };
        Ok(crate::admin::AdminTargetActionResult {
            target: name.to_owned(),
            action,
        })
    }

    pub(crate) fn admin_evict_target(
        &self,
        name: &str,
    ) -> anyhow::Result<crate::admin::AdminTargetActionResult> {
        let target = self
            .routes
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))?;
        let transport = target.dynamic_reverse().with_context(|| {
            format!("target `{name}` is statically configured and cannot be evicted")
        })?;
        anyhow::ensure!(
            !self.sessions.has_dynamic_target_work(name, transport),
            "dynamic target `{name}` still has unfinished exec or cleanup work"
        );
        anyhow::ensure!(
            !self.port_forwards.has_target_work(name),
            "dynamic target `{name}` still has active forward or unconfirmed cleanup"
        );
        self.routes.evict_dynamic(name)?;
        Ok(crate::admin::AdminTargetActionResult {
            target: name.to_owned(),
            action: crate::admin::AdminTargetAction::Evicted,
        })
    }

    pub(crate) async fn admin_forwards(&self) -> Vec<remote_exec_proto::public::ForwardPortEntry> {
        self.port_forwards
            .list(&crate::port_forward::PortForwardFilter {
                listen_side: None,
                connect_side: None,
                forward_ids: Vec::new(),
            })
            .await
    }

    pub(crate) async fn admin_close_forwards(
        &self,
        forward_ids: &[String],
    ) -> anyhow::Result<Vec<remote_exec_proto::public::ForwardPortEntry>> {
        anyhow::ensure!(
            !forward_ids.is_empty(),
            "at least one forward id is required"
        );
        let ids = forward_ids
            .iter()
            .cloned()
            .map(remote_exec_proto::port_forward::ForwardId::from)
            .collect::<Vec<_>>();
        self.port_forwards.close(&ids).await
    }

    pub(crate) fn admin_sessions(&self, target: Option<&str>) -> Vec<crate::admin::AdminSession> {
        let mut records = self
            .sessions
            .records()
            .into_iter()
            .map(|record| (self.session_target_name(&record), record))
            .filter(|(name, _)| target.is_none_or(|target| name.as_ref() == target))
            .collect::<Vec<_>>();
        records.sort_by_key(|(_, record)| std::cmp::Reverse(record.last_used_order));
        records
            .into_iter()
            .map(|(name, record)| admin_session(&record, &name))
            .collect()
    }

    pub(crate) fn admin_session(
        &self,
        session_id: &str,
    ) -> Result<crate::admin::AdminSession, Error> {
        self.sessions
            .resolve_session(session_id)
            .map(|record| admin_session(&record, &self.session_target_name(&record)))
    }

    pub(crate) async fn admin_stop_session(
        &self,
        session_id: &str,
    ) -> anyhow::Result<crate::admin::AdminStopResult> {
        let (session_id, status) = self.sessions.request_stop(session_id).await?;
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
        Ok(crate::admin::AdminStopResult { session_id, status })
    }

    fn configured_target(&self, name: &str) -> anyhow::Result<TargetHandle> {
        self.routes
            .get(name)
            .with_context(|| format!("unknown target `{name}`"))
    }

    async fn verified_target(&self, name: &str) -> anyhow::Result<VerifiedTarget> {
        self.configured_target(name)?.resolve_ready().await
    }

    fn normalize_target_result<T>(result: Result<T, DaemonClientError>) -> anyhow::Result<T> {
        result.map_err(DaemonClientError::into_anyhow)
    }

    pub(crate) fn session_target_name(&self, record: &SessionRecord) -> Arc<str> {
        self.routes
            .identities
            .target_for(&record.daemon_id, record.dynamic_reverse)
            .unwrap_or_else(|| Arc::from(record.target.as_str()))
    }

    pub(crate) fn exec_yield_policy(
        &self,
        record: &SessionRecord,
    ) -> remote_exec_proto::wire_contract::ExecYieldPolicy {
        self.routes
            .identities
            .connection(&record.daemon_id, record.dynamic_reverse)
            .last_info
            .map(|info| info.exec_yield_policy)
            .unwrap_or_else(|| remote_exec_host::config::YieldTimeConfig::default().into())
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
        crate::request_context::set_current_target(self.session_target_name(&record).as_ref());
        if let Some(target) = requested_target {
            // The saved name still identifies the request while a dynamic
            // daemon is waiting to register again after broker startup.
            if record.dynamic_reverse.is_some()
                && target == record.target
                && self.routes.get(target).is_none()
            {
                return Ok(record);
            }
            let handle = self.configured_target(target)?;
            let daemon_id = if let Some(info) = handle.cached_daemon_info() {
                info.daemon_id.clone()
            } else {
                handle.resolve_ready().await?.info().daemon_id.clone()
            };
            anyhow::ensure!(
                daemon_id == record.daemon_id && handle.dynamic_reverse() == record.dynamic_reverse,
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
        if let InstanceConnection::Connected(link, timeout) =
            self.routes.instance_connection(&record.daemon_instance())
        {
            let id = record.daemon_session_id.clone();
            self.spawn_owned_work(async move {
                let _ = link
                    .exec_write(
                        &ExecWriteRequest {
                            daemon_session_id: id,
                            chars: String::new(),
                            pty_size: None,
                        },
                        timeout,
                    )
                    .await;
            })?;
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
        Self::normalize_target_result(target.patch_apply(req).await)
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
        let result = target.image_read(req).await.map_err(|mut failure| {
            if let DaemonClientError::Rpc { error } = &mut failure {
                error.operation.get_or_insert_with(|| "image_read".into());
            }
            failure
        });
        Self::normalize_target_result(result)
    }

    async fn view_transcript_for(
        &self,
        transcripts: &crate::exec_transcripts::ExecTranscripts,
        record: &crate::session_store::SessionRecord,
    ) -> anyhow::Result<crate::exec_transcripts::ViewTranscript> {
        if !transcripts.output_enabled() {
            return Ok(crate::exec_transcripts::ViewTranscript::Memory);
        }
        match &record.transcript_endpoint {
            TranscriptEndpoint::Daemon { daemon_id } => {
                let (_, local) = self
                    .routes
                    .resolve(daemon_id, None)
                    .await?
                    .context("transcript endpoint daemon is not configured")?;
                if local.info().supports_transcript_sink {
                    Ok(crate::exec_transcripts::ViewTranscript::Remote(
                        transcripts.remote_sink(
                            self.routes.identities.clone(),
                            daemon_id.clone(),
                            local.handle().request_timeout(),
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

    /// None means that the verified daemon has a new instance. Unavailable or
    /// unverified endpoints remain errors so a later request can recover them.
    async fn resolve_session_target(
        &self,
        record: &SessionRecord,
    ) -> anyhow::Result<Option<(Arc<str>, VerifiedTarget)>> {
        let (name, target) = self
            .routes
            .resolve(&record.daemon_id, record.dynamic_reverse)
            .await?
            .with_context(|| {
                format!(
                    "session `{}` is bound to daemon `{}`, which is not configured",
                    record.session_id, record.daemon_id
                )
            })?;
        if !record.daemon_instance().matches(target.info()) {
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
            .owned_work
            .group()
            .context("exec operation owner has ended")?;
        let mut group = owner.lock().unwrap();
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
                .start_exec_command_owned(target, request, startup_cancel)
                .await
        })
        .await
    }

    async fn start_exec_command_owned(
        &self,
        target_name: String,
        request: ExecStartRequest,
        startup_cancel: tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<StartedExecStream> {
        let target = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
            target = self.verified_target(&target_name) => target?,
        };
        let _activity = target.link().hold_activity()?;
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
            session_id: remote_exec_host::ids::new_public_session_id(),
            target: target_name.clone(),
            is_pty: request.tty,
            daemon_id: info.daemon_id.clone(),
            dynamic_reverse: target.handle().dynamic_reverse(),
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
        if self.sessions.snapshot(&record.session_id).is_some() {
            return Err(Error::new(RpcErrorCode::TranscriptExists, "").into());
        }
        let transcript = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
            transcript = tokio::time::timeout_at(target.deadline(), self.view_transcript_for(transcripts, &record)) => transcript.map_err(|_| Error::new(RpcErrorCode::RequestTimeout, "exec transcript endpoint setup timed out"))??,
        };
        let view = tokio::select! {
            biased;
            _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
            result = tokio::time::timeout_at(target.deadline(), transcripts.create_view(&record, self.sessions.clone(), transcript)) => result.map_err(|_| Error::new(RpcErrorCode::RequestTimeout, "exec transcript setup timed out"))??,
        };
        let unpublished_view = view.clone();
        let result = async {
            let admission = self.reserve_exec_mapping(&startup_cancel).await?;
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
            let record = tokio::select! {
                biased;
                _ = startup_cancel.cancelled() => anyhow::bail!("exec creation was cancelled"),
                result = self.sessions.insert_allocated(record, admission.slot, target.deadline()) => result?,
            };
            let accepting = tokio::select! {
                biased;
                _ = startup_cancel.cancelled() => Err(anyhow::anyhow!("exec creation was cancelled")),
                result = pending.accept() => result.map_err(DaemonClientError::into_anyhow),
            };
            let stream = match accepting {
                Ok(stream) => stream,
                Err(error) => {
                    // Takeover may have reached the daemon. Retain the mapping until cleanup.
                    self.abandon_exec_start(&record, view, transcripts).await;
                    return Err(error);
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
                routes: Some(self.routes.clone()),
                daemon_identity: record.daemon_instance(),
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
        }
        .await;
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
        transcripts: &crate::exec_transcripts::ExecTranscripts,
    ) {
        let cancel = tokio_util::sync::CancellationToken::new();
        cancel.cancel();
        let runtime = crate::exec_transcripts::ExecRuntimeStart {
            view,
            routes: Some(self.routes.clone()),
            daemon_identity: record.daemon_instance(),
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
        let state = self.owned_worker_state();
        let archives = transcripts.clone();
        transcripts
            .get_or_start(&public_session_id, async move {
                state.prepare_exec_resume(&archives, record).await
            })
            .await
            .map(Some)
    }

    async fn prepare_exec_resume(
        &self,
        transcripts: &crate::exec_transcripts::ExecTranscripts,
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
        let record = self
            .sessions
            .snapshot(&record.session_id)
            .ok_or_else(|| unavailable("execution session was removed before observer recovery"))?;
        let configured = match self
            .routes
            .classify(&record.daemon_id, record.dynamic_reverse)
        {
            DaemonEndpoint::Removed => false,
            DaemonEndpoint::AwaitingIdentity(_) if record.completion.is_none() => self
                .routes
                .resolve(&record.daemon_id, record.dynamic_reverse)
                .await
                .map_err(|error| {
                    unavailable(&format!("execution endpoint is unavailable: {error:#}"))
                })?
                .is_some(),
            _ => true,
        };
        let routes = configured.then(|| self.routes.clone());
        let transcript = self
            .view_transcript_for(transcripts, &record)
            .await
            .map_err(|error| {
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
                    routes.clone(),
                )
            })?;
        Ok(crate::exec_transcripts::ExecRuntimeStart {
            view,
            routes,
            daemon_identity: record.daemon_instance(),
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
    ) -> anyhow::Result<ExecControlResponse> {
        let Some((target_name, target)) = self.resolve_session_target(record).await? else {
            return Err(Error::new(RpcErrorCode::ExecSessionLost, "").into());
        };
        crate::request_context::set_current_target(target_name.as_ref());
        // The binding was resolved once by the caller. Only mutable authority
        // needs rechecking after endpoint recovery; the snapshot is not a lease.
        self.sessions.check_use(&record.session_id, true)?;
        let use_interrupt_rpc =
            !record.is_pty && pty_size.is_none() && is_non_pty_interrupt_command(&chars);
        let request = ExecWriteRequest {
            daemon_session_id: record.daemon_session_id.clone(),
            chars,
            pty_size,
        };
        let link = target.link();
        let response = if use_interrupt_rpc {
            link.exec_interrupt(
                &remote_exec_proto::wire_contract::ExecInterruptRequest {
                    daemon_session_id: record.daemon_session_id.clone(),
                },
                &request,
                target.request_timeout(),
            )
            .await
        } else {
            link.exec_write(&request, target.request_timeout()).await
        };
        let response = match response {
            Ok(response) => response,
            Err(err) if err.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
                return Err(unknown_process_error(&record.session_id).into());
            }
            Err(err) => return Err(err.into_anyhow()),
        };

        Ok(response)
    }

    async fn file_tool_target(&self, name: &str) -> anyhow::Result<VerifiedTarget> {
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
        Self::normalize_target_result(target.file_read(req, self.tools.file.max_read_bytes).await)
    }

    pub(crate) async fn file_write(
        &self,
        name: &str,
        req: FileWriteRequest,
    ) -> anyhow::Result<FileWriteResponse> {
        let target = self.file_tool_target(name).await?;
        Self::normalize_target_result(target.file_write(req).await)
    }

    pub(crate) async fn file_edit(
        &self,
        name: &str,
        req: FileEditRequest,
    ) -> anyhow::Result<FileEditResponse> {
        let target = self.file_tool_target(name).await?;
        Self::normalize_target_result(target.file_edit(req).await)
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

pub(crate) fn is_non_pty_interrupt_command(chars: &str) -> bool {
    chars == "\x03"
        || chars.eq_ignore_ascii_case("^C")
        || chars.eq_ignore_ascii_case("Ctrl+C")
        || chars.eq_ignore_ascii_case("Ctrl-C")
}

fn admin_target(name: &str, target: &TargetHandle) -> crate::admin::AdminTarget {
    let (connected, health, info, disconnected_for_seconds) = target.admin_connection_snapshot();
    let daemon = info.map(|info| crate::admin::AdminDaemon {
        daemon_id: info.daemon_id.clone(),
        daemon_instance_id: info.daemon_instance_id.clone(),
        daemon_version: info.identity.daemon_version.clone(),
        hostname: info.identity.hostname.clone(),
        platform: info.identity.platform.clone(),
        arch: info.identity.arch.clone(),
        capabilities: info.capabilities.clone(),
        supports_image_read: info.supports_image_read,
        supports_transcript_sink: info.supports_transcript_sink,
    });
    crate::admin::AdminTarget {
        name: name.to_owned(),
        kind: if target.dynamic_reverse().is_some() {
            crate::admin::AdminTargetKind::Dynamic
        } else {
            crate::admin::AdminTargetKind::Configured
        },
        transport: target.dynamic_reverse().map(|transport| match transport {
            crate::config::ReverseTransport::Tls => crate::admin::AdminTargetTransport::Tls,
            crate::config::ReverseTransport::Http => crate::admin::AdminTargetTransport::Plaintext,
        }),
        connected,
        health: match health {
            None => crate::admin::AdminTargetHealth::Unknown,
            Some(crate::target::CachedTargetHealthStatus::Healthy) => {
                crate::admin::AdminTargetHealth::Healthy
            }
            Some(crate::target::CachedTargetHealthStatus::MaybeUnhealthy) => {
                crate::admin::AdminTargetHealth::MaybeUnhealthy
            }
            Some(crate::target::CachedTargetHealthStatus::Unhealthy) => {
                crate::admin::AdminTargetHealth::Unhealthy
            }
        },
        daemon,
        disconnected_for_seconds,
    }
}

fn admin_session(record: &SessionRecord, target: &str) -> crate::admin::AdminSession {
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
        target: target.to_owned(),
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

pub(crate) fn unknown_process_error(session_id: &str) -> Error {
    Error::new(
        RpcErrorCode::UnknownSession,
        unknown_process_id_message(session_id),
    )
}

#[cfg(test)]
mod recovery_tests {
    use remote_exec_proto::wire_contract::*;

    use crate::config::BrokerConfig;
    use crate::exec_transcripts::ExecViewStatus;
    use crate::session_store::TranscriptEndpoint;

    #[test]
    fn only_exact_interrupt_commands_use_the_non_pty_control_rpc() {
        for input in ["\x03", "^C", "^c", "Ctrl+C", "ctrl+c", "Ctrl-C", "ctrl-c"] {
            assert!(super::is_non_pty_interrupt_command(input), "{input:?}");
        }
        for input in ["", " Ctrl+C", "Ctrl+C\n", "Ctrl+C!", "Ctrl C"] {
            assert!(!super::is_non_pty_interrupt_command(input), "{input:?}");
        }
    }

    #[tokio::test]
    async fn stdin_checks_saved_identity_and_current_session_authority() {
        use crate::{
            config::TargetConfig,
            daemon_client::DaemonClient,
            daemon_link::health_tests::peer_link,
            target::{TargetBackend, TargetHandle},
        };
        use remote_exec_proto::{error::Error, rpc::RpcErrorCode};

        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id":"a30fbd32-9e0a-48ab-a42a-90cdf032596e", "state_dir":dir.path().join("state"),
            "exec_output":{"dir":dir.path().join("transcripts")},
        })).unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let (link, _peer, mut inbound, _gate) = peer_link().await;
        let info = link.cached_info();
        let config: TargetConfig = toml::from_str(r#"base_url = "reverse""#).unwrap();
        let client = DaemonClient::new("test", &config, true, "broker", Default::default(), {
            let binding = state.routes.identities.target("test");
            binding.bind_local(link).unwrap();
            binding
        })
        .unwrap();
        state.routes.insert_for_test(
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
            if daemon == "removed-daemon" {
                let error = state
                    .write_exec_session(&record, "must not be sent".into(), None)
                    .await
                    .expect_err("stdin accepted a session with unavailable exec");
                assert!(error.to_string().contains("not configured"), "{error}");
            } else {
                assert!(record.intent.is_none());
                state
                    .sessions
                    .set_intent(&record.session_id, ExecCloseCause::Abandoned)
                    .await
                    .unwrap();
                let error = state
                    .write_exec_session(&record, "must not be sent".into(), None)
                    .await
                    .expect_err("stale snapshot ignored close intent");
                assert_eq!(
                    error.downcast_ref::<Error>().unwrap().code.as_str(),
                    RpcErrorCode::ExecSessionClosing.wire_value()
                );
                state.sessions.remove(&record.session_id).await.unwrap();
                let error = state
                    .write_exec_session(&record, "must not be sent".into(), None)
                    .await
                    .expect_err("stale snapshot ignored removal");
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
            .remote_sink(
                state.routes.identities.clone(),
                state
                    .routes
                    .get("local")
                    .unwrap()
                    .cached_daemon_info()
                    .unwrap()
                    .daemon_id
                    .clone(),
                state.routes.get("local").unwrap().request_timeout(),
                "idle-archive".into(),
                0,
            )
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
        for expected in [None, Some("00000000-0000-4000-8000-0000000000a2")] {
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
                    state.routes.classify("missing-daemon", None),
                    super::DaemonEndpoint::AwaitingIdentity(_)
                ) == expected.is_none()
            );
            state.shutdown_connections().await;
        }
    }

    #[tokio::test]
    async fn admin_sessions_use_the_current_target_without_rewriting_the_saved_name() {
        use crate::daemon_link::health_tests::peer_link;

        let dir = tempfile::tempdir().unwrap();
        let config: BrokerConfig = serde_json::from_value(serde_json::json!({
            "broker_id": "a30fbd32-9e0a-48ab-a42a-90cdf032596e",
            "state_dir": dir.path().join("state"),
        }))
        .unwrap();
        let state = crate::build_state(config.into_validated().unwrap())
            .await
            .unwrap();
        let (link, _peer, _streams, _gate) = peer_link().await;
        let instance = crate::daemon_client::DaemonInstance::from(link.info());
        let record = state
            .sessions
            .insert_new(
                "old-name".into(),
                instance.daemon_id,
                "private".into(),
                instance.instance_id,
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        assert_eq!(state.admin_sessions(Some("old-name")).len(), 1);
        let binding = state.routes.identities.target("new-name");
        binding.bind_local(link).unwrap();
        assert!(state.admin_sessions(Some("old-name")).is_empty());
        assert_eq!(
            state.admin_sessions(Some("new-name"))[0].session_id,
            record.session_id
        );
        assert_eq!(
            state.admin_session(&record.session_id).unwrap().target,
            "new-name"
        );
        assert_eq!(
            state.sessions.snapshot(&record.session_id).unwrap().target,
            "old-name"
        );
        state.shutdown_connections().await;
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
                    "expected_daemon_id": "00000000-0000-4000-8000-0000000000a3",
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
            let offered = view
                .prepare_fetch(
                    Some(100),
                    crate::exec_transcripts::ExecFetchHandoff::for_poll(),
                )
                .await
                .unwrap();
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
        let group_owner = state.owned_work.group().unwrap();
        {
            let mut group = group_owner.lock().unwrap();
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
                .group()
                .unwrap()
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
