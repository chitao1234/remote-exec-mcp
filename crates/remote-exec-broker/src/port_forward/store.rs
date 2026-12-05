use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, RwLock};
use std::time::{Duration, Instant};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{
    ForwardCleanupResult, ForwardPortEntry, ForwardPortPhase, ForwardPortSpec,
};
use remote_exec_proto::rpc::RpcErrorCode;
use tokio::sync::watch;
use tokio_util::sync::CancellationToken;

use super::side::SideOwner;
use super::{BrokerPortForwardLimits, FORWARD_CLOSE_TIMEOUT, SideHandle};

const FINISHED_RETENTION: Duration = Duration::from_secs(60);

#[derive(Clone)]
pub(super) struct RelayBinding {
    pub listen: Arc<crate::daemon_link::DaemonLink>,
    pub connect: Arc<crate::daemon_link::DaemonLink>,
}

#[derive(Clone)]
pub(super) enum FinishReason {
    RequestedClose,
    AbandonedOpening,
    Failed(DomainError),
}

impl FinishReason {
    fn error(&self) -> Option<&DomainError> {
        match self {
            Self::Failed(error) => Some(error),
            _ => None,
        }
    }
}

enum RuntimeState {
    Reserved,
    Opening,
    Active {
        binding: Option<RelayBinding>,
        error: Option<DomainError>,
    },
    Closing {
        reason: FinishReason,
        deadline: tokio::time::Instant,
    },
    Finished {
        reason: FinishReason,
        cleanup: Option<ForwardCleanupResult>,
        expires_at: Option<Instant>,
    },
}

struct RuntimeData {
    forward_id: ForwardId,
    listen_side: String,
    connect_side: String,
    spec: ForwardPortSpec,
    listen_owner: SideOwner,
    connect_owner: SideOwner,
    state: RuntimeState,
    cancel: CancellationToken,
    completion: watch::Sender<bool>,
    active_tcp_streams: u64,
    record: Arc<ForwardRecordPermit>,
}

impl RuntimeData {
    fn snapshot(&self) -> Option<ForwardPortEntry> {
        let (phase, error, cleanup) = match &self.state {
            RuntimeState::Reserved => return None,
            RuntimeState::Opening => (ForwardPortPhase::Opening, None, None),
            RuntimeState::Active { binding, error } => {
                let ready = binding
                    .as_ref()
                    .is_some_and(|pair| !pair.listen.is_closed() && !pair.connect.is_closed());
                (
                    if ready {
                        ForwardPortPhase::Ready
                    } else {
                        ForwardPortPhase::Reconnecting
                    },
                    error.clone(),
                    None,
                )
            }
            RuntimeState::Closing { reason, .. } => {
                (ForwardPortPhase::Closing, reason.error().cloned(), None)
            }
            RuntimeState::Finished {
                reason, cleanup, ..
            } => (
                if reason.error().is_some() || cleanup.is_some() {
                    ForwardPortPhase::Failed
                } else {
                    ForwardPortPhase::Closed
                },
                reason.error().cloned(),
                cleanup.clone(),
            ),
        };
        Some(ForwardPortEntry {
            forward_id: self.forward_id.clone(),
            listen_side: self.listen_side.clone(),
            listen_endpoint: self.spec.listen_endpoint.clone(),
            connect_side: self.connect_side.clone(),
            connect_endpoint: self.spec.connect_endpoint.clone(),
            protocol: self.spec.protocol,
            phase,
            error,
            cleanup,
            active_tcp_streams: self.active_tcp_streams,
        })
    }

    fn begin_close(&mut self, reason: FinishReason) {
        if matches!(
            self.state,
            RuntimeState::Opening | RuntimeState::Active { .. }
        ) {
            self.state = RuntimeState::Closing {
                reason,
                deadline: tokio::time::Instant::now() + FORWARD_CLOSE_TIMEOUT,
            };
            self.cancel.cancel();
        }
    }

    fn is_live(&self) -> bool {
        matches!(
            self.state,
            RuntimeState::Opening | RuntimeState::Active { .. } | RuntimeState::Closing { .. }
        )
    }

    fn occupies_open_slot(&self) -> bool {
        !matches!(self.state, RuntimeState::Finished { .. })
    }

    fn state_deadline(&self) -> Option<tokio::time::Instant> {
        match self.state {
            RuntimeState::Closing { deadline, .. } => Some(deadline),
            _ => None,
        }
    }
}

