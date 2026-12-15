//! The broker's authority for captured results, caller delivery, and close intent.
use anyhow::Context;
use remote_exec_proto::error::Error;
use remote_exec_proto::generated::store_layouts::broker_sessions::{
    self as layout, DeliveryKind, EndpointKind,
};
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::id_tlv::value::{self, Binary};
use remote_exec_proto::id_tlv::{Reader, store};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    BrokerCompletion, ExecCloseCause, ExecReleaseMode, SourceOutcome, SourceTerminal,
};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};
use std::ops::Bound::{Included, Unbounded};
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use tokio::sync::{Notify, watch};

mod checkpoint;
#[cfg(test)]
mod checkpoint_tests;

// Private session metadata has its own schema; it does not negotiate wire versions.
#[cfg(test)]
const STORE_MAGIC: &[u8; 8] = layout::MAGIC;
#[cfg(test)]
const STORE_MAJOR: u16 = layout::MAJOR;
pub(crate) const STORE_FILE_NAME: &str = "sessions.tlv";
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum TranscriptEndpoint {
    EmbeddedLocal,
    Daemon { daemon_id: String },
}
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(tag = "kind", content = "through_offset", rename_all = "snake_case")]
pub enum SessionDelivery {
    Pending(u64),
    TerminalDelivered(u64),
}
impl SessionDelivery {
    pub fn through_offset(&self) -> u64 {
        match self {
            Self::Pending(n) | Self::TerminalDelivered(n) => *n,
        }
    }
    pub fn terminal_delivered(&self) -> bool {
        matches!(self, Self::TerminalDelivered(_))
    }
}
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SessionRecord {
    pub session_id: String,
    pub target: String,
    pub is_pty: bool,
    pub daemon_id: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) dynamic_reverse: Option<crate::config::ReverseTransport>,
    pub daemon_session_id: String,
    pub daemon_instance_id: String,
    pub captured_through: u64,
    pub completion: Option<BrokerCompletion>,
    pub delivery: SessionDelivery,
    pub intent: Option<ExecCloseCause>,
    pub last_used_order: u64,
    pub transcript_endpoint: TranscriptEndpoint,
}

impl SessionRecord {
    pub(crate) fn daemon_instance(&self) -> crate::daemon_client::DaemonInstance {
        crate::daemon_client::DaemonInstance {
            daemon_id: self.daemon_id.clone(),
            instance_id: self.daemon_instance_id.clone(),
            dynamic_reverse: self.dynamic_reverse,
        }
    }
    pub(crate) fn release_mode(&self) -> ExecReleaseMode {
        match &self.completion {
            Some(BrokerCompletion::Captured(SourceTerminal {
                final_offset,
                outcome: SourceOutcome::Exited(_),
                ..
            })) if *final_offset == self.captured_through => {
                ExecReleaseMode::Committed(*final_offset)
            }
            _ => ExecReleaseMode::Abandon(self.intent.unwrap_or(ExecCloseCause::Abandoned)),
        }
    }

    fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.delivery.through_offset() <= self.captured_through,
            "session delivery exceeds captured output"
        );
        anyhow::ensure!(
            !self.delivery.terminal_delivered() || self.completion.is_some(),
            "terminal delivery has no captured result"
        );
        if let Some(BrokerCompletion::Captured(terminal)) = &self.completion {
            use remote_exec_proto::wire_contract::SourceOutcome;
            let valid = match terminal.outcome {
                SourceOutcome::Exited(_) => self.captured_through == terminal.final_offset,
                SourceOutcome::CaptureFailed(_) => self.captured_through <= terminal.final_offset,
            };
            anyhow::ensure!(
                valid,
                "session captured cursor conflicts with source terminal"
            );
        }
        Ok(())
    }
}
#[derive(Debug, Clone)]
struct StoreFile {
    // Runtime checkpoint state shares the authority lock; it is never encoded.
    checkpoint: checkpoint::Checkpoint,
    inserting: BTreeSet<String>,
    broker_id: String,
    sessions: BTreeMap<String, SessionRecord>,
    next_use_order: u64,
    cleanup_deadlines: BTreeMap<String, tokio::time::Instant>,
}

impl StoreFile {
    fn resolve_session(&self, reference: &str) -> Result<&SessionRecord, Error> {
        if let Some(record) = self.sessions.get(reference) {
            return Ok(record);
        }
        let suffix = reference.strip_prefix("sess_").unwrap_or(reference);
        if suffix.is_empty() {
            return Err(crate::state::unknown_process_error(reference));
        }
        let prefix = format!("sess_{suffix}");
        let mut matches = self
            .sessions
            .range::<str, _>((Included(prefix.as_str()), Unbounded));
        let Some((id, record)) = matches.next().filter(|(id, _)| id.starts_with(&prefix)) else {
            return Err(crate::state::unknown_process_error(reference));
        };
        if id != &prefix
            && matches
                .next()
                .is_some_and(|(id, _)| id.starts_with(&prefix))
        {
            return Err(Error::new(RpcErrorCode::BadRequest, "")
                .with_extension("reason", ExtensionValue::string("ambiguous_session_id"))
                .with_extension("session_id", ExtensionValue::string(reference)));
        }
        Ok(record)
    }
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<StdMutex<StoreFile>>,
    #[cfg(test)]
    path: Arc<PathBuf>,
    capacity: usize,
    pending: Arc<AtomicUsize>,
    capacity_changed: Arc<Notify>,
    changed: Arc<watch::Sender<u64>>,
    writer: Arc<checkpoint::Writer>,
}
pub(crate) struct SessionReservation {
    pending: Option<Arc<AtomicUsize>>,
    capacity_changed: Arc<Notify>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StopRequestStatus {
    Accepted,
    AlreadyStopping,
    AlreadyFinished,
}

impl SessionReservation {
    pub(crate) fn commit(mut self) {
        self.release();
    }
    fn release(&mut self) {
        if let Some(pending) = self.pending.take() {
            pending.fetch_sub(1, Ordering::AcqRel);
            self.capacity_changed.notify_waiters();
        }
    }
}
impl Drop for SessionReservation {
    fn drop(&mut self) {
        self.release();
    }
}
impl SessionStore {
    fn from_file(
        path: PathBuf,
        file: StoreFile,
        capacity: usize,
        state_lock: Option<Arc<remote_exec_host::state_lock::StateLock>>,
    ) -> Self {
        let inner = Arc::new(StdMutex::new(file));
        let path = Arc::new(path);
        let writer = Arc::new(checkpoint::Writer::start(
            inner.clone(),
            path.clone(),
            state_lock,
        ));
        Self {
            inner,
            #[cfg(test)]
            path,
            capacity,
            pending: Arc::new(AtomicUsize::new(0)),
            capacity_changed: Arc::new(Notify::new()),
            changed: Arc::new(watch::channel(0).0),
            writer,
        }
    }
    pub async fn load(
        path: PathBuf,
        broker_id: &str,
        capacity: usize,
        state_lock: Arc<remote_exec_host::state_lock::StateLock>,
    ) -> anyhow::Result<Self> {
        Self::load_inner(path, broker_id, capacity, Some(state_lock)).await
    }

    #[cfg(test)]
    pub(crate) async fn load_unlocked_for_test(
        path: PathBuf,
        broker_id: &str,
        capacity: usize,
    ) -> anyhow::Result<Self> {
        Self::load_inner(path, broker_id, capacity, None).await
    }

