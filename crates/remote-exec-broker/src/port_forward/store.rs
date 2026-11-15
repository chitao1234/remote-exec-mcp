use std::collections::HashMap;
use std::collections::HashSet;
use std::fmt;
use std::future::Future;
use std::sync::{Arc, RwLock, RwLockReadGuard, RwLockWriteGuard};

use futures_util::{StreamExt, stream};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{
    ForwardPortEntry, ForwardPortPhase, ForwardPortSideHealth, ForwardPortSideRole,
    ForwardPortSideState, ForwardPortStatus, Timestamp,
};
use remote_exec_proto::rpc::RpcErrorCode;
use tokio::sync::{Notify, watch};
use tokio::task::JoinHandle;
use tokio_util::sync::CancellationToken;

use super::BrokerPortForwardLimits;
use super::FORWARD_TASK_STOP_TIMEOUT;
use super::side::SideOwner;

const RECONNECT_LIMIT_EXCEEDED: &str =
    "port_forward_limit_exceeded: broker reconnecting forward limit reached";
const OPEN_LIMIT_EXCEEDED: &str = "port_forward_limit_exceeded: broker open forward limit reached";
const SIDE_PAIR_LIMIT_EXCEEDED: &str =
    "port_forward_limit_exceeded: broker side-pair forward limit reached";

fn broker_forward_limit_error(resource: &str, message: &str) -> anyhow::Error {
    anyhow::Error::new(
        DomainError::new(RpcErrorCode::ForwardLimitExceeded, message.to_string())
            .with_details(serde_json::json!({ "limit": "broker", "resource": resource })),
    )
}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
struct ForwardSidePair {
    listen_side: String,
    connect_side: String,
}

impl ForwardSidePair {
    fn new(listen_side: &str, connect_side: &str) -> Self {
        Self {
            listen_side: listen_side.to_string(),
            connect_side: connect_side.to_string(),
        }
    }

    fn matches_entry(&self, entry: &ForwardPortEntry) -> bool {
        entry.listen_side == self.listen_side && entry.connect_side == self.connect_side
    }
}

pub struct OpenForwardReservation {
    forward_id: ForwardId,
    side_pair: ForwardSidePair,
    state: Arc<StoreStateLock>,
    pending: bool,
}

impl OpenForwardReservation {
    fn new(
        forward_id: ForwardId,
        listen_side: &str,
        connect_side: &str,
        state: Arc<StoreStateLock>,
    ) -> Self {
        Self {
            forward_id,
            side_pair: ForwardSidePair::new(listen_side, connect_side),
            state,
            pending: true,
        }
    }

    pub fn forward_id(&self) -> &ForwardId {
        &self.forward_id
    }

    fn side_pair_matches_entry(&self, entry: &ForwardPortEntry) -> bool {
        self.side_pair.matches_entry(entry)
    }

    fn disarm(&mut self) {
        self.pending = false;
    }

    fn release_inner(&mut self) {
        if !self.pending {
            return;
        }
        if let Ok(mut state) = self.state.write() {
            state.accounting.pending_opens.remove(&self.forward_id);
        }
        self.pending = false;
    }
}

impl Drop for OpenForwardReservation {
    fn drop(&mut self) {
        self.release_inner();
    }
}

impl fmt::Debug for OpenForwardReservation {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("OpenForwardReservation")
            .field("forward_id", self.forward_id())
            .field("side_pair", &self.side_pair)
            .field("pending", &self.pending)
            .finish_non_exhaustive()
    }
}

type StoreStateLock = RwLock<PortForwardStoreState>;
fn read_store_state(state: &StoreStateLock) -> RwLockReadGuard<'_, PortForwardStoreState> {
    state.read().expect("port forward store lock poisoned")
}

fn write_store_state(state: &StoreStateLock) -> RwLockWriteGuard<'_, PortForwardStoreState> {
    state.write().expect("port forward store lock poisoned")
}

#[derive(Clone, Default)]
pub struct PortForwardStore {
    state: Arc<StoreStateLock>,
}

impl PortForwardStore {
    pub async fn has_forward_involving(&self, target: &str) -> bool {
        let state = read_store_state(&self.state);
        state
            .public_entries
            .values()
            .any(|entry| entry.listen_side == target || entry.connect_side == target)
    }

    pub async fn reserve_open_batch(
        &self,
        listen_side: &str,
        connect_side: &str,
        requested_forwards: usize,
        limits: BrokerPortForwardLimits,
    ) -> anyhow::Result<Vec<OpenForwardReservation>> {
        let mut state = write_store_state(&self.state);
        let side_pair = ForwardSidePair::new(listen_side, connect_side);
        if state.open_count() + requested_forwards > limits.max_open_forwards_total {
            return Err(broker_forward_limit_error(
                "open_forwards",
                OPEN_LIMIT_EXCEEDED,
            ));
        }
        if state.side_pair_count(&side_pair) + requested_forwards
            > limits.max_forwards_per_side_pair
        {
            return Err(broker_forward_limit_error(
                "side_pair_forwards",
                SIDE_PAIR_LIMIT_EXCEEDED,
            ));
        }

        let mut reservations = Vec::with_capacity(requested_forwards);
        for _ in 0..requested_forwards {
            let forward_id = state.unused_forward_id();
            let reservation = OpenForwardReservation::new(
                forward_id,
                listen_side,
                connect_side,
                self.state.clone(),
            );
            state.accounting.pending_opens.insert(
                reservation.forward_id().clone(),
                reservation.side_pair.clone(),
            );
            reservations.push(reservation);
        }
        Ok(reservations)
    }

    pub(super) fn stage_open(
        &self,
        mut reservation: OpenForwardReservation,
        mut record: PortForwardRecord,
    ) -> anyhow::Result<PortForwardRecord> {
        let validation_error = if record.entry().forward_id != *reservation.forward_id() {
            Some(anyhow::anyhow!(
                "port forward open reservation does not match opened forward"
            ))
        } else if !reservation.side_pair_matches_entry(record.entry()) {
            Some(anyhow::anyhow!(
                "port forward open reservation side pair does not match opened forward"
            ))
        } else {
            None
        };
        let mut state = self.state_write();
        if let Some(error) = validation_error {
            drop(state);
            return Err(error);
        }
        if state
            .accounting
            .pending_opens
            .remove(reservation.forward_id())
            .is_none()
        {
            drop(state);
            return Err(anyhow::anyhow!(
                "port forward open reservation `{}` is not pending",
                reservation.forward_id()
            ));
        }
        reservation.disarm();
        record.entry.phase = ForwardPortPhase::Opening;
        record.entry.listen_state.health = ForwardPortSideHealth::Starting;
        record.entry.connect_state.health = ForwardPortSideHealth::Starting;
        record.lifecycle.completion.send_replace(None);
        state.insert_forward(record.entry.clone(), record.lifecycle.clone());
        Ok(record)
    }