/// One registry, containing the resource owner's current runtime facts.
#[derive(Clone, Default)]
pub struct PortForwardStore {
    state: Arc<RwLock<HashMap<ForwardId, Arc<Mutex<RuntimeData>>>>>,
    records: Arc<AtomicUsize>,
}

/// A single admitted forward keeps this permit through history and actual
/// remote cleanup. Clones share one slot rather than charging each role.
pub(crate) struct ForwardRecordPermit(Arc<AtomicUsize>);

#[cfg(test)]
impl ForwardRecordPermit {
    pub(super) fn test_permit() -> Arc<Self> {
        Arc::new(Self(Arc::new(AtomicUsize::new(1))))
    }
}

impl Drop for ForwardRecordPermit {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::Relaxed);
    }
}

/// Owns a reservation before any remote side effect has started.
/// Once started, the actor owns cleanup and this guard no longer releases it.
pub struct OpenForwardReservation {
    forward_id: ForwardId,
    store: PortForwardStore,
    runtime: Arc<Mutex<RuntimeData>>,
}

impl OpenForwardReservation {
    pub fn forward_id(&self) -> &ForwardId {
        &self.forward_id
    }
    pub(super) fn record_permit(&self) -> Arc<ForwardRecordPermit> {
        runtime_lock(&self.runtime).record.clone()
    }
    pub(super) fn start(self) -> anyhow::Result<(ForwardId, CancellationToken)> {
        let state = self
            .store
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        let mut runtime = runtime_lock(&self.runtime);
        anyhow::ensure!(
            state
                .get(&self.forward_id)
                .is_some_and(|current| Arc::ptr_eq(current, &self.runtime))
                && matches!(runtime.state, RuntimeState::Reserved),
            "forward reservation was cancelled"
        );
        runtime.state = RuntimeState::Opening;
        Ok((self.forward_id.clone(), runtime.cancel.clone()))
    }
}

impl Drop for OpenForwardReservation {
    fn drop(&mut self) {
        let mut state = self
            .store
            .state
            .write()
            .unwrap_or_else(|poison| poison.into_inner());
        if state
            .get(&self.forward_id)
            .is_some_and(|current| Arc::ptr_eq(current, &self.runtime))
            && matches!(runtime_lock(&self.runtime).state, RuntimeState::Reserved)
        {
            state.remove(&self.forward_id);
        }
    }
}

/// Publication is the only event that starts terminal retention or transfers
/// the initial batch interest. Internal snapshots do neither.
pub struct ForwardResultHandoff {
    store: PortForwardStore,
    terminal_ids: Vec<ForwardId>,
    batch: Vec<ForwardId>,
}

impl ForwardResultHandoff {
    pub fn accept(mut self) {
        let now = Instant::now();
        let state = self
            .store
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        for id in &self.terminal_ids {
            if let Some(runtime) = state.get(id) {
                if let RuntimeState::Finished { expires_at, .. } = &mut runtime_lock(runtime).state
                {
                    expires_at.get_or_insert(now + FINISHED_RETENTION);
                }
            }
        }
        self.batch.clear();
    }

    pub(crate) fn with_batch(mut self, mut batch: OpenBatchInterest) -> Self {
        self.batch = std::mem::take(&mut batch.ids);
        self
    }
}

impl Drop for ForwardResultHandoff {
    fn drop(&mut self) {
        self.store.abandon(&self.batch);
    }
}

pub(crate) struct OpenBatchInterest {
    store: PortForwardStore,
    ids: Vec<ForwardId>,
}

impl OpenBatchInterest {
    pub(crate) fn new(store: PortForwardStore, ids: Vec<ForwardId>) -> Self {
        Self { store, ids }
    }
}

impl Drop for OpenBatchInterest {
    fn drop(&mut self) {
        self.store.abandon(&self.ids);
    }
}

impl PortForwardStore {
    fn prune(state: &mut HashMap<ForwardId, Arc<Mutex<RuntimeData>>>, now: Instant) {
        state.retain(|_, runtime| !matches!(runtime_lock(runtime).state, RuntimeState::Finished { expires_at: Some(deadline), .. } if deadline <= now));
    }

    pub async fn has_forward_involving(&self, target: &str) -> bool {
        self.state
            .read()
            .unwrap_or_else(|poison| poison.into_inner())
            .values()
            .any(|runtime| {
                let runtime = runtime_lock(runtime);
                runtime.is_live()
                    && (runtime.listen_side == target || runtime.connect_side == target)
            })
    }

