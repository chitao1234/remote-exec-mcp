use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use serde::{Deserialize, Serialize};
use tokio::sync::{Mutex, RwLock};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SessionRecord {
    pub session_id: String,
    pub target: String,
    pub daemon_session_id: String,
    pub daemon_instance_id: String,
    pub session_command: String,
    #[serde(default)]
    pub delivered_offset: u64,
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<RwLock<HashMap<String, SessionRecord>>>,
    path: Option<Arc<PathBuf>>,
    persist_lock: Arc<Mutex<()>>,
}

impl Default for SessionStore {
    fn default() -> Self {
        Self {
            inner: Arc::new(RwLock::new(HashMap::new())),
            path: None,
            persist_lock: Arc::new(Mutex::new(())),
        }
    }
}

impl SessionStore {
    pub async fn load(path: PathBuf) -> std::io::Result<Self> {
        let store = Self {
            inner: Arc::new(RwLock::new(HashMap::new())),
            path: Some(Arc::new(path.clone())),
            persist_lock: Arc::new(Mutex::new(())),
        };
        let bytes = match tokio::fs::read(&path).await {
            Ok(bytes) => bytes,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(store),
            Err(error) => return Err(error),
        };
        let records: Vec<SessionRecord> = serde_json::from_slice(&bytes).map_err(|error| {
            std::io::Error::new(
                std::io::ErrorKind::InvalidData,
                format!("invalid broker session state {}: {error}", path.display()),
            )
        })?;
        {
            let mut guard = store.inner.write().await;
            for record in records {
                guard.insert(record.session_id.clone(), record);
            }
        }
        Ok(store)
    }

    pub async fn insert(
        &self,
        target: String,
        daemon_session_id: String,
        daemon_instance_id: String,
        session_command: String,
    ) -> SessionRecord {
        let session_id = remote_exec_host::ids::new_public_session_id();
        let record = SessionRecord {
            session_id: session_id.clone(),
            target,
            daemon_session_id,
            daemon_instance_id,
            session_command,
            delivered_offset: 0,
        };
        self.inner
            .write()
            .await
            .insert(session_id.clone(), record.clone());
        self.persist().await;
        tracing::info!(
            session_id = %record.session_id,
            target = %record.target,
            daemon_session_id = %record.daemon_session_id,
            daemon_instance_id = %record.daemon_instance_id,
            "created broker session mapping"
        );
        record
    }

    pub async fn get(&self, session_id: &str) -> Option<SessionRecord> {
        self.inner.read().await.get(session_id).cloned()
    }

    pub async fn set_delivered_offset(&self, session_id: &str, offset: u64) {
        let changed = {
            let mut guard = self.inner.write().await;
            if let Some(record) = guard.get_mut(session_id) {
                record.delivered_offset = record.delivered_offset.max(offset);
                true
            } else {
                false
            }
        };
        if changed {
            self.persist().await;
        }
    }

    pub async fn remove(&self, session_id: &str) {
        let removed = self.inner.write().await.remove(session_id);
        if let Some(record) = removed {
            self.persist().await;
            tracing::info!(
                session_id = %record.session_id,
                target = %record.target,
                daemon_session_id = %record.daemon_session_id,
                daemon_instance_id = %record.daemon_instance_id,
                "removed broker session mapping"
            );
        }
    }

    pub async fn remove_target_instance(
        &self,
        target: &str,
        daemon_instance_id: &str,
    ) -> Vec<SessionRecord> {
        let mut removed = Vec::new();
        {
            let mut guard = self.inner.write().await;
            let session_ids = guard
                .iter()
                .filter(|(_, record)| {
                    record.target == target && record.daemon_instance_id == daemon_instance_id
                })
                .map(|(session_id, _)| session_id.clone())
                .collect::<Vec<_>>();
            for session_id in session_ids {
                if let Some(record) = guard.remove(&session_id) {
                    removed.push(record);
                }
            }
        }

        if !removed.is_empty() {
            self.persist().await;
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

        removed
    }

    async fn persist(&self) {
        let Some(path) = self.path.as_ref() else {
            return;
        };
        let bytes = {
            let guard = self.inner.read().await;
            let mut records = guard.values().cloned().collect::<Vec<_>>();
            records.sort_by(|left, right| left.session_id.cmp(&right.session_id));
            match serde_json::to_vec_pretty(&records) {
                Ok(bytes) => bytes,
                Err(error) => {
                    tracing::warn!(%error, "failed to encode broker session state");
                    return;
                }
            }
        };
        let _persist = self.persist_lock.lock().await;
        if let Err(error) = write_atomic(path, &bytes).await {
            tracing::warn!(path = %path.display(), %error, "failed to persist broker session state");
        }
    }
}

async fn write_atomic(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    if let Some(parent) = path.parent() {
        tokio::fs::create_dir_all(parent).await?;
    }
    let temp = path.with_extension("json.tmp");
    tokio::fs::write(&temp, bytes).await?;
    tokio::fs::rename(&temp, path).await
}

#[cfg(test)]
mod tests {
    use super::SessionStore;

    #[tokio::test]
    async fn remove_target_instance_preserves_other_target_and_new_instance_sessions() {
        let store = SessionStore::default();
        let old_target_session = store
            .insert(
                "target-a".to_string(),
                "daemon-session-old".to_string(),
                "daemon-old".to_string(),
                "cmd-old".to_string(),
            )
            .await;
        let new_target_session = store
            .insert(
                "target-a".to_string(),
                "daemon-session-new".to_string(),
                "daemon-new".to_string(),
                "cmd-new".to_string(),
            )
            .await;
        let other_target_session = store
            .insert(
                "target-b".to_string(),
                "daemon-session-other".to_string(),
                "daemon-old".to_string(),
                "cmd-other".to_string(),
            )
            .await;

        let removed = store.remove_target_instance("target-a", "daemon-old").await;

        assert_eq!(removed.len(), 1);
        assert!(store.get(&old_target_session.session_id).await.is_none());
        assert!(store.get(&new_target_session.session_id).await.is_some());
        assert!(store.get(&other_target_session.session_id).await.is_some());
    }

    #[tokio::test]
    async fn records_round_trip_through_the_state_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("broker-sessions.json");
        let store = SessionStore::load(path.clone()).await.unwrap();
        let record = store
            .insert(
                "target-a".to_string(),
                "daemon-session".to_string(),
                "daemon-instance".to_string(),
                "cmd".to_string(),
            )
            .await;
        store.set_delivered_offset(&record.session_id, 42).await;
        drop(store);

        let loaded = SessionStore::load(path).await.unwrap();
        let restored = loaded.get(&record.session_id).await.unwrap();
        assert_eq!(restored.target, "target-a");
        assert_eq!(restored.daemon_session_id, "daemon-session");
        assert_eq!(restored.delivered_offset, 42);
    }
}