    #[cfg(test)]
    pub async fn commit_open(
        &self,
        reservation: OpenForwardReservation,
        record: PortForwardRecord,
    ) -> anyhow::Result<()> {
        let entry = record.entry.clone();
        let record = self.stage_open(reservation, record)?;
        record.lifecycle.completion.send_replace(Some(Ok(())));
        self.prepared(record.entry.forward_id.as_str(), entry.listen_endpoint);
        self.commit_open_batch(&[record.entry.forward_id.clone()])
    }

    pub(super) fn prepared(
        &self,
        forward_id: &str,
        listen_endpoint: String,
    ) -> Option<ForwardPortEntry> {
        let mut state = self.state_write();
        let entry = state.public_entries.get_mut(forward_id)?;
        if entry.phase != ForwardPortPhase::Opening {
            return None;
        }
        entry.listen_endpoint = listen_endpoint;
        entry.listen_state.health = ForwardPortSideHealth::Ready;
        entry.connect_state.health = ForwardPortSideHealth::Ready;
        let mut prepared = entry.clone();
        prepared.phase = ForwardPortPhase::Ready;
        Some(prepared)
    }

    pub(crate) fn commit_open_batch(&self, forward_ids: &[ForwardId]) -> anyhow::Result<()> {
        let mut state = self.state_write();
        for id in forward_ids {
            let entry = state
                .public_entries
                .get(id.as_str())
                .ok_or_else(|| anyhow::anyhow!("forward `{id}` ended before commit"))?;
            let lifecycle = state
                .lifecycle_entries
                .get(id.as_str())
                .ok_or_else(|| anyhow::anyhow!("missing lifecycle for forward_id `{id}`"))?;
            anyhow::ensure!(
                entry.phase == ForwardPortPhase::Opening
                    && entry.listen_state.health == ForwardPortSideHealth::Ready
                    && entry.connect_state.health == ForwardPortSideHealth::Ready
                    && !lifecycle.cancel.is_cancelled(),
                "forward `{id}` is not ready to commit"
            );
        }
        for id in forward_ids {
            state.public_entries.get_mut(id.as_str()).unwrap().phase = ForwardPortPhase::Ready;
            state
                .lifecycle_entries
                .get(id.as_str())
                .unwrap()
                .committed
                .notify_waiters();
        }
        Ok(())
    }

    pub(super) async fn wait_committed(
        &self,
        forward_id: &str,
        cancel: &CancellationToken,
    ) -> bool {
        loop {
            let lifecycle = self.state_read().lifecycle_entries.get(forward_id).cloned();
            let Some(lifecycle) = lifecycle else {
                return false;
            };
            let notified = lifecycle.committed.notified();
            tokio::pin!(notified);
            notified.as_mut().enable();
            let phase = self
                .state_read()
                .public_entries
                .get(forward_id)
                .map(|entry| entry.phase);
            match phase {
                Some(ForwardPortPhase::Opening) => {}
                Some(ForwardPortPhase::Closing) | None => return false,
                _ => return !cancel.is_cancelled(),
            }
            tokio::select! { _ = cancel.cancelled() => return false, _ = notified => {} }
        }
    }

    pub(super) fn abandon_open(&self, forward_id: &str) {
        let mut state = self.state_write();
        if state
            .public_entries
            .get(forward_id)
            .is_some_and(|entry| entry.phase == ForwardPortPhase::Opening)
        {
            let lifecycle = state.lifecycle_entries.get(forward_id).cloned();
            if let Some(lifecycle) = lifecycle {
                with_closing_entry(&mut state, forward_id);
                lifecycle.cancel.cancel();
            }
        }
    }

    fn owner_finished(
        &self,
        forward_id: &ForwardId,
        lifecycle: &Arc<PortForwardLifecycle>,
        result: Result<(), String>,
    ) {
        let mut state = self.state_write();
        if state
            .lifecycle_entries
            .get(forward_id)
            .is_some_and(|current| Arc::ptr_eq(current, lifecycle))
        {
            if result.is_ok() {
                if let Some(entry) = state.public_entries.remove(forward_id) {
                    if is_reconnecting_entry(&entry) {
                        state.accounting.reconnecting_count =
                            state.accounting.reconnecting_count.saturating_sub(1);
                    }
                }
                state.lifecycle_entries.remove(forward_id);
            } else if let Err(error) = &result {
                if let Some(entry) = state.public_entries.get_mut(forward_id) {
                    entry.last_error = Some(error.clone());
                    entry.phase = ForwardPortPhase::Closing;
                }
            }
        }
        lifecycle.completion.send_replace(Some(result));
    }

    #[cfg(test)]
    pub async fn insert(&self, record: PortForwardRecord) {
        let mut state = write_store_state(&self.state);
        state.insert_record(record);
    }

    #[cfg(test)]
    async fn counts_for_test(&self) -> (usize, usize, usize, usize) {
        let state = self.state_read();
        (
            state.public_entries.len(),
            state.lifecycle_entries.len(),
            state.accounting.pending_opens.len(),
            state.accounting.reconnecting_count,
        )
    }

    #[cfg(test)]
    async fn remove_lifecycle_for_test(&self, forward_id: &str) {
        let mut state = self.state_write();
        state.lifecycle_entries.remove(forward_id);
    }

    #[cfg(test)]
    pub async fn exists(&self, forward_id: &str) -> bool {
        read_store_state(&self.state)
            .public_entries
            .contains_key(forward_id)
    }

    pub async fn list(&self, filter: &PortForwardFilter) -> Vec<ForwardPortEntry> {
        let mut entries = self
            .state_read()
            .public_entries
            .values()
            .filter(|entry| entry.phase != ForwardPortPhase::Opening && filter.matches(entry))
            .cloned()
            .collect::<Vec<_>>();
        entries.sort_by(|left, right| left.forward_id.cmp(&right.forward_id));
        entries
    }