    async fn load_inner(
        path: PathBuf,
        broker_id: &str,
        capacity: usize,
        state_lock: Option<Arc<remote_exec_host::state_lock::StateLock>>,
    ) -> anyhow::Result<Self> {
        anyhow::ensure!(
            capacity > 0,
            "session mapping capacity must be greater than zero"
        );
        let read_path = path.clone();
        let bytes = tokio::task::spawn_blocking(move || store::read_file(&read_path)).await?;
        let file = match bytes {
            Ok(bytes) => decode_store(&bytes, broker_id)
                .with_context(|| format!("parsing broker session state `{}`", path.display()))?,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                // A renamed store must never silently discard pre-migration state.
                let legacy = path.with_extension("json");
                anyhow::ensure!(
                    !legacy.exists(),
                    "unsupported broker session state format in `{}`; existing records require explicit migration",
                    legacy.display()
                );
                StoreFile {
                    checkpoint: checkpoint::Checkpoint::default(),
                    inserting: BTreeSet::new(),
                    broker_id: broker_id.into(),
                    sessions: BTreeMap::new(),
                    next_use_order: 0,
                    cleanup_deadlines: BTreeMap::new(),
                }
            }
            Err(error) => return Err(error.into()),
        };
        Ok(Self::from_file(path, file, capacity, state_lock))
    }
    fn notify(&self) {
        self.changed
            .send_modify(|version| *version = version.wrapping_add(1));
    }
    pub(crate) fn subscribe(&self) -> watch::Receiver<u64> {
        self.changed.subscribe()
    }
    pub(crate) fn snapshot(&self, id: &str) -> Option<SessionRecord> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .cloned()
    }
    pub async fn get(&self, id: &str) -> Option<SessionRecord> {
        self.snapshot(id)
    }
    pub(crate) fn resolve_session(&self, reference: &str) -> Result<SessionRecord, Error> {
        let file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        file.resolve_session(reference).cloned()
    }
    pub(crate) fn record_for_request(
        &self,
        reference: &str,
        wants_control: bool,
    ) -> Result<SessionRecord, Error> {
        let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        let record = file.resolve_session(reference)?;
        Self::check_record_use(record, wants_control)?;
        let mut record = record.clone();
        file.next_use_order = file.next_use_order.saturating_add(1);
        let order = file.next_use_order;
        record.last_used_order = order;
        file.sessions
            .get_mut(&record.session_id)
            .expect("checked session")
            .last_used_order = order;
        file.checkpoint.changed(None);
        Ok(record)
    }

    /// Read current membership/close intent without cloning a metadata snapshot.
    pub(crate) fn check_use(&self, id: &str, wants_control: bool) -> Result<(), Error> {
        let file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        let record = file
            .sessions
            .get(id)
            .ok_or_else(|| crate::state::unknown_process_error(id))?;
        Self::check_record_use(record, wants_control)
    }

    fn check_record_use(record: &SessionRecord, wants_control: bool) -> Result<(), Error> {
        if record.intent.is_some() {
            return Err(if wants_control {
                Error::new(RpcErrorCode::ExecSessionClosing, "")
            } else {
                Error::new(
                    RpcErrorCode::UnknownSession,
                    format!("session `{}` is being retired", record.session_id),
                )
            });
        }
        Ok(())
    }
    pub(crate) fn is_running(&self, id: &str) -> bool {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .is_some_and(|record| record.completion.is_none())
    }
    pub(crate) fn has_completion(&self, id: &str) -> bool {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .is_some_and(|record| record.completion.is_some())
    }
    pub(crate) fn completion(&self, id: &str) -> Option<BrokerCompletion> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .and_then(|record| record.completion.clone())
    }
    pub(crate) fn intent(&self, id: &str) -> Option<ExecCloseCause> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .and_then(|record| record.intent)
    }
    pub(crate) fn cleanup_deadline(&self, id: &str) -> Option<tokio::time::Instant> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .cleanup_deadlines
            .get(id)
            .copied()
    }
    pub(crate) fn release_mode(&self, id: &str) -> Option<ExecReleaseMode> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .map(SessionRecord::release_mode)
    }
    pub(crate) fn removal_status(&self, id: &str) -> Option<bool> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .map(|record| record.delivery.terminal_delivered() || record.intent.is_some())
    }
    pub(crate) fn captured_through(&self, id: &str) -> Option<u64> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .map(|record| record.captured_through)
    }
    pub(crate) fn delivered_through(&self, id: &str) -> u64 {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .get(id)
            .map_or(0, |record| record.delivery.through_offset())
    }
    pub fn capacity(&self) -> usize {
        self.capacity
    }
    pub async fn len(&self) -> usize {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .len()
    }
    pub(crate) fn records(&self) -> Vec<SessionRecord> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .values()
            .cloned()
            .collect()
    }

    pub(crate) fn protect_dynamic_targets(
        &self,
        protected: &mut std::collections::HashSet<(crate::config::ReverseTransport, String)>,
    ) {
        let file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        protected.extend(file.sessions.values().filter_map(|record| {
            let transport = record.dynamic_reverse?;
            (record.completion.is_none() || file.cleanup_deadlines.contains_key(&record.session_id))
                .then(|| (transport, record.daemon_id.clone()))
        }));
    }

    pub(crate) fn has_dynamic_target_work(
        &self,
        target: &str,
        transport: crate::config::ReverseTransport,
    ) -> bool {
        let file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        file.sessions.values().any(|record| {
            record.target == target
                && record.dynamic_reverse == Some(transport)
                && (record.completion.is_none()
                    || file.cleanup_deadlines.contains_key(&record.session_id))
        })
    }
    pub fn pending_count(&self) -> usize {
        self.pending.load(Ordering::Acquire)
    }
    pub(crate) fn occupied_slots(&self) -> usize {
        // Insertion transfers a reservation into a row under this same lock.
        let file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        file.sessions.len() + self.pending_count()
    }
    pub(crate) fn capacity_changes(&self) -> Arc<Notify> {
        self.capacity_changed.clone()
    }
    pub fn reserve_slot(&self) -> SessionReservation {
        self.pending.fetch_add(1, Ordering::AcqRel);
        SessionReservation {
            pending: Some(self.pending.clone()),
            capacity_changed: self.capacity_changed.clone(),
        }
    }
    // Mutate authority once. Checkpoint completion never writes a snapshot back
    // into memory, so concurrent capture/delivery needs no field merge list.
    fn mutate<T>(
        &self,
        mutate: impl FnOnce(&mut StoreFile) -> anyhow::Result<(T, bool)>,
    ) -> anyhow::Result<(T, Option<u64>)> {
        let (result, generation) = {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            anyhow::ensure!(
                !file.checkpoint.is_closing(),
                "exec session store is shutting down"
            );
            let (result, changed) = mutate(&mut file)?;
            let generation =
                changed.then(|| file.checkpoint.changed(Some(std::time::Duration::ZERO)));
            (result, generation)
        };
        if generation.is_some() {
            self.notify();
            self.writer.wake();
        }
        Ok((result, generation))
    }

    async fn update_if_changed<T>(
        &self,
        mutate: impl FnOnce(&mut StoreFile) -> anyhow::Result<(T, bool)>,
    ) -> anyhow::Result<T> {
        let (result, generation) = self.mutate(mutate)?;
        if let Some(generation) = generation {
            self.writer
                .wait_for(generation, checkpoint_deadline())
                .await
                .context("session update applied in memory but its checkpoint was not confirmed")?;
        }
        Ok(result)
    }

    // Cleanup must remain authoritative and continue even when storage is slow
    // or unavailable. The same writer owns its retry independently of callers.
    fn update_cleanup<T>(&self, mutate: impl FnOnce(&mut StoreFile) -> (T, bool)) -> T {
        let (result, changed) = {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            let (result, changed) = mutate(&mut file);
            if changed {
                file.checkpoint.changed(Some(std::time::Duration::ZERO));
            }
            (result, changed)
        };
        if changed {
            self.notify();
            self.writer.wake();
        }
        result
    }

    pub(crate) async fn complete_cleanup(&self, id: &str, completion: BrokerCompletion) {
        self.update_cleanup(|file| {
            let Some(record) = file.sessions.get_mut(id) else {
                return ((), false);
            };
            if record.completion.is_some() {
                return ((), false);
            }
            record.completion = Some(completion);
            ((), true)
        });
    }

    pub(crate) async fn abandon_start(&self, id: &str) {
        self.update_cleanup(|file| {
            let Some(record) = file.sessions.get_mut(id) else {
                return ((), false);
            };
            if record.intent == Some(ExecCloseCause::Abandoned) {
                return ((), false);
            }
            record.intent = Some(ExecCloseCause::Abandoned);
            file.cleanup_deadlines
                .entry(id.to_owned())
                .or_insert_with(crate::exec_transcripts::cleanup_deadline);
            ((), true)
        });
    }

    pub(crate) async fn remove_after_cleanup(&self, id: &str) {
        self.update_cleanup(|file| {
            file.cleanup_deadlines.remove(id);
            if file.sessions.remove(id).is_none() {
                return ((), false);
            }
            self.capacity_changed.notify_waiters();
            ((), true)
        });
    }

    pub(crate) async fn insert_allocated(
        &self,
        record: SessionRecord,
        reservation: SessionReservation,
        deadline: tokio::time::Instant,
    ) -> anyhow::Result<SessionRecord> {
        let (record, generation) = self.mutate(|file| {
            anyhow::ensure!(
                !file.sessions.contains_key(&record.session_id),
                "public session id already exists"
            );
            let mut record = record;
            file.next_use_order = file.next_use_order.saturating_add(1);
            record.last_used_order = file.next_use_order;
            file.inserting.insert(record.session_id.clone());
            file.sessions
                .insert(record.session_id.clone(), record.clone());
            // The memory row now owns this slot, including while its checkpoint
            // is pending. Admission must not count both row and reservation.
            reservation.commit();
            Ok((record, true))
        })?;
        let mut insertion = checkpoint::Insertion {
            store: self,
            id: &record.session_id,
            saved: false,
        };
        self.writer
            .wait_for(generation.expect("new mapping"), deadline)
            .await
            .context("saving new exec session mapping before takeover")?;
        insertion.saved = true;
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .inserting
            .remove(&record.session_id);
        // Admission may be waiting because every occupied row was provisional.
        self.capacity_changed.notify_waiters();
        drop(insertion);
        Ok(record)
    }
    pub(crate) fn capture(&self, id: &str, through: u64) {
        let changed = {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            if let Some(record) = file.sessions.get_mut(id) {
                if through > record.captured_through {
                    record.captured_through = through;
                    file.checkpoint.changed(None);
                    true
                } else {
                    false
                }
            } else {
                false
            }
        };
        // The transcript owns capture recovery. Delivery and structural writes
        // opportunistically checkpoint this watermark without a second timer.
        if changed {
            self.notify();
        }
    }
    pub(crate) async fn complete(
        &self,
        id: &str,
        through: u64,
        completion: BrokerCompletion,
    ) -> anyhow::Result<()> {
        self.update_if_changed(|file| {
            let Some(record) = file.sessions.get_mut(id) else {
                return Ok(((), false));
            };
            let mut changed = false;
            if let Some(existing) = &record.completion {
                anyhow::ensure!(*existing == completion, "conflicting exec completion");
            } else {
                record.completion = Some(completion.clone());
                changed = true;
            }
            if through > record.captured_through {
                record.captured_through = through;
                changed = true;
            }
            Ok(((), changed))
        })
        .await
    }
    #[cfg(test)]
    pub(crate) async fn set_intent(&self, id: &str, cause: ExecCloseCause) -> anyhow::Result<()> {
        self.update_if_changed(|file| {
            let Some(record) = file.sessions.get_mut(id) else {
                return Ok(((), false));
            };
            if record.intent.is_some() {
                return Ok(((), false));
            }
            record.intent = Some(cause);
            file.cleanup_deadlines
                .insert(id.to_owned(), crate::exec_transcripts::cleanup_deadline());
            Ok(((), true))
        })
        .await
    }
    pub(crate) async fn request_stop(
        &self,
        reference: &str,
    ) -> anyhow::Result<(String, StopRequestStatus)> {
        self.update_if_changed(|file| {
            let id = file.resolve_session(reference)?.session_id.clone();
            let record = file.sessions.get_mut(&id).expect("checked session");
            if record.completion.is_some() {
                return Ok(((id, StopRequestStatus::AlreadyFinished), false));
            }
            if record.intent.is_some() {
                return Ok(((id, StopRequestStatus::AlreadyStopping), false));
            }
            record.intent = Some(ExecCloseCause::Stopped);
            Ok(((id, StopRequestStatus::Accepted), true))
        })
        .await
    }
    pub(crate) fn publish_delivered(&self, id: &str, through: u64, terminal: bool) {
        let changed = {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            if let Some(record) = file.sessions.get_mut(id) {
                let through = through.max(record.delivery.through_offset());
                let delivery = if terminal || record.delivery.terminal_delivered() {
                    SessionDelivery::TerminalDelivered(through)
                } else {
                    SessionDelivery::Pending(through)
                };
                if delivery == record.delivery {
                    false
                } else {
                    record.delivery = delivery;
                    file.checkpoint
                        .changed(Some(std::time::Duration::from_secs(1)));
                    true
                }
            } else {
                false
            }
        };
        if changed {
            self.notify();
            self.writer.wake();
        }
    }
    pub(crate) async fn shutdown(&self) -> anyhow::Result<()> {
        self.writer.shutdown(&self.inner).await
    }
    #[cfg(test)]
    pub fn record_use(&self, id: &str) {
        {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            if !file.sessions.contains_key(id) {
                return;
            }
            file.next_use_order = file.next_use_order.saturating_add(1);
            let order = file.next_use_order;
            if let Some(record) = file.sessions.get_mut(id) {
                record.last_used_order = order;
            }
            file.checkpoint.changed(None);
        }
    }
    #[cfg(test)]
    pub async fn remove(&self, id: &str) -> anyhow::Result<()> {
        let removed = self
            .update_if_changed(|file| {
                file.cleanup_deadlines.remove(id);
                let removed = file.sessions.remove(id).is_some();
                Ok((removed, removed))
            })
            .await?;
        if removed {
            self.capacity_changed.notify_waiters();
        }
        Ok(())
    }
    pub(crate) async fn claim_eviction(
        &self,
        cancel: &tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<Option<SessionRecord>> {
        self.update_cleanup(|file| {
            if cancel.is_cancelled() {
                return (Err(anyhow::anyhow!("exec creation was cancelled")), false);
            }
            let victim = file
                .sessions
                .values()
                .filter(|record| {
                    record.intent.is_none() && !file.inserting.contains(&record.session_id)
                })
                .min_by_key(|record| {
                    (
                        u8::from(record.completion.is_none()),
                        record.last_used_order,
                    )
                })
                .cloned();
            if let Some(victim) = &victim {
                file.sessions.get_mut(&victim.session_id).unwrap().intent =
                    Some(ExecCloseCause::CapacityEvicted);
                file.cleanup_deadlines.insert(
                    victim.session_id.clone(),
                    crate::exec_transcripts::cleanup_deadline(),
                );
            }
            let changed = victim.is_some();
            (Ok(victim), changed)
        })
    }
    pub(crate) async fn evicting_records(&self) -> Vec<SessionRecord> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .values()
            .filter(|record| record.intent.is_some())
            .cloned()
            .collect()
    }
    pub(crate) fn needs_retirement_recovery(&self) -> bool {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .values()
            .any(|record| record.intent.is_some())
    }
    #[cfg(test)]
    pub async fn set_delivered_offset(&self, id: &str, offset: u64) -> anyhow::Result<()> {
        self.publish_delivered(id, offset, false);
        self.flush_checkpoint().await
    }
    #[cfg(test)]
    pub async fn insert_new(
        &self,
        target: String,
        daemon_id: String,
        daemon_session_id: String,
        daemon_instance_id: String,
        transcript_endpoint: TranscriptEndpoint,
    ) -> anyhow::Result<SessionRecord> {
        self.insert_allocated(
            SessionRecord {
                session_id: remote_exec_host::ids::new_public_session_id(),
                target,
                is_pty: false,
                daemon_id,
                dynamic_reverse: None,
                daemon_session_id,
                daemon_instance_id,
                captured_through: 0,
                completion: None,
                delivery: SessionDelivery::Pending(0),
                intent: None,
                last_used_order: 0,
                transcript_endpoint,
            },
            self.reserve_slot(),
            checkpoint_deadline(),
        )
        .await
    }

    #[cfg(test)]
    async fn flush_checkpoint(&self) -> anyhow::Result<()> {
        let generation = {
            let mut file = self.inner.lock().unwrap();
            file.checkpoint.request(std::time::Duration::ZERO);
            file.checkpoint.generation
        };
        self.writer.wake();
        self.writer
            .wait_for(generation, checkpoint_deadline())
            .await
    }
}