    pub async fn reserve_open_batch(
        &self,
        listen_side: &SideHandle,
        connect_side: &SideHandle,
        specs: &[ForwardPortSpec],
        limits: BrokerPortForwardLimits,
    ) -> anyhow::Result<Vec<OpenForwardReservation>> {
        let mut state = self
            .state
            .write()
            .unwrap_or_else(|poison| poison.into_inner());
        Self::prune(&mut state, Instant::now());
        let live_pair = state
            .values()
            .filter(|runtime| {
                let runtime = runtime_lock(runtime);
                runtime.occupies_open_slot()
                    && runtime.listen_side == listen_side.name()
                    && runtime.connect_side == connect_side.name()
            })
            .count();
        if live_pair.saturating_add(specs.len()) > limits.max_forwards_per_side_pair {
            return Err(limit_error(
                "side_pair_forwards",
                "broker side-pair forward limit reached",
            ));
        }
        let open_total = state
            .values()
            .filter(|runtime| runtime_lock(runtime).occupies_open_slot())
            .count();
        if open_total.saturating_add(specs.len()) > limits.max_open_forwards_total {
            return Err(limit_error(
                "open_forwards",
                "broker open forward limit reached",
            ));
        }
        if self
            .records
            .load(Ordering::Relaxed)
            .saturating_add(specs.len())
            > limits.max_forward_records
        {
            return Err(limit_error(
                "forward_records",
                "broker forward record capacity reached; retained results or remote cleanup still occupy records",
            ));
        }
        let mut reservations = Vec::with_capacity(specs.len());
        for spec in specs {
            let forward_id = remote_exec_host::ids::new_forward_id();
            let cancel = CancellationToken::new();
            self.records.fetch_add(1, Ordering::Relaxed);
            let runtime = Arc::new(Mutex::new(RuntimeData {
                forward_id: forward_id.clone(),
                listen_side: listen_side.name().to_owned(),
                connect_side: connect_side.name().to_owned(),
                spec: spec.clone(),
                listen_owner: listen_side.owner(),
                connect_owner: connect_side.owner(),
                state: RuntimeState::Reserved,
                cancel: cancel.clone(),
                completion: watch::channel(false).0,
                active_tcp_streams: 0,
                record: Arc::new(ForwardRecordPermit(self.records.clone())),
            }));
            state.insert(forward_id.clone(), runtime.clone());
            reservations.push(OpenForwardReservation {
                forward_id,
                store: self.clone(),
                runtime,
            });
        }
        Ok(reservations)
    }

    pub(super) fn activate(
        &self,
        id: &ForwardId,
        listen_endpoint: String,
        binding: RelayBinding,
    ) -> bool {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        let Some(runtime) = state.get(id) else {
            return false;
        };
        let mut runtime = runtime_lock(runtime);
        if !matches!(
            runtime.state,
            RuntimeState::Opening | RuntimeState::Active { .. }
        ) {
            return false;
        }
        runtime.spec.listen_endpoint = listen_endpoint;
        runtime.state = RuntimeState::Active {
            binding: Some(binding),
            error: None,
        };
        true
    }

    pub(super) fn reconnecting(&self, id: &ForwardId, error: DomainError) {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        if let Some(runtime) = state.get(id) {
            let mut runtime = runtime_lock(runtime);
            if let RuntimeState::Active {
                binding,
                error: current,
            } = &mut runtime.state
            {
                *binding = None;
                *current = Some(error);
            }
        }
    }