    pub async fn close(&self, forward_ids: &[ForwardId]) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let candidates = self.begin_close(forward_ids)?;
        self.wait_closed(candidates).await
    }

    pub async fn close_target_instance(
        &self,
        target: &str,
        daemon_instance_id: &str,
        reason: &str,
    ) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let candidates = {
            let mut state = self.state_write();
            let ids = state
                .lifecycle_entries
                .iter()
                .filter(|(_, lifecycle)| {
                    lifecycle.owned_by_target_instance(target, daemon_instance_id)
                })
                .map(|(id, _)| id.clone())
                .collect::<Vec<_>>();
            begin_close_locked(&mut state, &ids)?
        };
        let closed = self.wait_closed(candidates).await?;
        for entry in &closed {
            tracing::info!(forward_id = %entry.forward_id, target, daemon_instance_id, reason,
                "closed port forward after target daemon instance invalidation");
        }
        Ok(closed)
    }

    fn begin_close(
        &self,
        forward_ids: &[ForwardId],
    ) -> anyhow::Result<Vec<PortForwardCloseCandidate>> {
        begin_close_locked(&mut self.state_write(), forward_ids)
    }

    async fn wait_closed(
        &self,
        candidates: Vec<PortForwardCloseCandidate>,
    ) -> anyhow::Result<Vec<ForwardPortEntry>> {
        let deadline = tokio::time::Instant::now() + FORWARD_TASK_STOP_TIMEOUT;
        let mut pending = stream::iter(candidates.into_iter().enumerate().map(
            |(index, candidate)| async move {
                let result =
                    tokio::time::timeout_at(deadline, wait_lifecycle(&candidate.lifecycle)).await;
                let result = match result {
                    Ok(result) => result,
                    Err(_) => Err(DomainError::new(
                        RpcErrorCode::RequestTimeout,
                        format!(
                            "forward cleanup is still pending after {FORWARD_TASK_STOP_TIMEOUT:?}"
                        ),
                    )
                    .into()),
                };
                (index, candidate, result)
            },
        ))
        .buffer_unordered(16);
        let mut closed = Vec::new();
        let mut first_error = None;
        while let Some((index, candidate, result)) = pending.next().await {
            match result {
                Ok(()) => closed.push((index, closed_entry(candidate.entry))),
                Err(error) => {
                    let message =
                        format!("closing port forward `{}`: {error:#}", candidate.forward_id);
                    self.mutate_entry(candidate.forward_id.as_str(), |entry| {
                        entry.last_error = Some(message.clone())
                    });
                    if first_error.is_none() {
                        first_error =
                            Some(error.context(format!(
                                "closing port forward `{}`",
                                candidate.forward_id
                            )));
                    }
                }
            }
        }
        if let Some(error) = first_error {
            return Err(error);
        }
        closed.sort_by_key(|(index, _)| *index);
        Ok(closed.into_iter().map(|(_, entry)| entry).collect())
    }

    pub async fn mark_failed(&self, forward_id: &str, error: String) {
        self.mutate_entry(forward_id, |entry| {
            if entry.phase == ForwardPortPhase::Closing {
                entry.last_error = Some(error);
                return;
            }
            mark_entry_failed(entry, error);
        });
    }

    pub(super) async fn record_dropped_tcp_streams(&self, forward_id: &str, count: u64) {
        if count == 0 {
            return;
        }
        self.mutate_entry(forward_id, |entry| {
            entry.dropped_tcp_streams = entry.dropped_tcp_streams.saturating_add(count);
        });
    }

    pub(super) fn release_active_tcp_stream(&self, forward_id: &str) {
        self.mutate_entry(forward_id, |entry| {
            release_active_tcp_streams(entry, 1);
        });
    }

    pub(super) async fn try_reserve_active_tcp_stream(
        &self,
        forward_id: &str,
        max_active_tcp_streams: u64,
    ) -> bool {
        let mut reserved = false;
        self.mutate_entry(forward_id, |entry| {
            if entry.phase != ForwardPortPhase::Closing
                && entry.active_tcp_streams < max_active_tcp_streams
            {
                entry.active_tcp_streams += 1;
                reserved = true;
            }
        });
        reserved
    }

    pub async fn mark_reconnecting(
        &self,
        forward_id: &str,
        role: ForwardPortSideRole,
        error: String,
        max_reconnecting_forwards: usize,
    ) -> anyhow::Result<()> {
        let mut state = self.state_write();
        ensure_reconnect_capacity(&mut state, forward_id, max_reconnecting_forwards)?;
        with_phase_adjustment(&mut state, forward_id, |entry| {
            prepare_reconnect_entry(entry);
            mark_side_reconnecting(side_state_mut(entry, role), error);
            entry.phase = derive_phase(entry);
        });
        Ok(())
    }

    pub async fn mark_ready(&self, forward_id: &str, role: ForwardPortSideRole) {
        self.mutate_entry(forward_id, |entry| {
            if entry.status != ForwardPortStatus::Open || entry.phase == ForwardPortPhase::Closing {
                return;
            }
            let side = match role {
                ForwardPortSideRole::Listen => &mut entry.listen_state,
                ForwardPortSideRole::Connect => &mut entry.connect_state,
            };
            side.health = ForwardPortSideHealth::Ready;
            side.last_error = None;
            entry.phase = derive_phase(entry);
        });
    }

    fn state_read(&self) -> RwLockReadGuard<'_, PortForwardStoreState> {
        read_store_state(&self.state)
    }

    fn state_write(&self) -> RwLockWriteGuard<'_, PortForwardStoreState> {
        write_store_state(&self.state)
    }

    fn mutate_entry(&self, forward_id: &str, mutate: impl FnOnce(&mut ForwardPortEntry)) {
        let mut state = self.state_write();
        if let Some(entry) = state.public_entries.get_mut(forward_id) {
            let before = is_reconnecting_entry(entry);
            mutate(entry);
            let after = is_reconnecting_entry(entry);
            adjust_reconnecting_count(&mut state.accounting.reconnecting_count, before, after);
        }
    }
}

#[derive(Default)]
struct PortForwardStoreState {
    public_entries: HashMap<ForwardId, ForwardPortEntry>,
    lifecycle_entries: HashMap<ForwardId, Arc<PortForwardLifecycle>>,
    accounting: ForwardLimitAccounting,
}

#[derive(Default)]
struct ForwardLimitAccounting {
    pending_opens: HashMap<ForwardId, ForwardSidePair>,
    reconnecting_count: usize,
}

impl PortForwardStoreState {
    fn unused_forward_id(&self) -> ForwardId {
        loop {
            let forward_id = remote_exec_host::ids::new_forward_id();
            if !self.public_entries.contains_key(forward_id.as_str())
                && !self
                    .accounting
                    .pending_opens
                    .contains_key(forward_id.as_str())
            {
                return forward_id;
            }
        }
    }

    fn open_count(&self) -> usize {
        self.public_entries.len() + self.accounting.pending_opens.len()
    }

    fn side_pair_count(&self, side_pair: &ForwardSidePair) -> usize {
        self.public_entries
            .values()
            .filter(|entry| side_pair.matches_entry(entry))
            .count()
            + self
                .accounting
                .pending_opens
                .values()
                .filter(|pending| *pending == side_pair)
                .count()
    }

    #[cfg(test)]
    fn insert_record(&mut self, record: PortForwardRecord) {
        let (entry, lifecycle) = record.into_parts();
        self.insert_forward(entry, lifecycle);
    }