fn checkpoint_deadline() -> tokio::time::Instant {
    tokio::time::Instant::now()
        + std::time::Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS)
}
// These adapters own the runtime semantics; the generated layout owns field
// assignments, presence, and enum encoding.
fn session_view(session: &SessionRecord) -> layout::SessionRef<'_> {
    let (endpoint_kind, endpoint_daemon_id) = match &session.transcript_endpoint {
        TranscriptEndpoint::EmbeddedLocal => (EndpointKind::EmbeddedLocal, None),
        TranscriptEndpoint::Daemon { daemon_id } => (EndpointKind::Daemon, Some(daemon_id)),
    };
    layout::SessionRef {
        session_id: &session.session_id,
        target: &session.target,
        is_pty: u8::from(session.is_pty),
        daemon_id: &session.daemon_id,
        dynamic_reverse: session.dynamic_reverse.map(|transport| match transport {
            crate::config::ReverseTransport::Http => layout::DynamicReverseTransport::Plaintext,
            crate::config::ReverseTransport::Tls => layout::DynamicReverseTransport::Tls,
        }),
        daemon_session_id: &session.daemon_session_id,
        daemon_instance_id: &session.daemon_instance_id,
        captured_through: session.captured_through,
        completion: session.completion.as_ref(),
        delivery_kind: if session.delivery.terminal_delivered() {
            DeliveryKind::TerminalDelivered
        } else {
            DeliveryKind::Pending
        },
        delivered_through: session.delivery.through_offset(),
        intent: session.intent.as_ref(),
        last_used_order: session.last_used_order,
        endpoint_kind,
        endpoint_daemon_id,
    }
}
fn decode_session(bytes: &[u8]) -> anyhow::Result<SessionRecord> {
    let session = layout::Session::decode(bytes)?;
    let delivery = match session.delivery_kind {
        DeliveryKind::Pending => SessionDelivery::Pending(session.delivered_through),
        DeliveryKind::TerminalDelivered => {
            SessionDelivery::TerminalDelivered(session.delivered_through)
        }
    };
    let transcript_endpoint = match session.endpoint_kind {
        EndpointKind::EmbeddedLocal => TranscriptEndpoint::EmbeddedLocal,
        EndpointKind::Daemon => TranscriptEndpoint::Daemon {
            daemon_id: session
                .endpoint_daemon_id
                .context("daemon transcript endpoint has no daemon ID")?,
        },
    };
    let record = SessionRecord {
        session_id: session.session_id,
        target: session.target,
        is_pty: match session.is_pty {
            0 => false,
            1 => true,
            value => anyhow::bail!("invalid stored PTY flag {value}"),
        },
        daemon_id: session.daemon_id,
        dynamic_reverse: session.dynamic_reverse.map(|transport| match transport {
            layout::DynamicReverseTransport::Plaintext => crate::config::ReverseTransport::Http,
            layout::DynamicReverseTransport::Tls => crate::config::ReverseTransport::Tls,
        }),
        daemon_session_id: session.daemon_session_id,
        daemon_instance_id: session.daemon_instance_id,
        captured_through: session.captured_through,
        completion: session.completion,
        delivery,
        intent: session.intent,
        last_used_order: session.last_used_order,
        transcript_endpoint,
    };
    record
        .validate()
        .with_context(|| format!("invalid session `{}`", record.session_id))?;
    Ok(record)
}
fn encode_store(file: &StoreFile) -> std::io::Result<Vec<u8>> {
    let sessions = file.sessions.values().map(session_view).collect::<Vec<_>>();
    layout::RootRef {
        broker_id: &file.broker_id,
        sessions: &sessions,
    }
    .encode_file()
}
fn decode_store(bytes: &[u8], broker_id: &str) -> anyhow::Result<StoreFile> {
    let (_, body) = store::decode_file(bytes, layout::MAGIC, layout::MAJOR)?;
    // Finish decoding the outer record and array before interpreting any row.
    // A row's payload can only be skipped once its boundaries are known.
    let mut stored_broker_id = None;
    let mut rows = None;
    let mut reader = Reader::new(body);
    while let Some(field) = reader.next_field().map_err(value::CodecError::from)? {
        let slot = match field.id {
            layout::Root::BROKER_ID => &mut stored_broker_id,
            layout::Root::SESSIONS => &mut rows,
            _ => continue,
        };
        anyhow::ensure!(
            slot.replace(field.payload).is_none(),
            "duplicate metadata field {}",
            field.id
        );
    }
    let stored_broker_id: String =
        value::decode(stored_broker_id.context("missing broker ID")?, u16::MAX)?;
    anyhow::ensure!(
        stored_broker_id == broker_id,
        "broker session state belongs to another broker"
    );
    let rows: Vec<Binary> = value::decode(rows.context("missing session array")?, u16::MAX)
        .context("invalid session array framing")?;
    let mut sessions = BTreeMap::new();
    for (index, row) in rows.into_iter().enumerate() {
        let record = match decode_session(&row.0) {
            Ok(record) => record,
            Err(error) => {
                tracing::warn!(
                    broker_id,
                    index,
                    error = format_args!("{error:#}"),
                    "skipping invalid stored session"
                );
                continue;
            }
        };
        match sessions.entry(record.session_id.clone()) {
            std::collections::btree_map::Entry::Vacant(slot) => {
                slot.insert(record);
            }
            std::collections::btree_map::Entry::Occupied(slot) => {
                tracing::warn!(
                    broker_id,
                    index,
                    session_id = slot.key(),
                    "skipping duplicate stored session"
                );
            }
        }
    }
    let cleanup_deadlines = sessions
        .values()
        .filter(|record| {
            matches!(
                record.intent,
                Some(ExecCloseCause::CapacityEvicted | ExecCloseCause::Abandoned)
            )
        })
        .map(|record| {
            (
                record.session_id.clone(),
                crate::exec_transcripts::cleanup_deadline(),
            )
        })
        .collect();
    Ok(StoreFile {
        checkpoint: checkpoint::Checkpoint::default(),
        inserting: BTreeSet::new(),
        cleanup_deadlines,
        broker_id: stored_broker_id,
        next_use_order: sessions
            .values()
            .map(|record| record.last_used_order)
            .max()
            .unwrap_or(0),
        sessions,
    })
}
fn persist_file(path: &std::path::Path, file: &StoreFile) -> anyhow::Result<()> {
    let bytes = encode_store(file)?;
    remote_exec_host::state_lock::write_atomic(path, &bytes).context("persisting broker exec state")
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::id_tlv::store::Record;
    use remote_exec_proto::wire_contract::{ProcessExit, SourceOutcome, SourceTerminal};
    pub(super) async fn store() -> (tempfile::TempDir, SessionStore, SessionRecord) {
        let dir = tempfile::tempdir().unwrap();
        let store =
            SessionStore::load_unlocked_for_test(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
                .await
                .unwrap();
        let record = store
            .insert_new(
                "target".into(),
                "daemon".into(),
                "private".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        (dir, store, record)
    }
    pub(super) fn completion() -> BrokerCompletion {
        BrokerCompletion::Captured(SourceTerminal {
            final_offset: 0,
            outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
            wall_time_ms: 12,
        })
    }

    pub(super) struct WritePause {
        entered: tokio::sync::oneshot::Receiver<()>,
        release: std::sync::mpsc::SyncSender<()>,
    }

    impl WritePause {
        pub(super) async fn entered(&mut self) {
            tokio::time::timeout(std::time::Duration::from_secs(5), &mut self.entered)
                .await
                .expect("writer must reach accepted I/O")
                .unwrap();
        }
    }

    impl Drop for WritePause {
        fn drop(&mut self) {
            let _ = self.release.try_send(());
        }
    }

    pub(super) fn pause_next_write(store: &SessionStore) -> WritePause {
        let (entered, received) = tokio::sync::oneshot::channel();
        let (release, wait) = std::sync::mpsc::sync_channel(1);
        let mut hook = store.writer.before_write.lock().unwrap();
        assert!(hook.is_none());
        *hook = Some(Box::new(move || {
            let _ = entered.send(());
            let _ = wait.recv();
        }));
        WritePause {
            entered: received,
            release,
        }
    }

    pub(super) async fn wait_saved(store: &SessionStore) {
        let generation = store.inner.lock().unwrap().checkpoint.generation;
        tokio::time::timeout(std::time::Duration::from_secs(5), async {
            loop {
                if store
                    .writer
                    .wait_for(generation, checkpoint_deadline())
                    .await
                    .is_ok()
                {
                    return;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("writer must retry latest state without another update");
    }

    #[tokio::test]
    async fn public_session_references_resolve_before_use_or_stop() {
        let (_dir, store, template) = store().await;
        store.remove(&template.session_id).await.unwrap();
        let first = "sess_aabbccdd";
        let second = "sess_ddeeff11";
        let longer = "sess_aabbccdd00000000";
        for id in [first, second, longer] {
            store
                .insert_allocated(
                    SessionRecord {
                        session_id: id.into(),
                        ..template.clone()
                    },
                    store.reserve_slot(),
                    checkpoint_deadline(),
                )
                .await
                .unwrap();
        }

        for (reference, id) in [
            (first, first),
            ("aabbccdd", first),
            ("sess_ddee", second),
            ("d", second),
        ] {
            assert_eq!(store.resolve_session(reference).unwrap().session_id, id);
            assert_eq!(
                store
                    .record_for_request(reference, true)
                    .unwrap()
                    .session_id,
                id
            );
        }
        for reference in ["sess_aabb", "aabb", "a"] {
            let error = store.record_for_request(reference, true).unwrap_err();
            assert_eq!(error.code.as_str(), RpcErrorCode::BadRequest.wire_value());
            assert_eq!(
                error.details.get("reason").and_then(ExtensionValue::as_str),
                Some("ambiguous_session_id")
            );
        }
        for reference in ["", "sess_", "unknown"] {
            let error = store.resolve_session(reference).unwrap_err();
            assert_eq!(
                error.code.as_str(),
                RpcErrorCode::UnknownSession.wire_value()
            );
        }
        assert!(store.snapshot("d").is_none());
        assert!(store.request_stop("a").await.is_err());
        assert_eq!(store.intent(first), None);
        assert_eq!(store.intent(longer), None);

        store.remove(longer).await.unwrap();
        for reference in ["sess_aabb", "aabb", "a"] {
            assert_eq!(store.resolve_session(reference).unwrap().session_id, first);
        }
        assert_eq!(
            store.request_stop("sess_ddee").await.unwrap(),
            (second.into(), StopRequestStatus::Accepted)
        );
        assert_eq!(store.intent(second), Some(ExecCloseCause::Stopped));
        assert_eq!(store.intent(first), None);
    }

    #[tokio::test]
    async fn stop_request_is_authoritative_and_distinguishes_terminal_state() {
        let (_dir, store, record) = store().await;
        assert_eq!(
            store.request_stop(&record.session_id).await.unwrap(),
            (record.session_id.clone(), StopRequestStatus::Accepted)
        );
        assert_eq!(
            store.snapshot(&record.session_id).unwrap().intent,
            Some(ExecCloseCause::Stopped)
        );
        assert_eq!(
            store.request_stop(&record.session_id).await.unwrap(),
            (
                record.session_id.clone(),
                StopRequestStatus::AlreadyStopping
            )
        );

        store
            .complete(&record.session_id, 0, completion())
            .await
            .unwrap();
        assert_eq!(
            store.request_stop(&record.session_id).await.unwrap(),
            (record.session_id, StopRequestStatus::AlreadyFinished)
        );
        assert!(store.request_stop("missing").await.is_err());
    }

    async fn flush(store: &SessionStore) {
        store.flush_checkpoint().await.unwrap();
    }

    #[tokio::test]
    async fn load_skips_invalid_sessions_and_keeps_the_first_valid_duplicate() {
        let (dir, store, first) = store().await;
        store.shutdown().await.unwrap();
        let path = dir.path().join(STORE_FILE_NAME);

        let mut last = first.clone();
        last.session_id = "sess_after_invalid_rows".into();
        last.intent = Some(ExecCloseCause::Abandoned);
        last.last_used_order = first.last_used_order + 1;
        let mut missing_result = last.clone();
        missing_result.delivery = SessionDelivery::TerminalDelivered(0);
        let mut excess_delivery = last.clone();
        excess_delivery.delivery = SessionDelivery::Pending(1);
        let mut duplicate = first.clone();
        duplicate.target = "discarded-target".into();
        duplicate.last_used_order = last.last_used_order + 100;
        let encode = |record| Binary(session_view(record).encode().unwrap());
        let rows = vec![
            encode(&first),
            Binary(vec![0xff]),
            encode(&missing_result),
            encode(&duplicate),
            encode(&excess_delivery),
            encode(&last),
        ];
        let mut root = Record::default();
        root.set(layout::Root::BROKER_ID, &"broker-a".to_owned())
            .unwrap();
        root.set(layout::Root::SESSIONS, &rows).unwrap();
        let bytes =
            store::encode_file(STORE_MAGIC, STORE_MAJOR, 0, &root.encode().unwrap()).unwrap();
        std::fs::write(&path, &bytes).unwrap();

        let loaded = SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        let restored_first = loaded.snapshot(&first.session_id).unwrap();
        assert_eq!(restored_first.target, first.target);
        let restored_last = loaded.snapshot(&last.session_id).unwrap();
        assert_eq!(restored_last.delivery, SessionDelivery::Pending(0));
        assert_eq!(restored_last.intent, last.intent);
        {
            let file = loaded.inner.lock().unwrap();
            assert_eq!(file.sessions.len(), 2);
            assert_eq!(file.next_use_order, last.last_used_order);
            assert!(file.cleanup_deadlines.contains_key(&last.session_id));
        }
        assert_eq!(std::fs::read(&path).unwrap(), bytes);

        loaded
            .set_intent(&first.session_id, ExecCloseCause::Stopped)
            .await
            .unwrap();
        let (_, saved) = layout::Root::decode_file(&std::fs::read(&path).unwrap()).unwrap();
        assert_eq!(saved.sessions.len(), 2);
    }

    #[tokio::test]
    async fn records_and_zero_byte_terminal_delivery_round_trip() {
        let (dir, store, record) = store().await;
        store
            .complete(&record.session_id, 0, completion())
            .await
            .unwrap();
        store.publish_delivered(&record.session_id, 0, true);
        flush(&store).await;
        let loaded =
            SessionStore::load_unlocked_for_test(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
                .await
                .unwrap();
        let restored = loaded.snapshot(&record.session_id).unwrap();
        assert_eq!(restored.delivery, SessionDelivery::TerminalDelivered(0));
        assert_eq!(restored.completion, Some(completion()));
    }
    #[tokio::test]
    async fn daemon_endpoint_semantics_remain_in_the_runtime_adapter() {
        let (_dir, store, mut record) = store().await;
        record.transcript_endpoint = TranscriptEndpoint::Daemon {
            daemon_id: "00000000-0000-4000-8000-0000000000a1".into(),
        };
        let bytes = session_view(&record).encode().unwrap();
        let restored = decode_session(&bytes).unwrap();
        assert_eq!(restored.transcript_endpoint, record.transcript_endpoint);
        let mut fields = Record::decode(&bytes).unwrap();
        fields.remove(layout::Session::ENDPOINT_DAEMON_ID);
        let error = decode_session(&fields.encode().unwrap()).unwrap_err();
        assert!(error.to_string().contains("no daemon ID"));
        // The declaration remains a flat optional field. The endpoint kind
        // controls its semantic requirement in this adapter, without a DSL.
        assert!(layout::Session::decode(&fields.encode().unwrap()).is_ok());
        store.shutdown().await.unwrap();
    }
    #[tokio::test]
    async fn shutdown_saves_coalesced_progress_without_waiting_for_the_checkpoint_timer() {
        let (dir, store, record) = store().await;
        for through in 1..=1000 {
            store.capture(&record.session_id, through);
            store.publish_delivered(&record.session_id, through / 2, false);
        }
        store.shutdown().await.unwrap();
        let loaded =
            SessionStore::load_unlocked_for_test(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
                .await
                .unwrap();
        let restored = loaded.snapshot(&record.session_id).unwrap();
        assert_eq!(restored.captured_through, 1000);
        assert_eq!(restored.delivery, SessionDelivery::Pending(500));
    }

    #[tokio::test]
    async fn cleanup_remains_authoritative_and_retries_without_another_mutation() {
        let (dir, store, record) = store().await;
        let path = dir.path().join(STORE_FILE_NAME);
        let saved = dir.path().join("saved-state");
        std::fs::rename(&path, &saved).unwrap();
        std::fs::create_dir(&path).unwrap();

        store.abandon_start(&record.session_id).await;
        assert_eq!(
            store.intent(&record.session_id),
            Some(ExecCloseCause::Abandoned)
        );
        store
            .complete_cleanup(&record.session_id, completion())
            .await;
        assert_eq!(store.completion(&record.session_id), Some(completion()));
        store.remove_after_cleanup(&record.session_id).await;
        assert!(store.snapshot(&record.session_id).is_none());
        // Wait for an actual failed attempt, not a guessed scheduling delay.
        assert!(store.flush_checkpoint().await.is_err());
        std::fs::remove_dir(&path).unwrap();
        std::fs::rename(&saved, &path).unwrap();
        wait_saved(&store).await;
        let reloaded = SessionStore::load_unlocked_for_test(path, "broker-a", 64)
            .await
            .unwrap();
        assert!(reloaded.snapshot(&record.session_id).is_none());
        store.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn failed_background_checkpoint_keeps_live_progress_and_recovers_without_restart() {
        let (dir, store, record) = store().await;
        let path = dir.path().join(STORE_FILE_NAME);
        let saved = dir.path().join("saved-state");
        std::fs::rename(&path, &saved).unwrap();
        std::fs::create_dir(&path).unwrap();
        store.capture(&record.session_id, 40);
        store.publish_delivered(&record.session_id, 20, false);
        assert!(store.flush_checkpoint().await.is_err());
        // The background writer has an ordinary path/rename failure. That
        // cannot roll back results already captured and delivered in memory.
        assert!(path.is_dir());
        for through in 41..=1000 {
            store.capture(&record.session_id, through);
            store.publish_delivered(&record.session_id, through / 2, false);
        }
        let live = store.snapshot(&record.session_id).unwrap();
        assert_eq!(live.captured_through, 1000);
        assert_eq!(live.delivery, SessionDelivery::Pending(500));
        std::fs::remove_dir(&path).unwrap();
        std::fs::rename(saved, &path).unwrap();
        tokio::time::timeout(std::time::Duration::from_secs(4), async {
            loop {
                let file = std::fs::read(&path)
                    .ok()
                    .and_then(|bytes| decode_store(&bytes, "broker-a").ok());
                if file
                    .and_then(|file| file.sessions.get(&record.session_id).cloned())
                    .is_some_and(|record| {
                        record.captured_through == 1000
                            && record.delivery == SessionDelivery::Pending(500)
                    })
                {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(20)).await;
            }
        })
        .await
        .expect("checkpoint must retry the latest snapshot after recovery");
        store.shutdown().await.unwrap();
    }
    #[tokio::test]
    async fn use_is_immediate_in_memory_and_checkpointed_without_waiting_for_the_writer() {
        let (dir, store, record) = store().await;
        let path = dir.path().join(STORE_FILE_NAME);
        let before = std::fs::read(&path).unwrap();
        for _ in 0..100 {
            store.record_use(&record.session_id);
        }
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        assert!(order > record.last_used_order);
        assert_eq!(std::fs::read(&path).unwrap(), before);
        store.shutdown().await.unwrap();
        let loaded = SessionStore::load_unlocked_for_test(path, "broker-a", 64)
            .await
            .unwrap();
        assert_eq!(
            loaded.snapshot(&record.session_id).unwrap().last_used_order,
            order
        );
    }
    #[tokio::test]
    async fn capture_and_lru_are_memory_only_until_delivery_or_structural_checkpoint() {
        let (_dir, store, record) = store().await;
        let before = std::fs::read(store.path.as_ref()).unwrap();
        let mut changes = store.subscribe();
        store.capture(&record.session_id, 42);
        assert!(changes.has_changed().unwrap());
        changes.borrow_and_update();
        store.capture(&record.session_id, 42);
        store.capture(&record.session_id, 1);
        store.capture("unknown", 99);
        assert!(!changes.has_changed().unwrap());
        for _ in 0..10 {
            store.record_use(&record.session_id);
        }
        assert!(!store.inner.lock().unwrap().checkpoint.is_scheduled());
        assert_eq!(std::fs::read(store.path.as_ref()).unwrap(), before);
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        store.publish_delivered(&record.session_id, 0, false);
        store.publish_delivered("unknown", 1, false);
        assert!(!store.inner.lock().unwrap().checkpoint.is_scheduled());
        store.publish_delivered(&record.session_id, 21, false);
        assert!(store.inner.lock().unwrap().checkpoint.is_scheduled());
        store.shutdown().await.unwrap();
        let restored =
            SessionStore::load_unlocked_for_test(store.path.as_ref().clone(), "broker-a", 64)
                .await
                .unwrap();
        let record = restored.snapshot(&record.session_id).unwrap();
        assert_eq!(record.captured_through, 42);
        assert_eq!(record.delivery, SessionDelivery::Pending(21));
        assert_eq!(record.last_used_order, order);
    }

    #[tokio::test]
    async fn no_op_structural_updates_do_not_need_a_writable_store() {
        let (_dir, store, record) = store().await;
        store
            .complete(&record.session_id, 0, completion())
            .await
            .unwrap();
        store
            .set_intent(&record.session_id, ExecCloseCause::Abandoned)
            .await
            .unwrap();
        std::fs::remove_file(store.path.as_ref()).unwrap();
        std::fs::create_dir(store.path.as_ref()).unwrap();
        store
            .complete(&record.session_id, 0, completion())
            .await
            .unwrap();
        store.complete("unknown", 0, completion()).await.unwrap();
        store
            .set_intent(&record.session_id, ExecCloseCause::CapacityEvicted)
            .await
            .unwrap();
        store
            .set_intent("unknown", ExecCloseCause::Abandoned)
            .await
            .unwrap();
        store.remove("unknown").await.unwrap();
        assert_eq!(
            store.snapshot(&record.session_id).unwrap().intent,
            Some(ExecCloseCause::Abandoned)
        );
    }

    #[tokio::test]
    async fn legacy_sequence_is_discarded_and_current_records_rebuild_the_order() {
        let (_dir, store, record) = store().await;
        let path = store.path.as_ref().clone();
        let bytes = std::fs::read(&path).unwrap();
        let (_, body) = store::decode_file(&bytes, STORE_MAGIC, STORE_MAJOR).unwrap();
        let mut root = Record::decode(body).unwrap();
        root.set(3, &u64::MAX).unwrap();
        root.set_raw(900, vec![1, 2, 3]);
        std::fs::write(
            &path,
            store::encode_file(STORE_MAGIC, STORE_MAJOR, 0, &root.encode().unwrap()).unwrap(),
        )
        .unwrap();
        let restored = SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        assert_eq!(
            restored.inner.lock().unwrap().next_use_order,
            record.last_used_order
        );
        restored.record_use(&record.session_id);
        assert_eq!(
            restored
                .snapshot(&record.session_id)
                .unwrap()
                .last_used_order,
            record.last_used_order + 1
        );
        restored.shutdown().await.unwrap();
        let bytes = std::fs::read(path).unwrap();
        let (_, body) = store::decode_file(&bytes, STORE_MAGIC, STORE_MAJOR).unwrap();
        let root = Record::decode(body).unwrap();
        assert!(root.optional::<u64>(3).unwrap().is_none());
        assert!(root.optional::<Binary>(900).unwrap().is_none());
    }

    #[tokio::test]
    async fn one_immutable_result_survives_intent_and_conflicting_commit() {
        let (_dir, store, record) = store().await;
        store
            .complete(&record.session_id, 0, completion())
            .await
            .unwrap();
        store
            .set_intent(&record.session_id, ExecCloseCause::Abandoned)
            .await
            .unwrap();
        let other =
            BrokerCompletion::SourceLost(remote_exec_proto::wire_contract::ExecSourceLost {
                reason: remote_exec_proto::wire_contract::ExecLossReason::SourceGone,
                error: None,
                known_terminal: None,
            });
        assert!(store.complete(&record.session_id, 0, other).await.is_err());
        let record = store.snapshot(&record.session_id).unwrap();
        assert_eq!(record.completion, Some(completion()));
        assert_eq!(record.intent, Some(ExecCloseCause::Abandoned));
    }
    #[tokio::test]
    async fn write_completion_never_overwrites_concurrent_authority_updates() {
        let (_dir, store, record) = store().await;
        let mut gate = pause_next_write(&store);
        let persisting = store.set_intent(&record.session_id, ExecCloseCause::Abandoned);
        tokio::pin!(persisting);
        assert!(futures_util::FutureExt::now_or_never(persisting.as_mut()).is_none());
        gate.entered().await;
        store.record_use(&record.session_id);
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        store.capture(&record.session_id, 42);
        store.publish_delivered(&record.session_id, 21, false);
        // Include a different structural field, not a progress-field whitelist.
        let completion = BrokerCompletion::Captured(SourceTerminal {
            final_offset: 42,
            outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
            wall_time_ms: 12,
        });
        let finish = store.complete(&record.session_id, 42, completion.clone());
        tokio::pin!(finish);
        assert!(futures_util::FutureExt::now_or_never(finish.as_mut()).is_none());
        drop(gate);
        persisting.await.unwrap();
        finish.await.unwrap();
        let snapshot = store.snapshot(&record.session_id).unwrap();
        assert_eq!(snapshot.last_used_order, order);
        assert_eq!(store.inner.lock().unwrap().next_use_order, order);
        assert_eq!(snapshot.captured_through, 42);
        assert_eq!(snapshot.delivery, SessionDelivery::Pending(21));
        assert_eq!(snapshot.completion, Some(completion.clone()));
        store.shutdown().await.unwrap();
        let file = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
        assert_eq!(
            file.sessions[&record.session_id].completion,
            Some(completion)
        );
        assert_eq!(
            file.sessions[&record.session_id].delivery,
            SessionDelivery::Pending(21)
        );
    }
    #[tokio::test]
    async fn candidate_claim_is_single_and_prefers_completed_history() {
        let (_dir, store, first) = store().await;
        let second = store
            .insert_new(
                "target".into(),
                "daemon".into(),
                "second".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        store
            .complete(&second.session_id, 0, completion())
            .await
            .unwrap();
        let cancel = tokio_util::sync::CancellationToken::new();
        assert_eq!(
            store
                .claim_eviction(&cancel)
                .await
                .unwrap()
                .unwrap()
                .session_id,
            second.session_id
        );
        assert_eq!(
            store
                .claim_eviction(&cancel)
                .await
                .unwrap()
                .unwrap()
                .session_id,
            first.session_id
        );
        // A no-op claim must succeed even when a new file write would fail.
        std::fs::remove_file(store.path.as_ref()).unwrap();
        std::fs::create_dir(store.path.as_ref()).unwrap();
        assert!(store.claim_eviction(&cancel).await.unwrap().is_none());
    }
    #[tokio::test]
    async fn capacity_reservations_return_on_drop_and_commit() {
        let (_dir, store, _record) = store().await;
        let reservation = store.reserve_slot();
        assert_eq!(store.pending_count(), 1);
        drop(reservation);
        assert_eq!(store.pending_count(), 0);
        store.reserve_slot().commit();
        assert_eq!(store.pending_count(), 0);
    }
    #[tokio::test]
    async fn wrong_principal_and_corrupt_store_fail_closed() {
        let (dir, store, _record) = store().await;
        assert!(
            SessionStore::load_unlocked_for_test(store.path.as_ref().clone(), "other-broker", 64)
                .await
                .is_err()
        );
        tokio::fs::write(dir.path().join("bad"), b"{bad")
            .await
            .unwrap();
        assert!(
            SessionStore::load_unlocked_for_test(dir.path().join("bad"), "broker-a", 64)
                .await
                .is_err()
        );
    }
    #[tokio::test]
    async fn legacy_metadata_is_rejected_before_its_records_are_deserialized() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join(STORE_FILE_NAME);
        let legacy = br#"{"version":1,"broker_id":"broker-a","sessions":{"old":{"finished":true,"terminal_exit":0,"delivered_offset":0}},"next_use_order":1}"#;
        tokio::fs::write(&path, legacy).await.unwrap();
        let error = match SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64).await {
            Ok(_) => panic!("legacy metadata must require explicit migration"),
            Err(error) => error,
        };
        assert!(format!("{error:#}").contains("unsupported private metadata format"));
        assert!(format!("{error:#}").contains("explicit migration"));
        assert_eq!(tokio::fs::read(path).await.unwrap(), legacy);
    }
    #[tokio::test]
    async fn checkpoint_preserves_known_session_facts_and_discards_unknown_fields() {
        let (_dir, store, record) = store().await;
        let completion = BrokerCompletion::Captured(SourceTerminal {
            final_offset: 9,
            outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
            wall_time_ms: 12,
        });
        store
            .complete(&record.session_id, 9, completion.clone())
            .await
            .unwrap();
        store
            .set_delivered_offset(&record.session_id, 4)
            .await
            .unwrap();
        store.shutdown().await.unwrap();
        let path = store.path.as_ref().clone();
        let bytes = std::fs::read(&path).unwrap();
        let (_, body) = store::decode_file(&bytes, STORE_MAGIC, STORE_MAJOR).unwrap();
        let mut root = Record::decode(body).unwrap();
        let mut records: Vec<Binary> = root.required(2).unwrap();
        let mut saved = Record::decode(&records[0].0).unwrap();
        let mut result = Record::decode(&saved.required::<Binary>(8).unwrap().0).unwrap();
        let mut terminal = Record::decode(&result.required::<Binary>(1).unwrap().0).unwrap();
        let future = vec![0, 255, 128, 7];
        terminal.set_raw(901, future.clone());
        result.set_raw(1, terminal.encode().unwrap());
        let result_bytes = result.encode().unwrap();
        saved.set_raw(8, result_bytes.clone());
        // Recreate an older store containing the removed command field without
        // teaching the passive codec about this runtime-specific cleanup.
        saved
            .set(6, &"private original command".to_owned())
            .unwrap();
        saved.set_raw(902, future.clone());
        records[0] = Binary(saved.encode().unwrap());
        root.set_raw(2, value::encode(&records, 0).unwrap());
        root.set_raw(903, future.clone());
        std::fs::write(
            &path,
            store::encode_file(STORE_MAGIC, STORE_MAJOR, 7, &root.encode().unwrap()).unwrap(),
        )
        .unwrap();
        let restored = SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        let snapshot = restored.snapshot(&record.session_id).unwrap();
        assert_eq!(snapshot.captured_through, 9);
        assert_eq!(snapshot.delivery, SessionDelivery::Pending(4));
        assert_eq!(snapshot.completion, Some(completion.clone()));
        restored
            .set_intent(&record.session_id, ExecCloseCause::Abandoned)
            .await
            .unwrap();
        restored.publish_delivered(&record.session_id, 9, true);
        restored.shutdown().await.unwrap();
        let bytes = std::fs::read(&path).unwrap();
        let (minor, body) = store::decode_file(&bytes, STORE_MAGIC, STORE_MAJOR).unwrap();
        assert_eq!(minor, layout::CURRENT_MINOR);
        let root = Record::decode(body).unwrap();
        assert!(root.optional::<Binary>(903).unwrap().is_none());
        let records: Vec<Binary> = root.required(2).unwrap();
        let saved = Record::decode(&records[0].0).unwrap();
        assert!(saved.optional::<Binary>(6).unwrap().is_none());
        assert!(saved.optional::<Binary>(902).unwrap().is_none());
        assert_eq!(saved.required::<BrokerCompletion>(8).unwrap(), completion);
        let reloaded = SessionStore::load_unlocked_for_test(path, "broker-a", 64)
            .await
            .unwrap();
        let snapshot = reloaded.snapshot(&record.session_id).unwrap();
        assert_eq!(snapshot.target, record.target);
        assert_eq!(snapshot.daemon_id, record.daemon_id);
        assert_eq!(snapshot.daemon_session_id, record.daemon_session_id);
        assert_eq!(snapshot.daemon_instance_id, record.daemon_instance_id);
        assert_eq!(snapshot.transcript_endpoint, record.transcript_endpoint);
        assert_eq!(snapshot.captured_through, 9);
        assert_eq!(snapshot.completion, Some(completion));
        assert_eq!(snapshot.delivery, SessionDelivery::TerminalDelivered(9));
        assert_eq!(snapshot.intent, Some(ExecCloseCause::Abandoned));
    }

    #[tokio::test]
    async fn unknown_major_and_legacy_sibling_are_rejected_without_writes() {
        let (dir, store, _) = store().await;
        let path = store.path.as_ref().clone();
        let mut bytes = std::fs::read(&path).unwrap();
        bytes[8..10].copy_from_slice(&1u16.to_le_bytes());
        std::fs::write(&path, &bytes).unwrap();
        let error = SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64)
            .await
            .err()
            .unwrap();
        assert!(format!("{error:#}").contains("major 1"));
        assert_eq!(std::fs::read(&path).unwrap(), bytes);
        let path = dir.path().join("legacy.tlv");
        std::fs::write(path.with_extension("json"), b"{}").unwrap();
        assert!(
            SessionStore::load_unlocked_for_test(path.clone(), "broker-a", 64)
                .await
                .is_err()
        );
        assert!(!path.exists());
    }

    #[test]
    fn malformed_persistent_array_lengths_and_missing_fields_are_rejected() {
        let record = Record::default();
        assert!(decode_session(&record.encode().unwrap()).is_err());
        // Arrays are length-delimited and bounded by their enclosing field.
        let mut root = Record::default();
        root.set(1, &"broker-a".to_owned()).unwrap();
        root.set_raw(2, vec![0xff, 0xff, 0x7f]);
        root.set(3, &0u64).unwrap();
        let bytes =
            store::encode_file(STORE_MAGIC, STORE_MAJOR, 0, &root.encode().unwrap()).unwrap();
        assert!(decode_store(&bytes, "broker-a").is_err());
    }
    #[tokio::test]
    async fn concurrent_mutations_and_delivery_remain_monotonic() {
        let (_dir, store, record) = store().await;
        let mut jobs = Vec::new();
        for offset in 0..16 {
            let store = store.clone();
            let id = record.session_id.clone();
            jobs.push(tokio::spawn(async move {
                store.publish_delivered(&id, offset, false);
                store.record_use(&id);
            }));
        }
        for job in jobs {
            job.await.unwrap();
        }
        assert_eq!(
            store.snapshot(&record.session_id).unwrap().delivery,
            SessionDelivery::Pending(15)
        );
    }
}