    pub(super) fn begin_close(&self, id: &ForwardId, reason: FinishReason) {
        if let Some(runtime) = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner())
            .get(id)
        {
            runtime_lock(runtime).begin_close(reason);
        }
    }

    pub(super) fn close_deadline(&self, id: &ForwardId) -> tokio::time::Instant {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        state
            .get(id)
            .and_then(|runtime| runtime_lock(runtime).state_deadline())
            .unwrap_or_else(tokio::time::Instant::now)
    }

    pub(super) fn finished(&self, id: &ForwardId, cleanup: Option<ForwardCleanupResult>) {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        if let Some(runtime) = state.get(id) {
            let mut runtime = runtime_lock(runtime);
            let old = std::mem::replace(&mut runtime.state, RuntimeState::Opening);
            let (reason, cleanup) = match old {
                RuntimeState::Closing { reason, .. } => (reason, cleanup),
                RuntimeState::Finished {
                    reason,
                    cleanup,
                    expires_at,
                } => {
                    runtime.state = RuntimeState::Finished {
                        reason,
                        cleanup,
                        expires_at,
                    };
                    return;
                }
                _ => (
                    FinishReason::Failed(DomainError::new(
                        RpcErrorCode::Internal,
                        "forward owner ended without a close reason",
                    )),
                    cleanup,
                ),
            };
            runtime.active_tcp_streams = 0;
            runtime.state = RuntimeState::Finished {
                reason,
                cleanup,
                expires_at: None,
            };
            runtime.completion.send_replace(true);
        }
    }

    fn abandon(&self, ids: &[ForwardId]) {
        let mut state = self
            .state
            .write()
            .unwrap_or_else(|poison| poison.into_inner());
        for id in ids {
            if let Some(runtime) = state.get(id) {
                let mut runtime = runtime_lock(runtime);
                if matches!(runtime.state, RuntimeState::Reserved) {
                    drop(runtime);
                    state.remove(id);
                } else {
                    runtime.begin_close(FinishReason::AbandonedOpening);
                }
            }
        }
    }

    pub(crate) fn handoff(&self, entries: &[ForwardPortEntry]) -> ForwardResultHandoff {
        ForwardResultHandoff {
            store: self.clone(),
            terminal_ids: entries
                .iter()
                .filter(|entry| {
                    matches!(
                        entry.phase,
                        ForwardPortPhase::Closed | ForwardPortPhase::Failed
                    )
                })
                .map(|entry| entry.forward_id.clone())
                .collect(),
            batch: Vec::new(),
        }
    }

    pub(crate) fn opened_batch(&self, ids: &[ForwardId]) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        ids.iter()
            .map(|id| {
                let runtime = state
                    .get(id)
                    .ok_or_else(|| anyhow::anyhow!("forward `{id}` disappeared during setup"))?;
                let runtime = runtime_lock(runtime);
                match &runtime.state {
                    RuntimeState::Active { .. } => Ok(runtime.snapshot().unwrap()),
                    RuntimeState::Closing { reason, .. }
                    | RuntimeState::Finished { reason, .. } => Err(reason
                        .error()
                        .cloned()
                        .unwrap_or_else(|| {
                            DomainError::new(
                                RpcErrorCode::Internal,
                                "forward creation was cancelled",
                            )
                        })
                        .into()),
                    RuntimeState::Reserved | RuntimeState::Opening => {
                        anyhow::bail!("forward `{id}` has not completed setup")
                    }
                }
            })
            .collect()
    }

    pub async fn list(&self, filter: &PortForwardFilter) -> Vec<ForwardPortEntry> {
        let mut state = self
            .state
            .write()
            .unwrap_or_else(|poison| poison.into_inner());
        Self::prune(&mut state, Instant::now());
        let mut entries = state
            .values()
            .filter_map(|runtime| {
                let runtime = runtime_lock(runtime);
                filter
                    .matches(&runtime)
                    .then(|| runtime.snapshot())
                    .flatten()
            })
            .collect::<Vec<_>>();
        entries.sort_by(|a, b| a.forward_id.cmp(&b.forward_id));
        entries
    }

    pub async fn close(&self, ids: &[ForwardId]) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let completions = {
            let mut state = self
                .state
                .write()
                .unwrap_or_else(|poison| poison.into_inner());
            Self::prune(&mut state, Instant::now());
            for id in ids {
                anyhow::ensure!(
                    state.get(id).is_some_and(|runtime| !matches!(
                        runtime_lock(runtime).state,
                        RuntimeState::Reserved
                    )),
                    "unknown forward_id `{id}`"
                );
            }
            let mut seen = HashSet::new();
            ids.iter()
                .filter(|id| seen.insert((*id).clone()))
                .map(|id| {
                    let runtime = state.get(id).unwrap().clone();
                    let mut data = runtime_lock(&runtime);
                    data.begin_close(FinishReason::RequestedClose);
                    let completion = data.completion.subscribe();
                    drop(data);
                    (runtime, completion)
                })
                .collect::<Vec<_>>()
        };
        self.wait_closed(completions).await
    }

    async fn wait_closed(
        &self,
        mut completions: Vec<(Arc<Mutex<RuntimeData>>, watch::Receiver<bool>)>,
    ) -> anyhow::Result<Vec<ForwardPortEntry>> {
        // Repeated close calls observe the owners' original deadlines. A batch
        // waits for its last owner without granting any owner a fresh budget.
        let deadline = completions
            .iter()
            .filter_map(|(runtime, _)| runtime_lock(runtime).state_deadline())
            .max()
            .unwrap_or_else(tokio::time::Instant::now);
        for (_, completion) in &mut completions {
            tokio::time::timeout_at(deadline, async {
                while !*completion.borrow_and_update() {
                    completion
                        .changed()
                        .await
                        .map_err(|_| anyhow::anyhow!("forward owner ended without a result"))?;
                }
                anyhow::Ok(())
            })
            .await
            .map_err(|_| {
                DomainError::new(
                    RpcErrorCode::RequestTimeout,
                    "forward cleanup is still pending",
                )
            })??;
        }
        Ok(completions
            .iter()
            .filter_map(|(runtime, _)| runtime_lock(runtime).snapshot())
            .collect())
    }

    pub(crate) async fn wait_started_batch(&self, ids: &[ForwardId]) {
        let completions = {
            let state = self
                .state
                .read()
                .unwrap_or_else(|poison| poison.into_inner());
            ids.iter()
                .filter_map(|id| {
                    let runtime = state.get(id)?;
                    let data = runtime_lock(runtime);
                    if matches!(data.state, RuntimeState::Reserved) {
                        return None;
                    }
                    Some((runtime.clone(), data.completion.subscribe()))
                })
                .collect()
        };
        let _ = self.wait_closed(completions).await;
    }

    pub async fn close_target_instance(
        &self,
        target: &str,
        instance: &str,
        reason: &str,
    ) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let ids = {
            let state = self
                .state
                .read()
                .unwrap_or_else(|poison| poison.into_inner());
            let ids = state
                .iter()
                .filter(|(_, runtime)| {
                    let runtime = runtime_lock(runtime);
                    runtime.is_live()
                        && (runtime.listen_owner.matches(target, instance)
                            || runtime.connect_owner.matches(target, instance))
                })
                .map(|(id, _)| id.clone())
                .collect::<Vec<_>>();
            for id in &ids {
                runtime_lock(state.get(id).unwrap()).begin_close(FinishReason::Failed(
                    DomainError::new(RpcErrorCode::DaemonUnavailable, reason)
                        .with_target(target)
                        .with_instance_id(instance),
                ));
            }
            ids
        };
        self.close(&ids).await
    }

    pub(super) fn release_active_tcp_stream(&self, id: &str) {
        if let Some(runtime) = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner())
            .get(id)
        {
            let mut runtime = runtime_lock(runtime);
            runtime.active_tcp_streams = runtime.active_tcp_streams.saturating_sub(1);
        }
    }

    pub(super) async fn try_reserve_active_tcp_stream(&self, id: &str, max: u64) -> bool {
        let state = self
            .state
            .read()
            .unwrap_or_else(|poison| poison.into_inner());
        let Some(runtime) = state.get(id) else {
            return false;
        };
        let mut runtime = runtime_lock(runtime);
        if matches!(runtime.state, RuntimeState::Active { .. }) && runtime.active_tcp_streams < max
        {
            runtime.active_tcp_streams += 1;
            true
        } else {
            false
        }
    }
}

