//! Agent-facing transcript store on the local endpoint.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};
use tokio::sync::Mutex;

#[derive(Debug, Clone, PartialEq, Eq, serde::Deserialize)]
#[serde(default)]
pub struct TranscriptConfig {
    pub dir: PathBuf,
    pub per_session_bytes: u64,
    pub max_entries: usize,
    pub total_bytes: u64,
    #[serde(deserialize_with = "crate::config::deserialize_duration")]
    pub ttl: Duration,
}

impl Default for TranscriptConfig {
    fn default() -> Self {
        Self {
            dir: crate::config::state_root()
                .map(|root| root.join("transcripts"))
                .unwrap_or_else(|| std::env::temp_dir().join("remote-exec").join("transcripts")),
            per_session_bytes: crate::config::DEFAULT_TRANSCRIPT_PER_SESSION_BYTES,
            max_entries: crate::config::DEFAULT_TRANSCRIPT_MAX_ENTRIES,
            total_bytes: crate::config::DEFAULT_TRANSCRIPT_TOTAL_BYTES,
            ttl: Duration::from_secs(24 * 60 * 60),
        }
    }
}

impl TranscriptConfig {
    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            !self.dir.as_os_str().is_empty(),
            "exec_output.dir must not be empty"
        );
        anyhow::ensure!(
            self.max_entries > 0,
            "exec_output.max_entries must be greater than zero"
        );
        anyhow::ensure!(
            self.per_session_bytes > 0,
            "exec_output.per_session_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.total_bytes > 0,
            "exec_output.total_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.per_session_bytes
                .saturating_mul(self.max_entries as u64)
                <= self.total_bytes,
            "exec_output.per_session_bytes * max_entries must not exceed total_bytes"
        );
        anyhow::ensure!(
            !self.ttl.is_zero(),
            "exec_output.ttl must be greater than zero"
        );
        Ok(())
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TranscriptGap {
    pub from_offset: u64,
    pub to_offset: u64,
    pub reason: TranscriptGapReason,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TranscriptGapReason {
    TranscriptTrim,
    ReplayOverflow,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TranscriptOpenResult {
    pub path: PathBuf,
    pub received_offset: u64,
    pub total_bytes: u64,
    pub earliest_offset: u64,
    pub status: String,
}

/// Bytes reclaimed by local transcript rotation.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranscriptRotation {
    pub session_id: String,
    pub freed_bytes: u64,
    pub removed: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct Entry {
    id: String,
    path: PathBuf,
    total_bytes: u64,
    earliest_offset: u64,
    status: String,
    created_at_ms: u64,
    last_touched_ms: u64,
    gaps: Vec<TranscriptGap>,
}

pub struct TranscriptStore {
    config: TranscriptConfig,
    entries: Mutex<HashMap<String, Entry>>,
}

impl TranscriptStore {
    pub async fn open(config: TranscriptConfig) -> std::io::Result<Self> {
        config
            .validate()
            .map_err(|error| std::io::Error::new(std::io::ErrorKind::InvalidInput, error))?;
        tokio::fs::create_dir_all(&config.dir).await?;
        let store = Self {
            config,
            entries: Mutex::new(HashMap::new()),
        };
        store.load_existing().await?;
        store.cleanup_expired().await?;
        Ok(store)
    }

    pub fn config(&self) -> &TranscriptConfig {
        &self.config
    }

    pub async fn open_session(
        &self,
        id: &str,
        status: &str,
    ) -> std::io::Result<TranscriptOpenResult> {
        let mut entries = self.entries.lock().await;
        if let Some(entry) = entries.get_mut(id) {
            entry.last_touched_ms = now_ms();
            entry.status = status.to_string();
            let result = open_result(entry);
            drop(entries);
            self.persist(id).await?;
            return Ok(result);
        }
        let path = self.config.dir.join(format!("session-{id}.log"));
        let file = tokio::fs::OpenOptions::new()
            .create(true)
            .read(true)
            .append(true)
            .open(&path)
            .await?;
        let total_bytes = file.metadata().await?.len();
        let now = now_ms();
        let entry = Entry {
            id: id.to_string(),
            path,
            total_bytes,
            earliest_offset: 0,
            status: status.to_string(),
            created_at_ms: now,
            last_touched_ms: now,
            gaps: Vec::new(),
        };
        let result = open_result(&entry);
        entries.insert(id.to_string(), entry);
        drop(entries);
        self.persist(id).await?;
        Ok(result)
    }

    pub async fn append(
        &self,
        id: &str,
        from_offset: u64,
        bytes: &[u8],
    ) -> std::io::Result<Vec<TranscriptRotation>> {
        let mut rotations = Vec::new();
        {
            let mut entries = self.entries.lock().await;
            let entry = entries.entry(id.to_string()).or_insert_with(|| Entry {
                id: id.to_string(),
                path: self.config.dir.join(format!("session-{id}.log")),
                total_bytes: 0,
                earliest_offset: 0,
                status: "running".to_string(),
                created_at_ms: now_ms(),
                last_touched_ms: now_ms(),
                gaps: Vec::new(),
            });
            entry.last_touched_ms = now_ms();
            if from_offset > entry.total_bytes {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "transcript append starts past the current end",
                ));
            }
            let skip = (entry.total_bytes - from_offset).min(bytes.len() as u64) as usize;
            if skip < bytes.len() {
                let mut file = tokio::fs::OpenOptions::new()
                    .append(true)
                    .open(&entry.path)
                    .await?;
                file.write_all(&bytes[skip..]).await?;
                entry.total_bytes += (bytes.len() - skip) as u64;
            }
            if let Some(freed) = self.enforce_session_cap(entry).await? {
                rotations.push(TranscriptRotation {
                    session_id: id.to_string(),
                    freed_bytes: freed,
                    removed: false,
                });
            }
        }
        rotations.extend(self.enforce_total_cap().await?);
        self.persist(id).await?;
        Ok(rotations)
    }

    /// Rotate a transcript prefix to release at most `max_free` retained bytes.
    /// This is quota pressure, not delivery acknowledgement.
    pub async fn rotate_for_quota(&self, id: &str, max_free: u64) -> std::io::Result<u64> {
        let mut entries = self.entries.lock().await;
        let Some(entry) = entries.get_mut(id) else {
            return Ok(0);
        };
        let target = entry.earliest_offset.saturating_add(max_free);
        let target = self.aligned_offset(entry, target).await?;
        let freed = self.rotate_to(entry, target).await?;
        if freed > 0 {
            self.persist_entry(entry).await?;
        }
        Ok(freed)
    }

    pub async fn read(
        &self,
        id: &str,
        from_offset: u64,
        max_bytes: usize,
    ) -> std::io::Result<Vec<u8>> {
        let entries = self.entries.lock().await;
        let entry = entries.get(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        let from = from_offset
            .max(entry.earliest_offset)
            .min(entry.total_bytes);
        let available = (entry.total_bytes - from).min(max_bytes as u64) as usize;
        let mut file = tokio::fs::File::open(&entry.path).await?;
        file.seek(std::io::SeekFrom::Start(from - entry.earliest_offset))
            .await?;
        let mut buffer = vec![0u8; available];
        file.read_exact(&mut buffer).await?;
        Ok(buffer)
    }

    /// Current `(earliest_offset, total_bytes)` for a transcript.
    pub async fn offsets(&self, id: &str) -> std::io::Result<(u64, u64)> {
        let entries = self.entries.lock().await;
        let entry = entries.get(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        Ok((entry.earliest_offset, entry.total_bytes))
    }

    pub async fn close(&self, id: &str, status: &str) -> std::io::Result<()> {
        let mut entries = self.entries.lock().await;
        if let Some(entry) = entries.get_mut(id) {
            entry.status = status.to_string();
            entry.last_touched_ms = now_ms();
        }
        drop(entries);
        self.persist(id).await
    }

    pub async fn entries(&self) -> Vec<TranscriptOpenResult> {
        self.entries
            .lock()
            .await
            .values()
            .map(open_result)
            .collect()
    }

    async fn enforce_session_cap(&self, entry: &mut Entry) -> std::io::Result<Option<u64>> {
        let mut total_freed = 0u64;
        loop {
            let retained = retained_bytes(entry);
            if retained <= self.config.per_session_bytes {
                break;
            }
            let needed = retained - self.config.per_session_bytes;
            let target = self
                .aligned_offset(entry, entry.earliest_offset.saturating_add(needed))
                .await?;
            let freed = self.rotate_to(entry, target).await?;
            if freed == 0 {
                break;
            }
            total_freed = total_freed.saturating_add(freed);
        }
        Ok((total_freed > 0).then_some(total_freed))
    }

    async fn rotate_to(&self, entry: &mut Entry, target: u64) -> std::io::Result<u64> {
        if target <= entry.earliest_offset {
            return Ok(0);
        }
        let before = retained_bytes(entry);
        self.trim_entry(entry, target).await?;
        entry.gaps.retain(|gap| gap.to_offset > target);
        for gap in &mut entry.gaps {
            gap.from_offset = gap.from_offset.max(target);
        }
        entry.earliest_offset = target;
        let after = retained_bytes(entry);
        Ok(before.saturating_sub(after))
    }

    async fn aligned_offset(&self, entry: &Entry, offset: u64) -> std::io::Result<u64> {
        let offset = offset.min(entry.total_bytes);
        if offset >= entry.total_bytes {
            return Ok(entry.total_bytes);
        }
        if offset <= entry.earliest_offset {
            return Ok(entry.earliest_offset);
        }
        let physical = offset - entry.earliest_offset;
        let start = physical.saturating_sub(3);
        let len = (physical - start + 1) as usize;
        let mut file = tokio::fs::File::open(&entry.path).await?;
        file.seek(std::io::SeekFrom::Start(start)).await?;
        let mut buffer = vec![0u8; len];
        file.read_exact(&mut buffer).await?;
        for back in 0..=3u64 {
            let candidate = offset - back;
            if candidate <= entry.earliest_offset {
                break;
            }
            let index = (candidate - entry.earliest_offset - start) as usize;
            if index >= buffer.len() || buffer[index] & 0xC0 != 0x80 {
                return Ok(candidate);
            }
        }
        Ok(entry.earliest_offset)
    }

    async fn trim_entry(&self, entry: &Entry, from_offset: u64) -> std::io::Result<()> {
        let temp_path = entry.path.with_extension("log.tmp");
        let mut source = tokio::fs::File::open(&entry.path).await?;
        source
            .seek(std::io::SeekFrom::Start(
                from_offset - entry.earliest_offset,
            ))
            .await?;
        let mut temp = tokio::fs::File::create(&temp_path).await?;
        let mut remaining = entry.total_bytes - from_offset;
        let mut buffer = vec![0u8; 64 * 1024];
        while remaining > 0 {
            let chunk = remaining.min(buffer.len() as u64) as usize;
            source.read_exact(&mut buffer[..chunk]).await?;
            temp.write_all(&buffer[..chunk]).await?;
            remaining -= chunk as u64;
        }
        temp.flush().await?;
        temp.sync_all().await?;
        drop(temp);
        tokio::fs::rename(&temp_path, &entry.path).await?;
        Ok(())
    }

    async fn enforce_total_cap(&self) -> std::io::Result<Vec<TranscriptRotation>> {
        let mut rotations = Vec::new();
        loop {
            let mut entries = self.entries.lock().await;
            let total: u64 = entries.values().map(retained_bytes).sum();
            if total <= self.config.total_bytes {
                break;
            }
            let victim = entries
                .values()
                .filter(|entry| entry.status != "running")
                .min_by_key(|entry| entry.last_touched_ms)
                .map(|entry| entry.id.clone())
                .or_else(|| {
                    entries
                        .values()
                        .min_by_key(|entry| entry.last_touched_ms)
                        .map(|entry| entry.id.clone())
                });
            let Some(victim) = victim else {
                break;
            };
            let finished = entries
                .get(&victim)
                .is_some_and(|entry| entry.status != "running");
            if finished {
                if let Some(entry) = entries.remove(&victim) {
                    let freed = retained_bytes(&entry);
                    let _ = tokio::fs::remove_file(&entry.path).await;
                    let _ = tokio::fs::remove_file(metadata_path(&self.config.dir, &victim)).await;
                    rotations.push(TranscriptRotation {
                        session_id: victim.clone(),
                        freed_bytes: freed,
                        removed: true,
                    });
                }
                drop(entries);
                continue;
            }
            let Some(entry) = entries.get_mut(&victim) else {
                break;
            };
            let retained = retained_bytes(entry);
            let over = total.saturating_sub(self.config.total_bytes);
            let needed = over.min(retained);
            let target = self
                .aligned_offset(entry, entry.earliest_offset.saturating_add(needed))
                .await?;
            let freed = self.rotate_to(entry, target).await?;
            if freed == 0 {
                break;
            }
            rotations.push(TranscriptRotation {
                session_id: victim.clone(),
                freed_bytes: freed,
                removed: false,
            });
            self.persist_entry(entry).await?;
        }
        Ok(rotations)
    }

    async fn cleanup_expired(&self) -> std::io::Result<()> {
        let ttl_ms = self.config.ttl.as_millis() as u64;
        let now = now_ms();
        let mut entries = self.entries.lock().await;
        let expired: Vec<String> = entries
            .values()
            .filter(|entry| {
                entry.status != "running" && now.saturating_sub(entry.last_touched_ms) > ttl_ms
            })
            .map(|entry| entry.id.clone())
            .collect();
        for id in expired {
            if let Some(entry) = entries.remove(&id) {
                let _ = tokio::fs::remove_file(&entry.path).await;
                let _ = tokio::fs::remove_file(metadata_path(&self.config.dir, &id)).await;
            }
        }
        Ok(())
    }

    async fn load_existing(&self) -> std::io::Result<()> {
        let mut dir = match tokio::fs::read_dir(&self.config.dir).await {
            Ok(dir) => dir,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(error) => return Err(error),
        };
        let mut entries = self.entries.lock().await;
        while let Some(entry) = dir.next_entry().await? {
            let path = entry.path();
            if path.extension().and_then(|ext| ext.to_str()) != Some("json") {
                continue;
            }
            let bytes = tokio::fs::read(&path).await?;
            if let Ok(mut loaded) = serde_json::from_slice::<Entry>(&bytes) {
                loaded
                    .gaps
                    .retain(|gap| gap.to_offset > loaded.earliest_offset);
                for gap in &mut loaded.gaps {
                    gap.from_offset = gap.from_offset.max(loaded.earliest_offset);
                }
                entries.insert(loaded.id.clone(), loaded);
            }
        }
        Ok(())
    }

    async fn persist(&self, id: &str) -> std::io::Result<()> {
        let entries = self.entries.lock().await;
        if let Some(entry) = entries.get(id) {
            self.persist_entry(entry).await?;
        }
        Ok(())
    }

    async fn persist_entry(&self, entry: &Entry) -> std::io::Result<()> {
        let bytes = serde_json::to_vec(entry).map_err(std::io::Error::other)?;
        let path = metadata_path(&self.config.dir, &entry.id);
        let temp = path.with_extension("json.tmp");
        tokio::fs::write(&temp, bytes).await?;
        tokio::fs::rename(&temp, &path).await
    }
}

fn retained_bytes(entry: &Entry) -> u64 {
    let span = entry.total_bytes.saturating_sub(entry.earliest_offset);
    let gaps: u64 = entry
        .gaps
        .iter()
        .filter_map(|gap| {
            let start = gap.from_offset.max(entry.earliest_offset);
            let end = gap.to_offset.min(entry.total_bytes);
            (end > start).then_some(end - start)
        })
        .sum();
    span.saturating_sub(gaps)
}

fn open_result(entry: &Entry) -> TranscriptOpenResult {
    TranscriptOpenResult {
        path: entry.path.clone(),
        received_offset: entry.total_bytes,
        total_bytes: entry.total_bytes,
        earliest_offset: entry.earliest_offset,
        status: entry.status.clone(),
    }
}

fn metadata_path(dir: &Path, id: &str) -> PathBuf {
    dir.join(format!("session-{id}.json"))
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_millis() as u64)
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::{TranscriptConfig, TranscriptGapReason, TranscriptStore};
    use std::time::Duration;

    fn config(root: &std::path::Path) -> TranscriptConfig {
        TranscriptConfig {
            dir: root.to_path_buf(),
            per_session_bytes: 32,
            max_entries: 2,
            total_bytes: 64,
            ttl: Duration::from_secs(3600),
        }
    }

    #[tokio::test]
    async fn append_and_read_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("s1", "running").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        store.append("s1", 5, b" world").await.unwrap();
        let entries = store.entries().await;
        assert_eq!(entries[0].total_bytes, 11);
        assert_eq!(store.read("s1", 6, 16).await.unwrap(), b"world");
        assert_eq!(opened.path.file_name().unwrap(), "session-s1.log");
    }

    #[tokio::test]
    async fn duplicate_append_is_idempotent() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("s1", "running").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        store.append("s1", 3, b"lo world").await.unwrap();
        assert_eq!(store.read("s1", 0, 64).await.unwrap(), b"hello world");
    }

    #[tokio::test]
    async fn per_session_rotation_keeps_quota_and_records_no_gap() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("s1", "running").await.unwrap();
        let rotations = store
            .append("s1", 0, "aé".repeat(20).as_bytes())
            .await
            .unwrap();
        assert_eq!(rotations.len(), 1);
        assert!(rotations[0].freed_bytes > 0);
        let entries = store.entries().await;
        assert!(entries[0].earliest_offset > 0);
        let bytes = store.read("s1", 0, 128).await.unwrap();
        assert!(std::str::from_utf8(&bytes).is_ok());
        assert!(store.entries().await[0].total_bytes - entries[0].earliest_offset <= 32);
        assert!(
            store
                .entries
                .lock()
                .await
                .get("s1")
                .unwrap()
                .gaps
                .is_empty()
        );
    }

    #[tokio::test]
    async fn total_cap_evicts_finished_entries_first() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("done-old", "exited").await.unwrap();
        store.append("done-old", 0, &[b'x'; 32]).await.unwrap();
        store.open_session("done-new", "exited").await.unwrap();
        store.append("done-new", 0, &[b'z'; 32]).await.unwrap();
        store.open_session("live", "running").await.unwrap();
        store.append("live", 0, &[b'y'; 32]).await.unwrap();
        let ids: Vec<String> = store
            .entries()
            .await
            .into_iter()
            .map(|entry| {
                entry
                    .path
                    .file_name()
                    .unwrap()
                    .to_string_lossy()
                    .into_owned()
            })
            .collect();
        assert_eq!(
            ids.iter().filter(|id| id.contains("done-")).count(),
            1,
            "one finished entry should be evicted first: {ids:?}"
        );
        assert!(ids.iter().any(|id| id.contains("live")));
    }

    #[tokio::test]
    async fn metadata_reloads_offsets() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("s1", "running").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        drop(store);
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.entries().await[0].total_bytes, 5);
    }

    #[test]
    fn gap_reason_uses_expected_wire_name() {
        let json = serde_json::to_string(&TranscriptGapReason::TranscriptTrim).unwrap();
        assert_eq!(json, "\"transcript_trim\"");
    }
}
