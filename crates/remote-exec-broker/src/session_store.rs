//! Broker-owned public session mappings and delivery cursors.

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::Arc;

use anyhow::{Context, bail};
use serde::{Deserialize, Serialize};
use tokio::sync::Mutex;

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
    pub transcript_endpoint: TranscriptEndpoint,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct StoreFile {
    version: u32,
    broker_id: String,
    #[serde(default)]
    sessions: BTreeMap<String, SessionRecord>,
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<Mutex<StoreFile>>,
    path: Arc<PathBuf>,
}

impl Default for SessionStore {
    fn default() -> Self {
        Self {
            inner: Arc::new(Mutex::new(StoreFile {
                version: STORE_VERSION,
                broker_id: "broker-test".to_string(),
                sessions: BTreeMap::new(),
            })),
            path: Arc::new(
                std::env::temp_dir()
                    .join(format!("remote-exec-broker-store-{}", uuid::Uuid::new_v4()))
                    .join("sessions.json"),
            ),
        }
    }
}

impl SessionStore {
    pub async fn load(path: PathBuf, broker_id: &str) -> anyhow::Result<Self> {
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
            },
        };
        Ok(Self {
            inner: Arc::new(Mutex::new(store_file)),
            path: Arc::new(path),
        })
    }

    #[cfg(test)]
    pub async fn insert(&self, record: SessionRecord) -> anyhow::Result<SessionRecord> {
        let mut guard = self.inner.lock().await;
        if guard.sessions.contains_key(&record.session_id) {
            bail!("public session id `{}` already exists", record.session_id);
        }
        let mut candidate = guard.clone();
        candidate
            .sessions
            .insert(record.session_id.clone(), record.clone());
        self.persist(&candidate).await?;
        *guard = candidate;
        Ok(record)
    }

    #[allow(clippy::too_many_arguments)]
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

    pub async fn set_delivered_offset(&self, session_id: &str, offset: u64) -> anyhow::Result<()> {
        let mut guard = self.inner.lock().await;
        let Some(existing) = guard.sessions.get(session_id) else {
            return Ok(());
        };
        if existing.delivered_offset >= offset {
            return Ok(());
        }
        let mut candidate = guard.clone();
        if let Some(record) = candidate.sessions.get_mut(session_id) {
            record.delivered_offset = offset;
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

    pub async fn remove_target_instance(
        &self,
        target: &str,
        daemon_instance_id: &str,
    ) -> anyhow::Result<Vec<SessionRecord>> {
        let mut guard = self.inner.lock().await;
        let mut candidate = guard.clone();
        let session_ids = candidate
            .sessions
            .iter()
            .filter(|(_, record)| {
                record.target == target && record.daemon_instance_id == daemon_instance_id
            })
            .map(|(session_id, _)| session_id.clone())
            .collect::<Vec<_>>();
        if session_ids.is_empty() {
            return Ok(Vec::new());
        }
        let mut removed = Vec::with_capacity(session_ids.len());
        for session_id in session_ids {
            if let Some(record) = candidate.sessions.remove(&session_id) {
                removed.push(record);
            }
        }
        self.persist(&candidate).await?;
        *guard = candidate;
        for record in &removed {
            tracing::info!(
                session_id = %record.session_id,
                target = %record.target,
                daemon_session_id = %record.daemon_session_id,
                daemon_instance_id = %record.daemon_instance_id,
                "removed broker session mapping after target instance refresh invalidation"
            );
        }
        Ok(removed)
    }

    async fn persist(&self, store: &StoreFile) -> anyhow::Result<()> {
        let bytes = serde_json::to_vec_pretty(store).context("encoding broker session state")?;
        remote_exec_host::state_lock::write_atomic(&self.path, &bytes)
            .with_context(|| format!("persisting broker session state `{}`", self.path.display()))
    }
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
            transcript_endpoint: TranscriptEndpoint::EmbeddedLocal,
        }
    }

    #[tokio::test]
    async fn records_and_cursors_round_trip_through_the_state_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
        let session_id = remote_exec_host::ids::new_public_session_id();
        store
            .insert(record(&session_id, "target-a", "instance-a"))
            .await
            .unwrap();
        store.set_delivered_offset(&session_id, 42).await.unwrap();
        drop(store);

        let loaded = SessionStore::load(path, "broker-a").await.unwrap();
        let restored = loaded.get(&session_id).await.unwrap();
        assert_eq!(restored.target, "target-a");
        assert_eq!(restored.daemon_id, "daemon-target-a");
        assert_eq!(restored.delivered_offset, 42);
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
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
        store
            .insert(record(
                &remote_exec_host::ids::new_public_session_id(),
                "target-a",
                "instance-a",
            ))
            .await
            .unwrap();
        assert!(SessionStore::load(path.clone(), "broker-b").await.is_err());
    }

    #[tokio::test]
    async fn corrupt_state_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        std::fs::write(&path, b"{not json").unwrap();
        assert!(SessionStore::load(path, "broker-a").await.is_err());
    }

    #[tokio::test]
    async fn concurrent_mutations_are_serialized_and_durable() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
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
        let loaded = SessionStore::load(path, "broker-a").await.unwrap();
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
    async fn remove_target_instance_preserves_other_target_and_new_instance_sessions() {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join("sessions.json"), "broker-a")
            .await
            .unwrap();
        let old = remote_exec_host::ids::new_public_session_id();
        let new = remote_exec_host::ids::new_public_session_id();
        let other = remote_exec_host::ids::new_public_session_id();
        store
            .insert(record(&old, "target-a", "daemon-old"))
            .await
            .unwrap();
        store
            .insert(record(&new, "target-a", "daemon-new"))
            .await
            .unwrap();
        store
            .insert(record(&other, "target-b", "daemon-old"))
            .await
            .unwrap();

        let removed = store
            .remove_target_instance("target-a", "daemon-old")
            .await
            .unwrap();

        assert_eq!(removed.len(), 1);
        assert!(store.get(&old).await.is_none());
        assert!(store.get(&new).await.is_some());
        assert!(store.get(&other).await.is_some());
    }
}
