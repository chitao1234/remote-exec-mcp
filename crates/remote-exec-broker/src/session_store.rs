//! Durable broker-owned public session mappings and delivery cursors.
//!
//! The store is the broker's authority for public-ID lookup. It is deliberately
//! independent of transcript storage and forwarding runtime.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use anyhow::{Context, bail};
use remote_exec_proto::rpc::ExecStartRequest;
use serde::{Deserialize, Serialize};
use tokio::sync::Mutex;

pub(crate) const STORE_VERSION: u32 = 1;

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum TranscriptEndpoint {
    EmbeddedLocal,
    Daemon { daemon_id: String },
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum MappingState {
    Active,
    Evicting,
}

impl Default for MappingState {
    fn default() -> Self {
        Self::Active
    }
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
    pub created_order: u64,
    pub last_used_order: u64,
    #[serde(default)]
    pub mapping_state: MappingState,
    pub transcript_endpoint: TranscriptEndpoint,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PendingCreation {
    pub session_id: String,
    pub target: String,
    pub daemon_id: String,
    pub daemon_instance_id: String,
    pub session_command: String,
    pub request: ExecStartRequest,
    pub transcript_endpoint: TranscriptEndpoint,
    pub created_order: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct StoreFile {
    version: u32,
    broker_id: String,
    next_order: u64,
    #[serde(default)]
    sessions: BTreeMap<String, SessionRecord>,
    #[serde(default)]
    pending: BTreeMap<String, PendingCreation>,
}

#[derive(Clone)]
pub struct SessionStore {
    inner: std::sync::Arc<Mutex<StoreFile>>,
    path: std::sync::Arc<PathBuf>,
}

impl Default for SessionStore {
    fn default() -> Self {
        Self {
            inner: std::sync::Arc::new(Mutex::new(StoreFile {
                version: STORE_VERSION,
                broker_id: "broker-test".to_string(),
                next_order: 1,
                sessions: BTreeMap::new(),
                pending: BTreeMap::new(),
            })),
            path: std::sync::Arc::new(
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
                next_order: 1,
                sessions: BTreeMap::new(),
                pending: BTreeMap::new(),
            },
        };
        Ok(Self {
            inner: std::sync::Arc::new(Mutex::new(store_file)),
            path: std::sync::Arc::new(path),
        })
    }

    /// Persist creation intent before the daemon is asked to start anything.
    #[allow(clippy::too_many_arguments)]
    pub async fn begin_creation(
        &self,
        target: String,
        daemon_id: String,
        daemon_instance_id: String,
        session_command: String,
        request: ExecStartRequest,
        transcript_endpoint: TranscriptEndpoint,
    ) -> anyhow::Result<PendingCreation> {
        let mut store = self.inner.lock().await;
        let session_id = loop {
            let candidate = remote_exec_host::ids::new_public_session_id();
            if !store.sessions.contains_key(&candidate) && !store.pending.contains_key(&candidate) {
                break candidate;
            }
        };
        let order = store.next_order;
        store.next_order = order.saturating_add(1);
        let pending = PendingCreation {
            session_id: session_id.clone(),
            target,
            daemon_id,
            daemon_instance_id,
            session_command,
            request,
            transcript_endpoint,
            created_order: order,
        };
        store.pending.insert(session_id, pending.clone());
        self.persist(&store).await?;
        Ok(pending)
    }

    /// Move a completed creation intent into a durable active mapping.
    pub async fn finalize_creation(
        &self,
        session_id: &str,
        daemon_session_id: &str,
        daemon_instance_id: &str,
    ) -> anyhow::Result<SessionRecord> {
        let mut store = self.inner.lock().await;
        let pending = store.pending.get(session_id).cloned().with_context(|| {
            format!("session creation intent `{session_id}` is missing from broker state")
        })?;
        store.pending.remove(session_id);
        let order = store.next_order;
        store.next_order = order.saturating_add(1);
        let record = SessionRecord {
            session_id: pending.session_id.clone(),
            target: pending.target,
            daemon_id: pending.daemon_id,
            daemon_session_id: daemon_session_id.to_string(),
            daemon_instance_id: daemon_instance_id.to_string(),
            session_command: pending.session_command,
            delivered_offset: 0,
            created_order: pending.created_order,
            last_used_order: order,
            mapping_state: MappingState::Active,
            transcript_endpoint: pending.transcript_endpoint,
        };
        store
            .sessions
            .insert(session_id.to_string(), record.clone());
        self.persist(&store).await?;
        Ok(record)
    }

    pub async fn abandon_creation(&self, session_id: &str) {
        let mut store = self.inner.lock().await;
        if store.pending.remove(session_id).is_some() {
            let _ = self.persist(&store).await;
        }
    }

    pub async fn pending_creations(&self) -> Vec<PendingCreation> {
        self.inner.lock().await.pending.values().cloned().collect()
    }

    pub async fn get(&self, session_id: &str) -> Option<SessionRecord> {
        self.inner.lock().await.sessions.get(session_id).cloned()
    }

    pub async fn set_delivered_offset(&self, session_id: &str, offset: u64) -> anyhow::Result<()> {
        let mut store = self.inner.lock().await;
        let order = store.next_order;
        let Some(record) = store.sessions.get_mut(session_id) else {
            return Ok(());
        };
        if record.delivered_offset >= offset {
            return Ok(());
        }
        record.delivered_offset = offset;
        record.last_used_order = order;
        store.next_order = order.saturating_add(1);
        self.persist(&store).await
    }

    pub async fn remove(&self, session_id: &str) -> anyhow::Result<()> {
        let mut store = self.inner.lock().await;
        let removed = store.sessions.remove(session_id);
        store.pending.remove(session_id);
        if removed.is_some() {
            self.persist(&store).await?;
        }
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
        let mut store = self.inner.lock().await;
        let session_ids = store
            .sessions
            .iter()
            .filter(|(_, record)| {
                record.target == target && record.daemon_instance_id == daemon_instance_id
            })
            .map(|(session_id, _)| session_id.clone())
            .collect::<Vec<_>>();
        let pending_ids = store
            .pending
            .iter()
            .filter(|(_, pending)| {
                pending.target == target && pending.daemon_instance_id == daemon_instance_id
            })
            .map(|(session_id, _)| session_id.clone())
            .collect::<Vec<_>>();
        let mut removed = Vec::new();
        for session_id in session_ids {
            if let Some(record) = store.sessions.remove(&session_id) {
                removed.push(record);
            }
        }
        for session_id in pending_ids {
            store.pending.remove(&session_id);
        }
        if !removed.is_empty() || !store.pending.is_empty() {
            self.persist(&store).await?;
        }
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
        write_atomic(&self.path, &bytes)
            .await
            .with_context(|| format!("persisting broker session state `{}`", self.path.display()))
    }
}

async fn write_atomic(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    use tokio::io::AsyncWriteExt;
    if let Some(parent) = path.parent() {
        tokio::fs::create_dir_all(parent).await?;
    }
    let temp = path.with_extension("json.tmp");
    let mut options = tokio::fs::OpenOptions::new();
    options.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        options.mode(0o600);
    }
    let mut file = options.open(&temp).await?;
    file.write_all(bytes).await?;
    file.sync_all().await?;
    drop(file);
    tokio::fs::rename(&temp, path).await?;
    #[cfg(unix)]
    if let Some(parent) = path.parent() {
        if let Ok(dir) = tokio::fs::File::open(parent).await {
            let _ = dir.sync_all().await;
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{STORE_VERSION, SessionStore, TranscriptEndpoint};
    use remote_exec_proto::rpc::ExecStartRequest;

    fn request() -> ExecStartRequest {
        ExecStartRequest {
            creation_id: None,
            cmd: "echo hi".to_string(),
            workdir: None,
            shell: None,
            tty: false,
            yield_time_ms: None,
            max_output_tokens: None,
            login: None,
        }
    }

    async fn start(store: &SessionStore) -> (String, String) {
        let pending = store
            .begin_creation(
                "target-a".to_string(),
                "daemon-a".to_string(),
                "instance-a".to_string(),
                "echo hi".to_string(),
                request(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let record = store
            .finalize_creation(&pending.session_id, "daemon-session", "instance-a")
            .await
            .unwrap();
        (record.session_id, pending.session_id)
    }

    #[tokio::test]
    async fn records_and_cursors_round_trip_through_the_state_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
        let (session_id, _) = start(&store).await;
        store.set_delivered_offset(&session_id, 42).await.unwrap();
        drop(store);

        let loaded = SessionStore::load(path, "broker-a").await.unwrap();
        let restored = loaded.get(&session_id).await.unwrap();
        assert_eq!(restored.target, "target-a");
        assert_eq!(restored.daemon_session_id, "daemon-session");
        assert_eq!(restored.daemon_id, "daemon-a");
        assert_eq!(restored.delivered_offset, 42);
    }

    #[tokio::test]
    async fn creation_intent_is_persisted_before_finalization() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
        let pending = store
            .begin_creation(
                "target-a".to_string(),
                "daemon-a".to_string(),
                "instance-a".to_string(),
                "echo hi".to_string(),
                request(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        drop(store);
        let loaded = SessionStore::load(path, "broker-a").await.unwrap();
        let recovered = loaded.pending_creations().await;
        assert_eq!(recovered.len(), 1);
        assert_eq!(recovered[0].session_id, pending.session_id);
        loaded
            .finalize_creation(&pending.session_id, "daemon-session", "instance-a")
            .await
            .unwrap();
        assert!(loaded.pending_creations().await.is_empty());
    }

    #[tokio::test]
    async fn public_ids_keep_the_documented_format_and_length() {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join("sessions.json"), "broker-a")
            .await
            .unwrap();
        let (session_id, pending_id) = start(&store).await;
        assert_eq!(session_id, pending_id);
        assert_eq!(session_id.len(), 37);
        assert!(session_id.starts_with("sess_"));
        let uuid = &session_id[5..];
        assert!(
            uuid.chars()
                .all(|ch| ch.is_ascii_hexdigit() && !ch.is_ascii_uppercase())
        );
    }

    #[tokio::test]
    async fn state_for_another_broker_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        let store = SessionStore::load(path.clone(), "broker-a").await.unwrap();
        start(&store).await;
        assert!(SessionStore::load(path.clone(), "broker-b").await.is_err());
    }

    #[tokio::test]
    async fn corrupt_state_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sessions.json");
        std::fs::write(
            &path,
            format!(r#"{{"version":{STORE_VERSION},"broker_id":"broker-a","next_order":1"#),
        )
        .unwrap();
        assert!(SessionStore::load(path, "broker-a").await.is_err());
    }

    #[tokio::test]
    async fn remove_target_instance_preserves_other_target_and_new_instance_sessions() {
        let dir = tempfile::tempdir().unwrap();
        let store = SessionStore::load(dir.path().join("sessions.json"), "broker-a")
            .await
            .unwrap();
        let old = store
            .begin_creation(
                "target-a".to_string(),
                "daemon-a".to_string(),
                "daemon-old".to_string(),
                "cmd-old".to_string(),
                request(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        store
            .finalize_creation(&old.session_id, "daemon-session-old", "daemon-old")
            .await
            .unwrap();
        let new = store
            .begin_creation(
                "target-a".to_string(),
                "daemon-a".to_string(),
                "daemon-new".to_string(),
                "cmd-new".to_string(),
                request(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        store
            .finalize_creation(&new.session_id, "daemon-session-new", "daemon-new")
            .await
            .unwrap();
        let other = store
            .begin_creation(
                "target-b".to_string(),
                "daemon-b".to_string(),
                "daemon-old".to_string(),
                "cmd-other".to_string(),
                request(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        store
            .finalize_creation(&other.session_id, "daemon-session-other", "daemon-old")
            .await
            .unwrap();

        let removed = store
            .remove_target_instance("target-a", "daemon-old")
            .await
            .unwrap();

        assert_eq!(removed.len(), 1);
        assert!(store.get(&old.session_id).await.is_none());
        assert!(store.get(&new.session_id).await.is_some());
        assert!(store.get(&other.session_id).await.is_some());
    }
}