    fn insert_forward(&mut self, entry: ForwardPortEntry, lifecycle: Arc<PortForwardLifecycle>) {
        let forward_id = entry.forward_id.clone();
        let is_reconnecting = is_reconnecting_entry(&entry);
        if let Some(old) = self.public_entries.insert(forward_id.clone(), entry) {
            if is_reconnecting_entry(&old) {
                self.accounting.reconnecting_count =
                    self.accounting.reconnecting_count.saturating_sub(1);
            }
        }
        self.lifecycle_entries.insert(forward_id, lifecycle);
        if is_reconnecting {
            self.accounting.reconnecting_count += 1;
        }
    }
}

fn ensure_reconnect_capacity(
    state: &mut PortForwardStoreState,
    forward_id: &str,
    max_reconnecting_forwards: usize,
) -> anyhow::Result<()> {
    let Some(entry) = state.public_entries.get(forward_id) else {
        return Ok(());
    };
    if entry.status != ForwardPortStatus::Open || entry.phase == ForwardPortPhase::Closing {
        return Ok(());
    }

    let already_reconnecting = is_reconnecting_entry(entry);
    if !already_reconnecting && state.accounting.reconnecting_count >= max_reconnecting_forwards {
        // Do not mutate the entry. The supervisor may still reconcile an
        // existing forward; marking it failed would misreport a working relay.
        return Err(anyhow::anyhow!(RECONNECT_LIMIT_EXCEEDED));
    }
    Ok(())
}

fn prepare_reconnect_entry(entry: &mut ForwardPortEntry) {
    entry.reconnect_attempts += 1;
    entry.last_reconnect_at = Some(Timestamp::now());
}

fn side_state_mut(
    entry: &mut ForwardPortEntry,
    role: ForwardPortSideRole,
) -> &mut ForwardPortSideState {
    match role {
        ForwardPortSideRole::Listen => &mut entry.listen_state,
        ForwardPortSideRole::Connect => &mut entry.connect_state,
    }
}

fn mark_side_reconnecting(side: &mut ForwardPortSideState, error: String) {
    side.health = ForwardPortSideHealth::Reconnecting;
    side.last_error = Some(error);
}

fn release_active_tcp_streams(entry: &mut ForwardPortEntry, count: u64) {
    entry.active_tcp_streams = entry.active_tcp_streams.saturating_sub(count);
}

fn is_reconnecting_entry(entry: &ForwardPortEntry) -> bool {
    entry.status == ForwardPortStatus::Open
        && !matches!(
            entry.phase,
            ForwardPortPhase::Opening | ForwardPortPhase::Closing
        )
        && derive_phase(entry) == ForwardPortPhase::Reconnecting
}

fn adjust_reconnecting_count(count: &mut usize, before: bool, after: bool) {
    match (before, after) {
        (false, true) => *count += 1,
        (true, false) => *count = count.saturating_sub(1),
        _ => {}
    }
}

fn with_phase_adjustment(
    state: &mut PortForwardStoreState,
    forward_id: &str,
    mutate: impl FnOnce(&mut ForwardPortEntry),
) {
    if let Some(entry) = state.public_entries.get_mut(forward_id) {
        if entry.status != ForwardPortStatus::Open || entry.phase == ForwardPortPhase::Closing {
            return;
        }
        let before = is_reconnecting_entry(entry);
        mutate(entry);
        let after = is_reconnecting_entry(entry);
        adjust_reconnecting_count(&mut state.accounting.reconnecting_count, before, after);
    }
}

pub struct PortForwardFilter {
    pub listen_side: Option<String>,
    pub connect_side: Option<String>,
    pub forward_ids: Vec<ForwardId>,
}

impl PortForwardFilter {
    fn matches(&self, entry: &ForwardPortEntry) -> bool {
        if let Some(listen_side) = &self.listen_side {
            if &entry.listen_side != listen_side {
                return false;
            }
        }
        if let Some(connect_side) = &self.connect_side {
            if &entry.connect_side != connect_side {
                return false;
            }
        }
        self.forward_ids.is_empty() || self.forward_ids.contains(&entry.forward_id)
    }
}

pub struct PortForwardRecord {
    entry: ForwardPortEntry,
    lifecycle: Arc<PortForwardLifecycle>,
}

impl PortForwardRecord {
    pub(super) fn new(
        entry: ForwardPortEntry,
        cancel: CancellationToken,
        listen_owner: SideOwner,
        connect_owner: SideOwner,
    ) -> Self {
        Self {
            entry,
            lifecycle: Arc::new(PortForwardLifecycle::new(
                cancel,
                listen_owner,
                connect_owner,
            )),
        }
    }

    pub(super) fn entry(&self) -> &ForwardPortEntry {
        &self.entry
    }

    pub(super) fn spawn_task<F>(&self, store: PortForwardStore, future: F)
    where
        F: Future<Output = anyhow::Result<()>> + Send + 'static,
    {
        let lifecycle = self.lifecycle.clone();
        lifecycle.completion.send_replace(None);
        let forward_id = self.entry.forward_id.clone();
        let task = tokio::spawn(async move {
            let result = future.await.map_err(|error| format!("{error:#}"));
            store.owner_finished(&forward_id, &lifecycle, result);
        });
        *self
            .lifecycle
            .task
            .lock()
            .unwrap_or_else(|poison| poison.into_inner()) = Some(task);
    }

    #[cfg(test)]
    fn into_parts(self) -> (ForwardPortEntry, Arc<PortForwardLifecycle>) {
        (self.entry, self.lifecycle)
    }
}

struct PortForwardCloseCandidate {
    forward_id: ForwardId,
    entry: ForwardPortEntry,
    lifecycle: Arc<PortForwardLifecycle>,
}

struct PortForwardLifecycle {
    cancel: CancellationToken,
    task: std::sync::Mutex<Option<JoinHandle<()>>>,
    completion: watch::Sender<Option<Result<(), String>>>,
    committed: Notify,
    listen_owner: SideOwner,
    connect_owner: SideOwner,
}

impl PortForwardLifecycle {
    fn new(cancel: CancellationToken, listen_owner: SideOwner, connect_owner: SideOwner) -> Self {
        Self {
            cancel,
            task: std::sync::Mutex::new(None),
            completion: watch::channel(Some(Ok(()))).0,
            committed: Notify::new(),
            listen_owner,
            connect_owner,
        }
    }

    fn owned_by_target_instance(&self, target: &str, daemon_instance_id: &str) -> bool {
        side_owned_by_target_instance(&self.listen_owner, target, daemon_instance_id)
            || side_owned_by_target_instance(&self.connect_owner, target, daemon_instance_id)
    }
}