fn runtime_lock(runtime: &Mutex<RuntimeData>) -> MutexGuard<'_, RuntimeData> {
    runtime.lock().unwrap_or_else(|poison| poison.into_inner())
}

fn limit_error(resource: &str, message: &str) -> anyhow::Error {
    DomainError::new(RpcErrorCode::ForwardLimitExceeded, message)
        .with_quota("broker", resource, None)
        .into()
}

pub struct PortForwardFilter {
    pub listen_side: Option<String>,
    pub connect_side: Option<String>,
    pub forward_ids: Vec<ForwardId>,
}

impl PortForwardFilter {
    fn matches(&self, runtime: &RuntimeData) -> bool {
        self.listen_side
            .as_ref()
            .is_none_or(|side| *side == runtime.listen_side)
            && self
                .connect_side
                .as_ref()
                .is_none_or(|side| *side == runtime.connect_side)
            && (self.forward_ids.is_empty() || self.forward_ids.contains(&runtime.forward_id))
    }
}

pub async fn close_all(store: &PortForwardStore) {
    let candidates = {
        let mut state = store
            .state
            .write()
            .unwrap_or_else(|poison| poison.into_inner());
        PortForwardStore::prune(&mut state, Instant::now());
        state.retain(|_, runtime| !matches!(runtime_lock(runtime).state, RuntimeState::Reserved));
        state
            .values()
            .filter_map(|runtime| {
                let mut data = runtime_lock(runtime);
                if !data.is_live() {
                    return None;
                }
                data.begin_close(FinishReason::RequestedClose);
                Some((runtime.clone(), data.completion.subscribe()))
            })
            .collect()
    };
    if let Err(error) = store.wait_closed(candidates).await {
        tracing::warn!(%error, "port forward shutdown is still pending");
    }
}

#[cfg(test)]
#[path = "store_tests.rs"]
mod tests;
