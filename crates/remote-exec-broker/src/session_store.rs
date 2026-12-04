//! The broker's authority for captured results, caller delivery, and close intent.
use anyhow::Context;
use remote_exec_proto::error::Error;
use remote_exec_proto::generated::store_layouts::broker_sessions::{
    self as layout, DeliveryKind, EndpointKind,
};
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::id_tlv::store::{self, Record};
#[cfg(test)]
use remote_exec_proto::id_tlv::value::{self, Binary};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    BrokerCompletion, ExecCloseCause, ExecReleaseMode, SourceOutcome, SourceTerminal,
};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::ops::Bound::{Included, Unbounded};
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use tokio::sync::{Mutex, Notify, watch};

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
    pub daemon_id: String,
    pub daemon_session_id: String,
    pub daemon_instance_id: String,
    pub captured_through: u64,
    pub completion: Option<BrokerCompletion>,
    pub delivery: SessionDelivery,
    pub intent: Option<ExecCloseCause>,
    pub last_used_order: u64,
    pub transcript_endpoint: TranscriptEndpoint,
    #[serde(skip)]
    pub(crate) persistent_fields: Record,
}

impl SessionRecord {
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
    schema_minor: u16,
    persistent_fields: Record,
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
    path: Arc<PathBuf>,
    capacity: usize,
    pending: Arc<AtomicUsize>,
    capacity_changed: Arc<Notify>,
    changed: Arc<watch::Sender<u64>>,
    persistence: Arc<Mutex<()>>,
    delivery: Arc<DeliveryUpdates>,
}
#[derive(Default)]
struct DeliveryUpdates {
    notify: Arc<Notify>,
    task: StdMutex<Option<tokio::task::JoinHandle<()>>>,
    cancel: tokio_util::sync::CancellationToken,
}
impl Drop for DeliveryUpdates {
    fn drop(&mut self) {
        if let Some(task) = self
            .task
            .get_mut()
            .unwrap_or_else(|p| p.into_inner())
            .take()
        {
            task.abort();
        }
    }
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
    fn from_file(path: PathBuf, file: StoreFile, capacity: usize) -> Self {
        Self {
            inner: Arc::new(StdMutex::new(file)),
            path: Arc::new(path),
            capacity,
            pending: Arc::new(AtomicUsize::new(0)),
            capacity_changed: Arc::new(Notify::new()),
            changed: Arc::new(watch::channel(0).0),
            persistence: Arc::new(Mutex::new(())),
            delivery: Arc::new(DeliveryUpdates::default()),
        }
    }
    pub async fn load(path: PathBuf, broker_id: &str, capacity: usize) -> anyhow::Result<Self> {
        anyhow::ensure!(
            capacity > 0,
            "session mapping capacity must be greater than zero"
        );
        let read_path = path.clone();
        let bytes = tokio::task::spawn_blocking(move || store::read_file(&read_path)).await?;
        let file = match bytes {
            Ok(bytes) => {
                let file = decode_store(&bytes).with_context(|| {
                    format!("parsing broker session state `{}`", path.display())
                })?;
                anyhow::ensure!(
                    file.broker_id == broker_id,
                    "broker session state belongs to another broker"
                );
                for record in file.sessions.values() {
                    record.validate().with_context(|| {
                        format!(
                            "invalid session `{}` in `{}`",
                            record.session_id,
                            path.display()
                        )
                    })?;
                }
                file
            }
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                // A renamed store must never silently discard pre-migration state.
                let legacy = path.with_extension("json");
                anyhow::ensure!(
                    !legacy.exists(),
                    "unsupported broker session state format in `{}`; existing records require explicit migration",
                    legacy.display()
                );
                StoreFile {
                    schema_minor: layout::CURRENT_MINOR,
                    persistent_fields: Record::default(),
                    broker_id: broker_id.into(),
                    sessions: BTreeMap::new(),
                    next_use_order: 0,
                    cleanup_deadlines: BTreeMap::new(),
                }
            }
            Err(error) => return Err(error.into()),
        };
        Ok(Self::from_file(path, file, capacity))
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
    pub fn pending_count(&self) -> usize {
        self.pending.load(Ordering::Acquire)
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
    // Durable mutations are serialized, but never hold the memory authority lock
    // across disk I/O. Concurrent caller delivery is merged, not overwritten.
    async fn update<T>(
        &self,
        mutate: impl Fn(&mut StoreFile) -> anyhow::Result<T>,
    ) -> anyhow::Result<T> {
        self.update_if_changed(|file| mutate(file).map(|result| (result, true)))
            .await
    }
    async fn update_if_changed<T>(
        &self,
        mutate: impl Fn(&mut StoreFile) -> anyhow::Result<(T, bool)>,
    ) -> anyhow::Result<T> {
        let _writer = self.persistence.lock().await;
        let mut candidate = self.inner.lock().unwrap_or_else(|p| p.into_inner()).clone();
        let (result, changed) = mutate(&mut candidate)?;
        if !changed {
            return Ok(result);
        }
        let path = self.path.clone();
        let mut candidate = tokio::task::spawn_blocking(move || {
            persist_file(&path, &candidate)?;
            Ok::<_, anyhow::Error>(candidate)
        })
        .await??;
        let mut authority = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        candidate.next_use_order = candidate.next_use_order.max(authority.next_use_order);
        for (id, record) in &mut candidate.sessions {
            if let Some(current) = authority.sessions.get(id) {
                record.last_used_order = record.last_used_order.max(current.last_used_order);
                if current.delivery.through_offset() > record.delivery.through_offset()
                    || current.delivery.terminal_delivered()
                {
                    record.delivery = current.delivery.clone();
                }
                record.captured_through = record.captured_through.max(current.captured_through);
            }
        }
        *authority = candidate;
        drop(authority);
        self.notify();
        Ok(result)
    }
    /// Cleanup remains authoritative when its single checkpoint fails.
    async fn update_cleanup<T>(&self, mutate: impl FnOnce(&mut StoreFile) -> (T, bool)) -> T {
        let _writer = self.persistence.lock().await;
        let (result, snapshot) = {
            let mut authority = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            let (result, changed) = mutate(&mut authority);
            if !changed {
                return result;
            }
            (result, authority.clone())
        };
        self.notify();
        let path = self.path.clone();
        if let Err(error) = tokio::task::spawn_blocking(move || persist_file(&path, &snapshot))
            .await
            .context("exec cleanup checkpoint worker failed")
            .and_then(|result| result)
        {
            tracing::warn!(%error, "could not checkpoint exec cleanup");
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
        })
        .await;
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
        })
        .await;
    }

    pub(crate) async fn remove_after_cleanup(&self, id: &str) {
        self.update_cleanup(|file| {
            file.cleanup_deadlines.remove(id);
            if file.sessions.remove(id).is_none() {
                return ((), false);
            }
            self.capacity_changed.notify_waiters();
            ((), true)
        })
        .await;
    }

    pub(crate) async fn insert_allocated(
        &self,
        record: SessionRecord,
    ) -> anyhow::Result<SessionRecord> {
        self.update(|file| {
            anyhow::ensure!(
                !file.sessions.contains_key(&record.session_id),
                "public session id already exists"
            );
            let mut record = record.clone();
            file.next_use_order = file.next_use_order.saturating_add(1);
            record.last_used_order = file.next_use_order;
            file.sessions
                .insert(record.session_id.clone(), record.clone());
            Ok(record)
        })
        .await
    }
    pub(crate) fn capture(&self, id: &str, through: u64) {
        let changed = {
            let mut file = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            if let Some(record) = file.sessions.get_mut(id) {
                if through > record.captured_through {
                    record.captured_through = through;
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
    pub(crate) async fn rebind_target(&self, id: &str, target: &str) -> anyhow::Result<()> {
        self.update_if_changed(|file| {
            let Some(record) = file.sessions.get_mut(id) else {
                return Ok(((), false));
            };
            if record.target == target {
                return Ok(((), false));
            }
            record.target = target.to_owned();
            Ok(((), true))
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
                    true
                }
            } else {
                false
            }
        };
        if changed {
            self.notify();
            self.schedule_persist();
        }
    }
    fn schedule_persist(&self) {
        let mut task = self.delivery.task.lock().unwrap_or_else(|p| p.into_inner());
        if self.delivery.cancel.is_cancelled() {
            return;
        }
        if task.is_none() {
            let delivery = Arc::downgrade(&self.delivery);
            let inner = self.inner.clone();
            let path = self.path.clone();
            let persistence = self.persistence.clone();
            let notify = self.delivery.notify.clone();
            let cancel = self.delivery.cancel.clone();
            *task = Some(tokio::spawn(async move {
                let mut diagnostics = remote_exec_util::reconnect_log::ReconnectLog::new(1);
                loop {
                    tokio::select! {
                        biased;
                        _ = cancel.cancelled() => return,
                        _ = notify.notified() => {},
                    }
                    if delivery.upgrade().is_none() {
                        return;
                    }
                    // Recoverable cursors are checkpointed together. This wait
                    // never delays transcript writes, output delivery or ACKs.
                    tokio::select! {
                        biased;
                        _ = cancel.cancelled() => return,
                        _ = tokio::time::sleep(std::time::Duration::from_secs(1)) => {},
                    }
                    let mut retry_delay = std::time::Duration::from_millis(250);
                    loop {
                        let _writer = persistence.lock().await;
                        let candidate = inner.lock().unwrap_or_else(|p| p.into_inner()).clone();
                        let file = path.clone();
                        let result =
                            tokio::task::spawn_blocking(move || persist_file(&file, &candidate))
                                .await
                                .map_err(|error| {
                                    anyhow::Error::new(error)
                                        .context("exec checkpoint worker failed")
                                })
                                .and_then(|result| result);
                        match result {
                            Ok(()) => {
                                let recovered = diagnostics.connected(0);
                                if recovered.recovered {
                                    tracing::info!(path = %path.display(), suppressed = recovered.suppressed_attempts,
                                        "exec session checkpoint recovered");
                                }
                                break;
                            }
                            Err(error) => {
                                let reason = format!("{error:#}");
                                let report = diagnostics.failed(0, reason.clone(), false);
                                if report.visible {
                                    tracing::warn!(path = %path.display(), cause = %reason, suppressed = report.suppressed_attempts,
                                        "exec session checkpoint failed; retrying");
                                }
                            }
                        }
                        drop(_writer);
                        tokio::select! {
                            _ = cancel.cancelled() => return,
                            _ = tokio::time::sleep(retry_delay) => {},
                        }
                        retry_delay = (retry_delay * 2).min(std::time::Duration::from_secs(5));
                    }
                }
            }));
        }
        self.delivery.notify.notify_one();
    }

    pub(crate) async fn shutdown(&self) -> anyhow::Result<()> {
        let task = {
            let mut task = self.delivery.task.lock().unwrap_or_else(|p| p.into_inner());
            self.delivery.cancel.cancel();
            task.take()
        };
        if let Some(task) = task {
            task.await?;
        }
        let _writer = self.persistence.lock().await;
        let candidate = self.inner.lock().unwrap_or_else(|p| p.into_inner()).clone();
        let path = self.path.clone();
        tokio::task::spawn_blocking(move || persist_file(&path, &candidate)).await??;
        Ok(())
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
                .filter(|record| record.intent.is_none())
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
        .await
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
    pub(crate) async fn records_for_daemon_instance(
        &self,
        daemon: &str,
        instance: &str,
    ) -> Vec<SessionRecord> {
        self.inner
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .sessions
            .values()
            .filter(|record| {
                record.completion.is_none()
                    && record.daemon_id == daemon
                    && record.daemon_instance_id == instance
            })
            .cloned()
            .collect()
    }
    #[cfg(test)]
    pub async fn set_delivered_offset(&self, id: &str, offset: u64) -> anyhow::Result<()> {
        self.publish_delivered(id, offset, false);
        let _writer = self.persistence.lock().await;
        let candidate = self.inner.lock().unwrap().clone();
        persist_file(&self.path, &candidate)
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
        self.insert_allocated(SessionRecord {
            session_id: remote_exec_host::ids::new_public_session_id(),
            target,
            daemon_id,
            daemon_session_id,
            daemon_instance_id,
            captured_through: 0,
            completion: None,
            delivery: SessionDelivery::Pending(0),
            intent: None,
            last_used_order: 0,
            transcript_endpoint,
            persistent_fields: Record::default(),
        })
        .await
    }
}
// These adapters own the runtime semantics; the generated layout owns field
// assignments, presence, enum encoding and unknown/raw preservation.
fn session_view(session: &SessionRecord) -> layout::SessionRef<'_> {
    let (endpoint_kind, endpoint_daemon_id) = match &session.transcript_endpoint {
        TranscriptEndpoint::EmbeddedLocal => (EndpointKind::EmbeddedLocal, None),
        TranscriptEndpoint::Daemon { daemon_id } => (EndpointKind::Daemon, Some(daemon_id)),
    };
    layout::SessionRef {
        session_id: &session.session_id,
        target: &session.target,
        daemon_id: &session.daemon_id,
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
        persistent_fields: &session.persistent_fields,
    }
}
fn restore_session(mut session: layout::Session) -> std::io::Result<SessionRecord> {
    // Previous broker stores retained original command text in field 6. The
    // passive codec preserves unknown fields; this runtime no longer owns or
    // writes that obsolete metadata, including after a progress checkpoint.
    session.persistent_fields.remove(6);
    let delivery = match session.delivery_kind {
        DeliveryKind::Pending => SessionDelivery::Pending(session.delivered_through),
        DeliveryKind::TerminalDelivered => {
            SessionDelivery::TerminalDelivered(session.delivered_through)
        }
    };
    let transcript_endpoint = match session.endpoint_kind {
        EndpointKind::EmbeddedLocal => TranscriptEndpoint::EmbeddedLocal,
        EndpointKind::Daemon => TranscriptEndpoint::Daemon {
            daemon_id: session.endpoint_daemon_id.ok_or_else(|| {
                std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "daemon transcript endpoint has no daemon ID",
                )
            })?,
        },
    };
    Ok(SessionRecord {
        session_id: session.session_id,
        target: session.target,
        daemon_id: session.daemon_id,
        daemon_session_id: session.daemon_session_id,
        daemon_instance_id: session.daemon_instance_id,
        captured_through: session.captured_through,
        completion: session.completion,
        delivery,
        intent: session.intent,
        last_used_order: session.last_used_order,
        transcript_endpoint,
        persistent_fields: session.persistent_fields,
    })
}
#[cfg(test)]
fn decode_session(bytes: &[u8]) -> std::io::Result<SessionRecord> {
    restore_session(layout::Session::decode(bytes)?)
}
fn encode_store(file: &StoreFile) -> std::io::Result<Vec<u8>> {
    let sessions = file.sessions.values().map(session_view).collect::<Vec<_>>();
    layout::RootRef {
        broker_id: &file.broker_id,
        sessions: &sessions,
        persistent_fields: &file.persistent_fields,
    }
    .encode_file(file.schema_minor)
}
fn decode_store(bytes: &[u8]) -> std::io::Result<StoreFile> {
    let (schema_minor, mut root) = layout::Root::decode_file(bytes)?;
    // Field 3 held a counter derivable from the records. Do not keep writing
    // its legacy value as an unknown field after rebuilding the runtime order.
    root.persistent_fields.remove(3);
    let mut sessions = BTreeMap::new();
    for record in root.sessions {
        let session = restore_session(record)?;
        if sessions
            .insert(session.session_id.clone(), session)
            .is_some()
        {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidData,
                "duplicate private session ID",
            ));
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
        cleanup_deadlines,
        schema_minor,
        broker_id: root.broker_id,
        next_use_order: sessions
            .values()
            .map(|record| record.last_used_order)
            .max()
            .unwrap_or(0),
        sessions,
        persistent_fields: root.persistent_fields,
    })
}
fn persist_file(path: &std::path::Path, file: &StoreFile) -> anyhow::Result<()> {
    let bytes = encode_store(file)?;
    remote_exec_host::state_lock::write_atomic(path, &bytes).context("persisting broker exec state")
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::wire_contract::{ProcessExit, SourceOutcome, SourceTerminal};
    async fn store() -> (tempfile::TempDir, SessionStore, SessionRecord) {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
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
    fn completion() -> BrokerCompletion {
        BrokerCompletion::Captured(SourceTerminal {
            final_offset: 0,
            outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
            wall_time_ms: 12,
        })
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
                .insert_allocated(SessionRecord {
                    session_id: id.into(),
                    ..template.clone()
                })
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
        let _writer = store.persistence.lock().await;
        let snapshot = store.inner.lock().unwrap().clone();
        persist_file(&store.path, &snapshot).unwrap();
    }
    #[tokio::test]
    async fn load_rejects_semantically_invalid_records_without_rewriting_the_file() {
        for invalid in ["terminal_without_result", "delivery_ahead_of_capture"] {
            let (dir, store, record) = store().await;
            let path = dir.path().join(STORE_FILE_NAME);
            let mut file = store.inner.lock().unwrap().clone();
            let entry = file.sessions.get_mut(&record.session_id).unwrap();
            match invalid {
                "terminal_without_result" => entry.delivery = SessionDelivery::TerminalDelivered(0),
                "delivery_ahead_of_capture" => entry.delivery = SessionDelivery::Pending(1),
                _ => entry.session_id = "another-session".into(),
            }
            persist_file(&path, &file).unwrap();
            let before = std::fs::read(&path).unwrap();
            assert!(
                SessionStore::load(path.clone(), "broker-a", 64)
                    .await
                    .is_err(),
                "{invalid}"
            );
            assert_eq!(std::fs::read(&path).unwrap(), before);
        }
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
        let loaded = SessionStore::load(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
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
        let loaded = SessionStore::load(dir.path().join(STORE_FILE_NAME), "broker-a", 64)
            .await
            .unwrap();
        let restored = loaded.snapshot(&record.session_id).unwrap();
        assert_eq!(restored.captured_through, 1000);
        assert_eq!(restored.delivery, SessionDelivery::Pending(500));
    }

    #[tokio::test]
    async fn cleanup_remains_authoritative_after_a_failed_checkpoint() {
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

        std::fs::remove_dir(&path).unwrap();
        std::fs::rename(&saved, &path).unwrap();
        assert!(
            SessionStore::load(path.clone(), "broker-a", 64)
                .await
                .unwrap()
                .snapshot(&record.session_id)
                .is_some()
        );
        let other = store
            .insert_new(
                "target".into(),
                "daemon".into(),
                "other".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let reloaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
        assert!(reloaded.snapshot(&record.session_id).is_none());
        assert!(reloaded.snapshot(&other.session_id).is_some());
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
        tokio::time::sleep(std::time::Duration::from_millis(1350)).await;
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
                    .and_then(|bytes| decode_store(&bytes).ok());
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
        let writer = store.persistence.lock().await;
        for _ in 0..100 {
            store.record_use(&record.session_id);
        }
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        assert!(order > record.last_used_order);
        assert_eq!(std::fs::read(&path).unwrap(), before);
        drop(writer);
        store.shutdown().await.unwrap();
        let loaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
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
        assert!(store.delivery.task.lock().unwrap().is_none());
        assert_eq!(std::fs::read(store.path.as_ref()).unwrap(), before);
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        store.publish_delivered(&record.session_id, 0, false);
        store.publish_delivered("unknown", 1, false);
        assert!(store.delivery.task.lock().unwrap().is_none());
        store.publish_delivered(&record.session_id, 21, false);
        assert!(store.delivery.task.lock().unwrap().is_some());
        store.shutdown().await.unwrap();
        let restored = SessionStore::load(store.path.as_ref().clone(), "broker-a", 64)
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
        store
            .rebind_target(&record.session_id, &record.target)
            .await
            .unwrap();
        store.rebind_target("unknown", "another").await.unwrap();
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
        let restored = SessionStore::load(path.clone(), "broker-a", 64)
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
        assert_eq!(root.required::<Binary>(900).unwrap().0, vec![1, 2, 3]);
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
    async fn delivery_and_capture_concurrent_with_disk_mutation_are_merged() {
        let (_dir, store, record) = store().await;
        let persisting = store.set_intent(&record.session_id, ExecCloseCause::Abandoned);
        tokio::pin!(persisting);
        assert!(futures_util::FutureExt::now_or_never(persisting.as_mut()).is_none());
        store.record_use(&record.session_id);
        let order = store.snapshot(&record.session_id).unwrap().last_used_order;
        store.capture(&record.session_id, 42);
        store.publish_delivered(&record.session_id, 21, false);
        persisting.await.unwrap();
        let snapshot = store.snapshot(&record.session_id).unwrap();
        assert_eq!(snapshot.last_used_order, order);
        assert_eq!(store.inner.lock().unwrap().next_use_order, order);
        assert_eq!(snapshot.captured_through, 42);
        assert_eq!(snapshot.delivery, SessionDelivery::Pending(21));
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
            SessionStore::load(store.path.as_ref().clone(), "other-broker", 64)
                .await
                .is_err()
        );
        tokio::fs::write(dir.path().join("bad"), b"{bad")
            .await
            .unwrap();
        assert!(
            SessionStore::load(dir.path().join("bad"), "broker-a", 64)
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
        let error = match SessionStore::load(path.clone(), "broker-a", 64).await {
            Ok(_) => panic!("legacy metadata must require explicit migration"),
            Err(error) => error,
        };
        assert!(format!("{error:#}").contains("unsupported private metadata format"));
        assert!(format!("{error:#}").contains("explicit migration"));
        assert_eq!(tokio::fs::read(path).await.unwrap(), legacy);
    }
    #[tokio::test]
    async fn old_command_is_discarded_while_result_delivery_and_unknown_fields_survive() {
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
        let restored = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        let snapshot = restored.snapshot(&record.session_id).unwrap();
        assert_eq!(snapshot.captured_through, 9);
        assert_eq!(snapshot.delivery, SessionDelivery::Pending(4));
        assert_eq!(snapshot.completion, Some(completion.clone()));
        assert!(
            snapshot
                .persistent_fields
                .optional::<Binary>(6)
                .unwrap()
                .is_none()
        );
        assert_eq!(
            snapshot
                .persistent_fields
                .required::<Binary>(902)
                .unwrap()
                .0,
            future
        );
        restored
            .set_intent(&record.session_id, ExecCloseCause::Abandoned)
            .await
            .unwrap();
        restored.publish_delivered(&record.session_id, 9, true);
        restored.shutdown().await.unwrap();
        let bytes = std::fs::read(&path).unwrap();
        let (minor, body) = store::decode_file(&bytes, STORE_MAGIC, STORE_MAJOR).unwrap();
        assert_eq!(minor, 7);
        let root = Record::decode(body).unwrap();
        assert_eq!(root.required::<Binary>(903).unwrap().0, future);
        let records: Vec<Binary> = root.required(2).unwrap();
        let saved = Record::decode(&records[0].0).unwrap();
        assert!(saved.optional::<Binary>(6).unwrap().is_none());
        assert_eq!(saved.required::<Binary>(902).unwrap().0, future);
        assert_eq!(saved.required::<Binary>(8).unwrap().0, result_bytes);
        let reloaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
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
        bytes[8..10].copy_from_slice(&2u16.to_le_bytes());
        std::fs::write(&path, &bytes).unwrap();
        let error = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .err()
            .unwrap();
        assert!(format!("{error:#}").contains("major 2"));
        assert_eq!(std::fs::read(&path).unwrap(), bytes);
        let path = dir.path().join("legacy.tlv");
        std::fs::write(path.with_extension("json"), b"{}").unwrap();
        assert!(
            SessionStore::load(path.clone(), "broker-a", 64)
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
        assert!(decode_store(&bytes).is_err());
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
