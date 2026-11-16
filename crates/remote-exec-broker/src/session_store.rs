//! Broker-owned public session mappings and delivery cursors.

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};

use anyhow::{Context, bail};
use serde::{Deserialize, Serialize};
use tokio::sync::{Mutex, Notify};

pub(crate) const STORE_VERSION: u32 = 1;

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum TranscriptEndpoint {
    EmbeddedLocal,
    Daemon { daemon_id: String },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SessionRecord {
    pub session_id: String,
    pub target: String,
    pub daemon_id: String,
    pub daemon_session_id: String,
    pub daemon_instance_id: String,
    pub session_command: String,
    #[serde(default)]
    pub delivered_offset: u64,
    #[serde(default)]
    pub last_used_order: u64,
    #[serde(default)]
    pub finished: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub terminal_exit: Option<remote_exec_proto::wire_contract::ExecExit>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub terminal_error: Option<remote_exec_proto::error::Error>,
    #[serde(default)]
    pub evicting: bool,
    pub transcript_endpoint: TranscriptEndpoint,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct StoreFile {
    version: u32,
    broker_id: String,
    #[serde(default)]
    sessions: BTreeMap<String, SessionRecord>,
    #[serde(default)]
    next_use_order: u64,
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<Mutex<StoreFile>>,
    path: Arc<PathBuf>,
    capacity: usize,
    pending: Arc<AtomicUsize>,
    capacity_changed: Arc<Notify>,
    delivery: Arc<DeliveryUpdates>,
}

#[derive(Default)]
struct DeliveryUpdates {
    pending: StdMutex<BTreeMap<String, u64>>,
    notify: Arc<Notify>,
    task: StdMutex<Option<tokio::task::JoinHandle<()>>>,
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

impl SessionReservation {
    pub(crate) fn commit(mut self) {
        if let Some(pending) = self.pending.take() {
            pending.fetch_sub(1, Ordering::AcqRel);
            self.capacity_changed.notify_waiters();
        }
    }
}

impl Drop for SessionReservation {
    fn drop(&mut self) {
        if let Some(pending) = self.pending.take() {
            pending.fetch_sub(1, Ordering::AcqRel);
            self.capacity_changed.notify_waiters();
        }
    }
}

impl Default for SessionStore {
    fn default() -> Self {
        Self {
            inner: Arc::new(Mutex::new(StoreFile {
                version: STORE_VERSION,
                broker_id: "broker-test".to_string(),
                sessions: BTreeMap::new(),
                next_use_order: 0,
            })),
            path: Arc::new(
                std::env::temp_dir()
                    .join(format!("remote-exec-broker-store-{}", uuid::Uuid::new_v4()))
                    .join("sessions.json"),
            ),
            capacity: crate::config::DEFAULT_MAX_EXEC_SESSIONS,
            pending: Arc::new(AtomicUsize::new(0)),
            capacity_changed: Arc::new(Notify::new()),
            delivery: Arc::new(DeliveryUpdates::default()),
        }
    }
}

impl SessionStore {
    pub async fn load(path: PathBuf, broker_id: &str, capacity: usize) -> anyhow::Result<Self> {
        anyhow::ensure!(
            capacity > 0,
            "session mapping capacity must be greater than zero"
        );
        let bytes = match tokio::fs::read(&path).await {
            Ok(bytes) => Some(bytes),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
            Err(error) => {
                return Err(error)
                    .with_context(|| format!("reading broker session state `{}`", path.display()));
            }
        };
        let store_file = match bytes {
            Some(bytes) => {
                let stored: StoreFile = serde_json::from_slice(&bytes).with_context(|| {
                    format!("parsing broker session state `{}`", path.display())
                })?;
                if stored.version != STORE_VERSION {
                    bail!(
                        "unsupported broker session state version {} in `{}`",
                        stored.version,
                        path.display()
                    );
                }
                if stored.broker_id != broker_id {
                    bail!(
                        "broker session state in `{}` belongs to broker `{}`, not `{broker_id}`",
                        path.display(),
                        stored.broker_id
                    );
                }
                stored
            }
            None => StoreFile {
                version: STORE_VERSION,
                broker_id: broker_id.to_string(),
                sessions: BTreeMap::new(),
                next_use_order: 0,
            },
        };
        Ok(Self {
            inner: Arc::new(Mutex::new(store_file)),
            path: Arc::new(path),
            capacity,
            pending: Arc::new(AtomicUsize::new(0)),
            capacity_changed: Arc::new(Notify::new()),
            delivery: Arc::new(DeliveryUpdates::default()),
        })
    }

    pub(crate) fn capacity_changes(&self) -> Arc<Notify> {
        self.capacity_changed.clone()
    }

    pub fn capacity(&self) -> usize {
        self.capacity
    }

    pub async fn len(&self) -> usize {
        self.inner.lock().await.sessions.len()
    }

    pub fn pending_count(&self) -> usize {
        self.pending.load(Ordering::Acquire)
    }

    pub fn reserve_slot(&self) -> SessionReservation {
        self.pending.fetch_add(1, Ordering::AcqRel);
        SessionReservation {
            pending: Some(self.pending.clone()),
            capacity_changed: self.capacity_changed.clone(),
        }
    }

    #[cfg(test)]
    pub async fn eviction_candidate(&self) -> Option<SessionRecord> {
        self.inner
            .lock()
            .await
            .sessions
            .values()
            .filter(|record| !record.evicting)
            .min_by_key(eviction_order)
            .cloned()
    }

    /// Claim one mapping under the short admission lock. The caller transfers
    /// retirement to an owned task before allowing cancellation of its wait.
    pub(crate) async fn claim_eviction(
        &self,
        cancel: &tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<Option<SessionRecord>> {
        let mut guard = self.inner.lock().await;
        anyhow::ensure!(!cancel.is_cancelled(), "exec creation was cancelled");
        let Some(victim) = guard
            .sessions
            .values()
            .filter(|record| !record.evicting)
            .min_by_key(eviction_order)
            .cloned()
        else {
            return Ok(None);
        };
        let mut candidate = guard.clone();
        candidate
            .sessions
            .get_mut(&victim.session_id)
            .unwrap()
            .evicting = true;
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(Some(victim))
    }

    pub async fn set_evicting(&self, session_id: &str, evicting: bool) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        let Some(existing) = guard.sessions.get(session_id) else {
            return Ok(());
        };
        if existing.evicting == evicting {
            return Ok(());
        }
        let mut candidate = guard.clone();
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.evicting = evicting;
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    pub async fn mark_finished(&self, session_id: &str) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        let Some(existing) = guard.sessions.get(session_id) else {
            return Ok(());
        };
        if existing.finished {
            return Ok(());
        }
        let mut candidate = guard.clone();
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.finished = true;
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    /// Keep the terminal event before acknowledging retirement at the daemon.
    pub async fn mark_exited(
        &self,
        session_id: &str,
        exit: remote_exec_proto::wire_contract::ExecExit,
    ) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        let Some(existing) = guard.sessions.get(session_id) else {
            return Ok(());
        };
        if existing.finished && existing.terminal_exit.as_ref() == Some(&exit) {
            return Ok(());
        }
        let mut candidate = guard.clone();
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.finished = true;
            record.terminal_exit = Some(exit);
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    pub(crate) async fn mark_capture_failed(
        &self,
        session_id: &str,
        error: remote_exec_proto::error::Error,
    ) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        let Some(existing) = guard.sessions.get(session_id) else {
            return Ok(());
        };
        if existing.finished && existing.terminal_error.as_ref() == Some(&error) {
            return Ok(());
        }
        let mut candidate = guard.clone();
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.finished = true;
            record.terminal_error = Some(error);
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    fn bump_use_order(store: &mut StoreFile) -> u64 {
        store.next_use_order = store.next_use_order.saturating_add(1);
        store.next_use_order
    }

    #[cfg(test)]
    pub async fn insert(&self, record: SessionRecord) -> anyhow::Result<SessionRecord> {
        self.insert_allocated(record).await
    }

    pub(crate) async fn insert_allocated(
        &self,
        mut record: SessionRecord,
    ) -> anyhow::Result<SessionRecord> {
        let mut guard = self.inner.lock().await;
        if guard.sessions.contains_key(&record.session_id) {
            bail!("public session id `{}` already exists", record.session_id);
        }
        let mut candidate = guard.clone();
        record.last_used_order = Self::bump_use_order(&mut candidate);
        candidate
            .sessions
            .insert(record.session_id.clone(), record.clone());
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(record)
    }

    #[allow(clippy::too_many_arguments)]
    #[cfg(test)]
    pub async fn insert_new(
        &self,
        target: String,
        daemon_id: String,
        daemon_session_id: String,
        daemon_instance_id: String,
        session_command: String,
        transcript_endpoint: TranscriptEndpoint,
    ) -> anyhow::Result<SessionRecord> {
        let mut guard = self.inner.lock().await;
        let mut candidate = guard.clone();
        let session_id = loop {
            let session_id = remote_exec_host::ids::new_public_session_id();
            if !candidate.sessions.contains_key(&session_id) {
                break session_id;
            }
        };
        let record = SessionRecord {
            session_id,
            target,
            daemon_id,
            daemon_session_id,
            daemon_instance_id,
            session_command,
            delivered_offset: 0,
            last_used_order: Self::bump_use_order(&mut candidate),
            finished: false,
            terminal_exit: None,
            terminal_error: None,
            evicting: false,
            transcript_endpoint,
        };
        candidate
            .sessions
            .insert(record.session_id.clone(), record.clone());
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(record)
    }

    pub async fn get(&self, session_id: &str) -> Option<SessionRecord> {
        self.inner.lock().await.sessions.get(session_id).cloned()
    }

    pub(crate) async fn evicting_records(&self) -> Vec<SessionRecord> {
        self.inner
            .lock()
            .await
            .sessions
            .values()
            .filter(|record| record.evicting)
            .cloned()
            .collect()
    }

    pub(crate) fn needs_retirement_recovery(&self) -> bool {
        self.inner
            .try_lock()
            .map(|store| store.sessions.values().any(|record| record.evicting))
            .unwrap_or(true)
    }

    #[cfg(test)]
    pub async fn set_delivered_offset(&self, session_id: &str, offset: u64) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        if !guard.sessions.contains_key(session_id) {
            return Ok(());
        }
        let mut candidate = guard.clone();
        let order = Self::bump_use_order(&mut candidate);
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.delivered_offset = record.delivered_offset.max(offset);
            record.last_used_order = order;
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    /// Publish a caller-visible cursor without waiting for persistence at the
    /// tool-result boundary. One store-owned worker coalesces monotonic updates.
    pub(crate) fn publish_delivered(&self, session_id: &str, offset: u64) {
        self.delivery
            .pending
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .entry(session_id.to_string())
            .and_modify(|current| *current = (*current).max(offset))
            .or_insert(offset);
        let mut task = self.delivery.task.lock().unwrap_or_else(|p| p.into_inner());
        if task.is_none() {
            let delivery = Arc::downgrade(&self.delivery);
            let notify = self.delivery.notify.clone();
            let inner = self.inner.clone();
            let path = self.path.clone();
            *task = Some(tokio::spawn(async move {
                loop {
                    let notified = notify.notified();
                    let Some(updates) = delivery.upgrade() else {
                        return;
                    };
                    let batch = std::mem::take(
                        &mut *updates.pending.lock().unwrap_or_else(|p| p.into_inner()),
                    );
                    drop(updates);
                    if batch.is_empty() {
                        notified.await;
                        continue;
                    }
                    let mut guard = inner.lock().await;
                    let mut candidate = guard.clone();
                    for (session_id, offset) in &batch {
                        if let Some(record) = candidate.sessions.get_mut(session_id) {
                            record.delivered_offset = record.delivered_offset.max(*offset);
                        }
                    }
                    match persist_file(&path, &candidate) {
                        Ok(()) => *guard = candidate,
                        Err(error) => {
                            tracing::warn!(%error, "failed to persist published exec cursors; retrying");
                            drop(guard);
                            if let Some(updates) = delivery.upgrade() {
                                let mut pending =
                                    updates.pending.lock().unwrap_or_else(|p| p.into_inner());
                                for (session_id, offset) in batch {
                                    pending
                                        .entry(session_id)
                                        .and_modify(|current| *current = (*current).max(offset))
                                        .or_insert(offset);
                                }
                            }
                            tokio::time::sleep(std::time::Duration::from_millis(100)).await;
                        }
                    }
                }
            }));
        }
        self.delivery.notify.notify_one();
    }

    pub async fn record_use(&self, session_id: &str) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        if !guard.sessions.contains_key(session_id) {
            return Ok(());
        }
        let mut candidate = guard.clone();
        let order = Self::bump_use_order(&mut candidate);
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.last_used_order = order;
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(())
    }

    pub async fn remove(&self, session_id: &str) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        if !guard.sessions.contains_key(session_id) {
            return Ok(());
        }
        let mut candidate = guard.clone();
        let removed = candidate.sessions.remove(session_id);
        self.persist(&candidate).await?;
        *guard = candidate;
        self.capacity_changed.notify_waiters();
        if let Some(record) = removed {
            tracing::info!(
                session_id = %record.session_id,
                target = %record.target,
                daemon_session_id = %record.daemon_session_id,
                "removed broker session mapping"
            );
        }
        Ok(())
    }

    pub(crate) async fn records_for_daemon_instance(
        &self,
        daemon_id: &str,
        instance: &str,
    ) -> Vec<SessionRecord> {
        self.inner
            .lock()
            .await
            .sessions
            .values()
            .filter(|record| {
                !record.finished
                    && record.daemon_id == daemon_id
                    && record.daemon_instance_id == instance
            })
            .cloned()
            .collect()
    }

    async fn persist(&self, store: &StoreFile) -> anyhow::Result<()> {
        persist_file(&self.path, store)
    }
}

fn persist_file(path: &std::path::Path, store: &StoreFile) -> anyhow::Result<()> {
    let bytes = serde_json::to_vec_pretty(store).context("encoding broker session state")?;
    remote_exec_host::state_lock::write_atomic(path, &bytes)
        .with_context(|| format!("persisting broker session state `{}`", path.display()))
}

fn eviction_order(record: &&SessionRecord) -> (u8, u64) {
    let priority = u8::from(!record.finished);
    (priority, record.last_used_order)
}

#[cfg(test)]
mod tests {
    use super::{SessionRecord, SessionStore, TranscriptEndpoint};

    fn record(session_id: &str, target: &str, instance: &str) -> SessionRecord {
        SessionRecord {
            session_id: session_id.to_string(),
            target: target.to_string(),
            daemon_id: format!("daemon-{target}"),
            daemon_session_id: format!("daemon-session-{session_id}"),
            daemon_instance_id: instance.to_string(),
            session_command: "echo hi".to_string(),
            delivered_offset: 0,
            last_used_order: 0,
            finished: false,
            terminal_exit: None,
            terminal_error: None,
            evicting: false,
            transcript_endpoint: TranscriptEndpoint::EmbeddedLocal,
        }
    }

    #[tokio::test]
    async fn records_and_cursors_round_trip_through_the_state_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        let session_id = remote_exec_host::ids::new_public_session_id();
        store
            .insert(record(&session_id, "target-a", "instance-a"))
            .await
            .unwrap();
        store.set_delivered_offset(&session_id, 42).await.unwrap();
        drop(store);

        let loaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
        let restored = loaded.get(&session_id).await.unwrap();
        assert_eq!(restored.target, "target-a");
        assert_eq!(restored.daemon_id, "daemon-target-a");
        assert_eq!(restored.delivered_offset, 42);
    }

    #[tokio::test]
    async fn terminal_capture_error_survives_reload_without_a_success_exit() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        store
            .insert(record("sess-failed", "target-a", "instance-a"))
            .await
            .unwrap();
        let error = remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::FileWriteFailed,
            "capture storage failed",
        )
        .with_operation("exec_capture");
        store
            .mark_capture_failed("sess-failed", error.clone())
            .await
            .unwrap();
        drop(store);
        let reloaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
        let restored = reloaded.get("sess-failed").await.unwrap();
        assert!(restored.finished);
        assert!(restored.terminal_exit.is_none());
        assert_eq!(restored.terminal_error, Some(error));
    }

    #[tokio::test]
    async fn public_ids_keep_the_documented_format_and_length() {
        let id = remote_exec_host::ids::new_public_session_id();
        assert_eq!(id.len(), 37);
        assert!(id.starts_with("sess_"));
        let uuid = &id[5..];
        assert!(
            uuid.chars()
                .all(|ch| ch.is_ascii_hexdigit() && !ch.is_ascii_uppercase())
        );
        let parsed = uuid::Uuid::parse_str(uuid).unwrap();
        assert_eq!(parsed.get_version_num(), 4);
    }

    #[tokio::test]
    async fn state_for_another_broker_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        store
            .insert(record(
                &remote_exec_host::ids::new_public_session_id(),
                "target-a",
                "instance-a",
            ))
            .await
            .unwrap();
        assert!(
            SessionStore::load(path.clone(), "broker-b", 64)
                .await
                .is_err()
        );
    }

    #[tokio::test]
    async fn corrupt_state_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        std::fs::write(&path, b"{not json").unwrap();
        assert!(SessionStore::load(path, "broker-a", 64).await.is_err());
    }

    #[tokio::test]
    async fn concurrent_mutations_are_serialized_and_durable() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a", 64)
            .await
            .unwrap();
        let mut tasks = Vec::new();
        for _ in 0..32 {
            let store = store.clone();
            tasks.push(tokio::spawn(async move {
                let id = remote_exec_host::ids::new_public_session_id();
                store
                    .insert(record(&id, "target-a", "instance-a"))
                    .await
                    .unwrap();
                store.set_delivered_offset(&id, 7).await.unwrap();
            }));
        }
        for task in tasks {
            task.await.unwrap();
        }
        let loaded = SessionStore::load(path, "broker-a", 64).await.unwrap();
        let records = loaded.inner.lock().await.clone();
        assert_eq!(records.sessions.len(), 32);
        assert!(
            records
                .sessions
                .values()
                .all(|record| record.delivered_offset == 7)
        );
    }

    #[tokio::test]
    async fn finished_and_least_recent_mappings_are_selected_for_eviction() {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join("sessions.json"), "broker-a", 2)
            .await
            .unwrap();
        store
            .insert(record("sess-a", "target-a", "instance-a"))
            .await
            .unwrap();
        store
            .insert(record("sess-b", "target-a", "instance-a"))
            .await
            .unwrap();
        store.record_use("sess-b").await.unwrap();

        store.mark_finished("sess-b").await.unwrap();
        assert_eq!(
            store.eviction_candidate().await.unwrap().session_id,
            "sess-b"
        );

        store.remove("sess-b").await.unwrap();
        assert_eq!(
            store.eviction_candidate().await.unwrap().session_id,
            "sess-a"
        );
    }

    #[tokio::test]
    async fn pending_mapping_reservations_count_against_capacity() {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join("sessions.json"), "broker-a", 1)
            .await
            .unwrap();
        let reservation = store.reserve_slot();
        assert_eq!(store.pending_count(), 1);
        drop(reservation);
        assert_eq!(store.pending_count(), 0);
    }
}