fn side_owned_by_target_instance(
    owner: &SideOwner,
    target: &str,
    daemon_instance_id: &str,
) -> bool {
    matches!(
        owner,
        SideOwner::Target {
            name,
            daemon_instance_id: owner_instance,
        } if name == target && owner_instance == daemon_instance_id
    )
}

fn begin_close_locked(
    state: &mut PortForwardStoreState,
    forward_ids: &[ForwardId],
) -> anyhow::Result<Vec<PortForwardCloseCandidate>> {
    let mut seen = HashSet::with_capacity(forward_ids.len());
    let mut candidates = Vec::with_capacity(forward_ids.len());
    for id in forward_ids {
        let entry = state
            .public_entries
            .get(id.as_str())
            .ok_or_else(|| anyhow::anyhow!("unknown forward_id `{id}`"))?;
        let lifecycle = state
            .lifecycle_entries
            .get(id.as_str())
            .ok_or_else(|| anyhow::anyhow!("missing lifecycle for forward_id `{id}`"))?;
        if seen.insert(id.clone()) {
            candidates.push(PortForwardCloseCandidate {
                forward_id: id.clone(),
                entry: entry.clone(),
                lifecycle: lifecycle.clone(),
            });
        }
    }
    // Accept and cancel the entire batch before any caller can suspend.
    for candidate in &candidates {
        with_closing_entry(state, candidate.forward_id.as_str());
        candidate.lifecycle.cancel.cancel();
        if candidate
            .lifecycle
            .completion
            .borrow()
            .as_ref()
            .is_some_and(Result::is_ok)
        {
            state.public_entries.remove(&candidate.forward_id);
            state.lifecycle_entries.remove(&candidate.forward_id);
        }
    }
    Ok(candidates)
}

async fn wait_lifecycle(lifecycle: &PortForwardLifecycle) -> anyhow::Result<()> {
    let mut completion = lifecycle.completion.subscribe();
    loop {
        if let Some(result) = completion.borrow_and_update().clone() {
            return result.map_err(anyhow::Error::msg);
        }
        completion
            .changed()
            .await
            .map_err(|_| anyhow::anyhow!("forward owner ended without completion"))?;
    }
}

fn with_closing_entry(state: &mut PortForwardStoreState, forward_id: &str) {
    if let Some(entry) = state.public_entries.get_mut(forward_id) {
        let was_reconnecting = is_reconnecting_entry(entry);
        entry.phase = ForwardPortPhase::Closing;
        if was_reconnecting {
            state.accounting.reconnecting_count =
                state.accounting.reconnecting_count.saturating_sub(1);
        }
    }
}

fn closed_entry(mut entry: ForwardPortEntry) -> ForwardPortEntry {
    entry.status = ForwardPortStatus::Closed;
    entry.phase = ForwardPortPhase::Closed;
    entry.listen_state.health = ForwardPortSideHealth::Closed;
    entry.connect_state.health = ForwardPortSideHealth::Closed;
    entry.last_error = None;
    entry
}

fn mark_entry_failed(entry: &mut ForwardPortEntry, error: String) {
    entry.status = ForwardPortStatus::Failed;
    entry.phase = ForwardPortPhase::Failed;
    entry.listen_state.health = ForwardPortSideHealth::Failed;
    entry.connect_state.health = ForwardPortSideHealth::Failed;
    entry.last_error = Some(error);
}

fn derive_phase(entry: &ForwardPortEntry) -> ForwardPortPhase {
    if entry.listen_state.health == ForwardPortSideHealth::Failed
        || entry.connect_state.health == ForwardPortSideHealth::Failed
    {
        ForwardPortPhase::Failed
    } else if entry.listen_state.health == ForwardPortSideHealth::Closed
        && entry.connect_state.health == ForwardPortSideHealth::Closed
    {
        ForwardPortPhase::Closed
    } else if entry.listen_state.health == ForwardPortSideHealth::Ready
        && entry.connect_state.health == ForwardPortSideHealth::Ready
    {
        ForwardPortPhase::Ready
    } else {
        ForwardPortPhase::Reconnecting
    }
}

pub async fn close_all(store: &PortForwardStore) {
    let candidates = {
        let mut state = store.state_write();
        let ids = state.public_entries.keys().cloned().collect::<Vec<_>>();
        begin_close_locked(&mut state, &ids)
    };
    match candidates {
        Ok(candidates) => {
            if let Err(error) = store.wait_closed(candidates).await {
                tracing::warn!(%error, "port forward shutdown is still pending");
            }
        }
        Err(error) => tracing::warn!(%error, "failed to begin port forward shutdown"),
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use remote_exec_proto::public::{
        ForwardPortEntry, ForwardPortLimitSummary, ForwardPortPhase, ForwardPortProtocol,
        ForwardPortSideHealth, ForwardPortSideRole, ForwardPortStatus,
    };
    use tokio::sync::oneshot;
    use tokio_util::sync::CancellationToken;

    use super::*;
    use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

    const TEST_DAEMON_INSTANCE_ID: &str = "daemon-test-instance";

    #[tokio::test]
    async fn has_forward_involving_matches_either_side() {
        let store = PortForwardStore::default();
        assert!(!store.has_forward_involving("builder-a").await);

        store
            .insert(test_record_with_sides("fwd_sides", "local", "builder-a"))
            .await;
        assert!(store.has_forward_involving("local").await);
        assert!(store.has_forward_involving("builder-a").await);
        assert!(!store.has_forward_involving("builder-b").await);
    }

    #[tokio::test]
    async fn mark_ready_keeps_forward_reconnecting_until_both_sides_ready() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_state")).await;

        store
            .mark_reconnecting(
                "fwd_state",
                ForwardPortSideRole::Connect,
                "connect-side tunnel lost".to_string(),
                16,
            )
            .await
            .unwrap();
        store
            .mark_ready("fwd_state", ForwardPortSideRole::Listen)
            .await;

        let reconnecting = store.list(&filter_one("fwd_state")).await.remove(0);
        assert_eq!(reconnecting.status, ForwardPortStatus::Open);
        assert_eq!(reconnecting.phase, ForwardPortPhase::Reconnecting);
        assert_eq!(
            reconnecting.listen_state.health,
            ForwardPortSideHealth::Ready
        );
        assert_eq!(
            reconnecting.connect_state.health,
            ForwardPortSideHealth::Reconnecting
        );

        store
            .mark_ready("fwd_state", ForwardPortSideRole::Connect)
            .await;

        let ready = store.list(&filter_one("fwd_state")).await.remove(0);
        assert_eq!(ready.status, ForwardPortStatus::Open);
        assert_eq!(ready.phase, ForwardPortPhase::Ready);
        assert_eq!(ready.listen_state.health, ForwardPortSideHealth::Ready);
        assert_eq!(ready.connect_state.health, ForwardPortSideHealth::Ready);
    }

    #[tokio::test]
    async fn mark_ready_releases_reconnecting_capacity() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_ready_first")).await;
        store.insert(test_record("fwd_ready_second")).await;

        store
            .mark_reconnecting(
                "fwd_ready_first",
                ForwardPortSideRole::Connect,
                "connect-side tunnel lost".to_string(),
                1,
            )
            .await
            .unwrap();
        store
            .mark_ready("fwd_ready_first", ForwardPortSideRole::Connect)
            .await;

        store
            .mark_reconnecting(
                "fwd_ready_second",
                ForwardPortSideRole::Listen,
                "listen-side tunnel lost".to_string(),
                1,
            )
            .await
            .unwrap();

        let second = store.list(&filter_one("fwd_ready_second")).await.remove(0);
        assert_eq!(second.status, ForwardPortStatus::Open);
        assert_eq!(second.phase, ForwardPortPhase::Reconnecting);
    }

    #[tokio::test]
    async fn mark_reconnecting_budget_does_not_fail_a_new_forward() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_first")).await;
        store.insert(test_record("fwd_second")).await;

        store
            .mark_reconnecting(
                "fwd_first",
                ForwardPortSideRole::Connect,
                "connect-side tunnel lost".to_string(),
                1,
            )
            .await
            .unwrap();
        let error = store
            .mark_reconnecting(
                "fwd_second",
                ForwardPortSideRole::Listen,
                "listen-side tunnel lost".to_string(),
                1,
            )
            .await
            .unwrap_err()
            .to_string();

        assert!(error.contains("port_forward_limit_exceeded"));
        let first = store.list(&filter_one("fwd_first")).await.remove(0);
        assert_eq!(first.status, ForwardPortStatus::Open);
        assert_eq!(first.phase, ForwardPortPhase::Reconnecting);

        let second = store.list(&filter_one("fwd_second")).await.remove(0);
        assert_eq!(second.status, ForwardPortStatus::Open);
        assert_eq!(second.phase, ForwardPortPhase::Ready);
    }

    #[tokio::test]
    async fn active_tcp_stream_accounting_is_store_owned() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_streams")).await;

        assert!(store.try_reserve_active_tcp_stream("fwd_streams", 1).await);
        assert!(!store.try_reserve_active_tcp_stream("fwd_streams", 1).await);
        let reserved = store.list(&filter_one("fwd_streams")).await.remove(0);
        assert_eq!(reserved.active_tcp_streams, 1);

        store.release_active_tcp_stream("fwd_streams");
        let released = store.list(&filter_one("fwd_streams")).await.remove(0);
        assert_eq!(released.active_tcp_streams, 0);
    }

    #[tokio::test]
    async fn committed_forward_keeps_public_lifecycle_and_accounting_separate() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_split")).await;

        assert_eq!(store.counts_for_test().await, (1, 1, 0, 0));
        store
            .mark_reconnecting(
                "fwd_split",
                ForwardPortSideRole::Connect,
                "connect-side tunnel lost".to_string(),
                16,
            )
            .await
            .unwrap();
        assert_eq!(store.counts_for_test().await, (1, 1, 0, 1));

        store.close(&[ForwardId::new("fwd_split")]).await.unwrap();
        assert_eq!(store.counts_for_test().await, (0, 0, 0, 0));
    }

    #[tokio::test]
    async fn failed_close_candidate_extraction_restores_public_state() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_incomplete")).await;
        store.remove_lifecycle_for_test("fwd_incomplete").await;

        let error = store
            .close(&[ForwardId::new("fwd_incomplete")])
            .await
            .unwrap_err()
            .to_string();

        assert!(error.contains("missing lifecycle"));
        let listed = store.list(&filter_one("fwd_incomplete")).await;
        assert_eq!(listed.len(), 1);
        assert_eq!(store.counts_for_test().await, (1, 0, 0, 0));
    }

    #[tokio::test]
    async fn pending_open_reservations_count_toward_total_limit() {
        let store = PortForwardStore::default();
        let limits = test_limits(1, 16);

        let reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap();
        let error = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap_err()
            .to_string();

        assert_eq!(
            store.list(&filter_all()).await.len(),
            0,
            "pending opens are internal reservations and should not be listed"
        );
        assert!(error.contains(OPEN_LIMIT_EXCEEDED));
        drop(reservations);
    }

    #[tokio::test]
    async fn pending_open_reservations_count_toward_side_pair_limit() {
        let store = PortForwardStore::default();
        let limits = test_limits(16, 1);

        let reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap();
        let same_pair_error = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap_err()
            .to_string();
        let other_pair = store
            .reserve_open_batch(DEFAULT_TEST_TARGET, "local", 1, limits)
            .await
            .unwrap();

        assert!(same_pair_error.contains(SIDE_PAIR_LIMIT_EXCEEDED));
        drop(reservations);
        drop(other_pair);
    }

    #[tokio::test]
    async fn releasing_pending_open_reservations_frees_capacity() {
        let store = PortForwardStore::default();
        let limits = test_limits(1, 1);
        let reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap();

        drop(reservations);

        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_ok()
        );
    }

    #[tokio::test]
    async fn dropping_pending_open_reservations_frees_capacity() {
        let store = PortForwardStore::default();
        let limits = test_limits(1, 1);
        let reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap();
        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_err()
        );

        drop(reservations);

        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_ok()
        );
    }

    #[tokio::test]
    async fn committed_open_reservation_is_listable_and_counts_until_closed() {
        let store = PortForwardStore::default();
        let limits = test_limits(1, 1);
        let mut reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap();
        let reservation = reservations.pop().unwrap();
        let forward_id = reservation.forward_id().clone();
        let record = test_record_with_sides(forward_id.as_str(), "local", DEFAULT_TEST_TARGET);

        store.commit_open(reservation, record).await.unwrap();

        let listed = store.list(&filter_one(forward_id.as_str())).await;
        assert_eq!(listed.len(), 1);
        let error = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap_err()
            .to_string();
        assert!(error.contains(OPEN_LIMIT_EXCEEDED));

        store.close(&[forward_id]).await.unwrap();
        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_ok()
        );
    }

    #[tokio::test]
    async fn close_does_not_block_unrelated_forwards_behind_waiting_close_task() {
        let store = PortForwardStore::default();
        let blocked = test_record("fwd_blocked");
        let ready = test_record("fwd_ready");
        let (release_tx, release_rx) = oneshot::channel();

        blocked.spawn_task(store.clone(), async move {
            let _ = release_rx.await;
            Ok(())
        });
        store.insert(blocked).await;
        store.insert(ready).await;

        let blocked_close = tokio::spawn({
            let store = store.clone();
            async move { store.close(&[ForwardId::new("fwd_blocked")]).await }
        });
        tokio::task::yield_now().await;

        let ready_close = tokio::time::timeout(Duration::from_millis(200), async {
            store.close(&[ForwardId::new("fwd_ready")]).await
        })
        .await;
        assert!(
            ready_close.is_ok(),
            "unrelated close should not wait for a blocked forward task to stop"
        );
        assert!(ready_close.unwrap().is_ok());

        release_tx.send(()).unwrap();
        assert!(blocked_close.await.unwrap().is_ok());
    }

    #[tokio::test]
    async fn cancelled_batch_close_keeps_ownership_until_every_listener_stops() {
        let store = PortForwardStore::default();
        let first = test_record("fwd_cancel_first");
        let second = test_record("fwd_cancel_second");
        let first_cancel = first.lifecycle.cancel.clone();
        let second_cancel = second.lifecycle.cancel.clone();
        let first_lifecycle = first.lifecycle.clone();
        let second_lifecycle = second.lifecycle.clone();
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = listener.local_addr().unwrap();
        let (release_tx, release_rx) = oneshot::channel();
        first.spawn_task(store.clone(), {
            let cancel = first_cancel.clone();
            async move {
                cancel.cancelled().await;
                let _ = release_rx.await;
                Ok(())
            }
        });
        second.spawn_task(store.clone(), {
            let cancel = second_cancel.clone();
            async move {
                cancel.cancelled().await;
                drop(listener);
                Ok(())
            }
        });
        store.insert(first).await;
        store.insert(second).await;
        let closing = tokio::spawn({
            let store = store.clone();
            async move {
                store
                    .close(&[
                        ForwardId::new("fwd_cancel_first"),
                        ForwardId::new("fwd_cancel_second"),
                    ])
                    .await
            }
        });
        first_cancel.cancelled().await;
        // The whole batch is cancelled before close waits for the first owner.
        assert!(second_cancel.is_cancelled());
        let first_entry = store.list(&filter_one("fwd_cancel_first")).await.remove(0);
        assert_eq!(first_entry.phase, ForwardPortPhase::Closing);
        closing.abort();
        assert!(closing.await.unwrap_err().is_cancelled());
        tokio::time::timeout(Duration::from_secs(1), wait_lifecycle(&second_lifecycle))
            .await
            .unwrap()
            .unwrap();
        assert!(tokio::net::TcpStream::connect(address).await.is_err());
        assert!(!store.exists("fwd_cancel_second").await);
        release_tx.send(()).unwrap();
        tokio::time::timeout(Duration::from_secs(1), wait_lifecycle(&first_lifecycle))
            .await
            .unwrap()
            .unwrap();
        assert!(store.list(&filter_all()).await.is_empty());
    }

    #[tokio::test]
    async fn abandoned_open_keeps_quota_until_late_owner_cleanup_finishes() {
        let store = PortForwardStore::default();
        let limits = test_limits(1, 1);
        let reservation = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
            .await
            .unwrap()
            .pop()
            .unwrap();
        let id = reservation.forward_id().clone();
        let record = store
            .stage_open(reservation, test_record(id.as_str()))
            .unwrap();
        let interest =
            super::super::supervisor::OpenedForward::new(record.entry.clone(), store.clone());
        let completion = record.lifecycle.clone();
        let cancel = record.lifecycle.cancel.clone();
        let (release_tx, release_rx) = oneshot::channel();
        record.spawn_task(store.clone(), async move {
            // Model an uncancellable in-flight registration completing late.
            let _ = release_rx.await;
            assert!(cancel.is_cancelled());
            Ok(())
        });
        assert!(store.list(&filter_all()).await.is_empty());
        drop(interest);
        assert_eq!(
            store.list(&filter_one(id.as_str())).await[0].phase,
            ForwardPortPhase::Closing
        );
        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_err()
        );
        release_tx.send(()).unwrap();
        wait_lifecycle(&completion).await.unwrap();
        assert!(!store.exists(id.as_str()).await);
        assert!(
            store
                .reserve_open_batch("local", DEFAULT_TEST_TARGET, 1, limits)
                .await
                .is_ok()
        );
    }

    #[tokio::test]
    async fn batch_commit_is_explicit_and_cannot_publish_a_cancelled_member() {
        let store = PortForwardStore::default();
        let mut reservations = store
            .reserve_open_batch("local", DEFAULT_TEST_TARGET, 2, test_limits(2, 2))
            .await
            .unwrap();
        let mut ids = Vec::new();
        let mut completions = Vec::new();
        for reservation in reservations.drain(..) {
            let id = reservation.forward_id().clone();
            let record = store
                .stage_open(reservation, test_record(id.as_str()))
                .unwrap();
            completions.push(record.lifecycle.clone());
            let owner_store = store.clone();
            let owner_id = id.clone();
            let cancel = record.lifecycle.cancel.clone();
            record.spawn_task(store.clone(), async move {
                assert!(!owner_store.wait_committed(owner_id.as_str(), &cancel).await);
                Ok(())
            });
            store
                .prepared(id.as_str(), "127.0.0.1:10000".to_string())
                .unwrap();
            ids.push(id);
        }
        assert!(store.list(&filter_all()).await.is_empty());
        // A prepared item has no deadline waiting for a later item's commit.
        tokio::task::yield_now().await;
        assert!(completions[0].completion.borrow().is_none());
        store.abandon_open(ids[1].as_str());
        assert!(store.commit_open_batch(&ids).is_err());
        assert_eq!(
            store
                .state_read()
                .public_entries
                .get(&ids[0])
                .unwrap()
                .phase,
            ForwardPortPhase::Opening
        );
        store.abandon_open(ids[0].as_str());
        for completion in completions {
            wait_lifecycle(&completion).await.unwrap();
        }
        assert!(store.list(&filter_all()).await.is_empty());
    }

    #[tokio::test]
    async fn completed_owner_cannot_leave_a_live_reconnecting_record() {
        let store = PortForwardStore::default();
        let record = test_record("fwd_owner_ended");
        let completion = record.lifecycle.clone();
        let (release_tx, release_rx) = oneshot::channel();
        record.spawn_task(store.clone(), async move {
            let _ = release_rx.await;
            Ok(())
        });
        store.insert(record).await;
        store
            .mark_reconnecting(
                "fwd_owner_ended",
                ForwardPortSideRole::Connect,
                "daemon instance replaced".to_string(),
                1,
            )
            .await
            .unwrap();
        assert_eq!(store.counts_for_test().await, (1, 1, 0, 1));
        release_tx.send(()).unwrap();
        wait_lifecycle(&completion).await.unwrap();
        assert_eq!(store.counts_for_test().await, (0, 0, 0, 0));
        assert!(store.list(&filter_all()).await.is_empty());
    }

    #[tokio::test]
    async fn large_close_batch_uses_one_wait_budget_and_keeps_cleanup_owners() {
        let store = PortForwardStore::default();
        let release = CancellationToken::new();
        let mut ids = Vec::new();
        let mut completions = Vec::new();
        for index in 0..17 {
            let id = ForwardId::new(format!("fwd_close_budget_{index}"));
            let record = test_record(id.as_str());
            let cancel = record.lifecycle.cancel.clone();
            completions.push(record.lifecycle.clone());
            let release = release.clone();
            record.spawn_task(store.clone(), async move {
                cancel.cancelled().await;
                release.cancelled().await;
                Ok(())
            });
            store.insert(record).await;
            ids.push(id);
        }
        let result = tokio::time::timeout(
            FORWARD_TASK_STOP_TIMEOUT + Duration::from_secs(1),
            store.close(&ids),
        )
        .await
        .expect("the second waiting group must not start a fresh close budget");
        let error = result.unwrap_err();
        assert!(
            error.downcast_ref::<DomainError>().is_some_and(
                |error| error.code.as_str() == RpcErrorCode::RequestTimeout.wire_value()
            )
        );
        assert_eq!(store.list(&filter_all()).await.len(), 17);
        assert!(
            completions
                .iter()
                .all(|lifecycle| lifecycle.cancel.is_cancelled())
        );
        release.cancel();
        for completion in completions {
            wait_lifecycle(&completion).await.unwrap();
        }
        assert!(store.list(&filter_all()).await.is_empty());
    }

    #[tokio::test]
    async fn close_target_instance_closes_only_matching_remote_owned_forwards() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_matching_connect")).await;
        store
            .insert(test_record_with_target_owner(
                "fwd_matching_listen",
                DEFAULT_TEST_TARGET,
                Some(TEST_DAEMON_INSTANCE_ID),
                "local",
                None,
            ))
            .await;
        store
            .insert(test_record_with_target_owner(
                "fwd_other_instance",
                "local",
                None,
                DEFAULT_TEST_TARGET,
                Some("daemon-other-instance"),
            ))
            .await;
        store
            .insert(test_record_with_sides("fwd_local_only", "local", "local"))
            .await;

        let closed = store
            .close_target_instance(
                DEFAULT_TEST_TARGET,
                TEST_DAEMON_INSTANCE_ID,
                "target daemon instance changed",
            )
            .await
            .unwrap();
        let mut closed_ids = closed
            .iter()
            .map(|entry| entry.forward_id.as_str())
            .collect::<Vec<_>>();
        closed_ids.sort_unstable();

        assert_eq!(
            closed_ids,
            vec!["fwd_matching_connect", "fwd_matching_listen"]
        );
        assert_eq!(
            store
                .list(&filter_all())
                .await
                .iter()
                .map(|entry| entry.forward_id.as_str())
                .collect::<Vec<_>>(),
            vec!["fwd_local_only", "fwd_other_instance"]
        );
    }

    #[tokio::test]
    async fn close_target_instance_is_noop_for_unmatched_instance() {
        let store = PortForwardStore::default();
        store.insert(test_record("fwd_keep")).await;

        let closed = store
            .close_target_instance(
                DEFAULT_TEST_TARGET,
                "daemon-other-instance",
                "target daemon instance changed",
            )
            .await
            .unwrap();

        assert!(closed.is_empty());
        assert_eq!(store.list(&filter_all()).await.len(), 1);
    }

    fn filter_one(forward_id: &str) -> PortForwardFilter {
        PortForwardFilter {
            listen_side: None,
            connect_side: None,
            forward_ids: vec![ForwardId::new(forward_id)],
        }
    }

    fn filter_all() -> PortForwardFilter {
        PortForwardFilter {
            listen_side: None,
            connect_side: None,
            forward_ids: Vec::new(),
        }
    }

    fn test_limits(
        max_open_forwards_total: usize,
        max_forwards_per_side_pair: usize,
    ) -> BrokerPortForwardLimits {
        BrokerPortForwardLimits {
            max_open_forwards_total,
            max_forwards_per_side_pair,
            ..BrokerPortForwardLimits::default()
        }
    }

    fn test_record(forward_id: &str) -> PortForwardRecord {
        test_record_with_sides(forward_id, "local", DEFAULT_TEST_TARGET)
    }

    fn test_record_with_sides(
        forward_id: &str,
        listen_side: &str,
        connect_side: &str,
    ) -> PortForwardRecord {
        let listen_owner = test_side_owner(listen_side);
        let connect_owner = test_side_owner(connect_side);
        PortForwardRecord::new(
            ForwardPortEntry::new_open(
                ForwardId::new(forward_id),
                listen_side.to_string(),
                "127.0.0.1:10000".to_string(),
                connect_side.to_string(),
                "127.0.0.1:10001".to_string(),
                ForwardPortProtocol::Tcp,
                ForwardPortLimitSummary {
                    max_active_tcp_streams: 256,
                    max_reconnecting_forwards: 16,
                },
            ),
            CancellationToken::new(),
            listen_owner,
            connect_owner,
        )
    }

    fn test_record_with_target_owner(
        forward_id: &str,
        listen_side: &str,
        listen_daemon_instance_id: Option<&str>,
        connect_side: &str,
        connect_daemon_instance_id: Option<&str>,
    ) -> PortForwardRecord {
        let listen_owner = match listen_daemon_instance_id {
            Some(daemon_instance_id) => SideOwner::Target {
                name: listen_side.to_string(),
                daemon_instance_id: daemon_instance_id.to_string(),
            },
            None => SideOwner::BrokerHost,
        };
        let connect_owner = match connect_daemon_instance_id {
            Some(daemon_instance_id) => SideOwner::Target {
                name: connect_side.to_string(),
                daemon_instance_id: daemon_instance_id.to_string(),
            },
            None => SideOwner::BrokerHost,
        };
        PortForwardRecord::new(
            ForwardPortEntry::new_open(
                ForwardId::new(forward_id),
                listen_side.to_string(),
                "127.0.0.1:10000".to_string(),
                connect_side.to_string(),
                "127.0.0.1:10001".to_string(),
                ForwardPortProtocol::Tcp,
                ForwardPortLimitSummary {
                    max_active_tcp_streams: 256,
                    max_reconnecting_forwards: 16,
                },
            ),
            CancellationToken::new(),
            listen_owner,
            connect_owner,
        )
    }

    fn test_side_owner(side: &str) -> SideOwner {
        if side == "local" {
            SideOwner::BrokerHost
        } else {
            SideOwner::Target {
                name: side.to_string(),
                daemon_instance_id: TEST_DAEMON_INSTANCE_ID.to_string(),
            }
        }
    }
}
