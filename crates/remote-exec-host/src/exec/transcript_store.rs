//! Agent-facing transcript store on the local endpoint.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use remote_exec_proto::wire_contract::{BrokerCompletion, SourceOutcome, TranscriptSeal};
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
    SinkOutage,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TranscriptOpenResult {
    pub path: PathBuf,
    pub received_offset: u64,
    pub total_bytes: u64,
    pub earliest_offset: u64,
    pub seal: Option<TranscriptSeal>,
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
    seal: Option<TranscriptSeal>,
    created_at_ms: u64,
    last_touched_ms: u64,
    gaps: Vec<TranscriptGap>,
    /// Actual pending output I/O, never a second persisted state decision.
    #[serde(skip)]
    output: Option<Arc<Mutex<TranscriptOutput>>>,
}

/// The actual output resource retains a deferred write failure after its first
/// observer consumes Tokio's error, so a later seal cannot misreport success.
#[derive(Debug)]
enum TranscriptOutput {
    Open(tokio::fs::File),
    Failed(std::io::ErrorKind, String),
}

impl TranscriptOutput {
    fn failed(&self) -> bool {
        matches!(self, Self::Failed(..))
    }

    async fn write(&mut self, bytes: &[u8]) -> std::io::Result<()> {
        let result = match self {
            Self::Open(file) => file.write_all(bytes).await,
            Self::Failed(kind, message) => return Err(std::io::Error::new(*kind, message.clone())),
        };
        self.observe(result)
    }

    async fn flush(&mut self) -> std::io::Result<()> {
        let result = match self {
            Self::Open(file) => file.flush().await,
            Self::Failed(kind, message) => return Err(std::io::Error::new(*kind, message.clone())),
        };
        self.observe(result)
    }

    fn observe(&mut self, result: std::io::Result<()>) -> std::io::Result<()> {
        if let Err(error) = &result {
            *self = Self::Failed(error.kind(), error.to_string());
        }
        result
    }
}

/// One contiguous retained payload range in source logical coordinates.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranscriptReadChunk {
    pub from_offset: u64,
    pub file_offset: u64,
    pub total_bytes: u64,
    pub bytes: Vec<u8>,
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

    pub async fn open_session(&self, id: &str) -> std::io::Result<TranscriptOpenResult> {
        let mut entries = self.entries.lock().await;
        if let Some(entry) = entries.get_mut(id) {
            entry.last_touched_ms = now_ms();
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
            seal: None,
            created_at_ms: now,
            last_touched_ms: now,
            gaps: Vec::new(),
            output: Some(Arc::new(Mutex::new(TranscriptOutput::Open(file)))),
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
                seal: None,
                created_at_ms: now_ms(),
                last_touched_ms: now_ms(),
                gaps: Vec::new(),
                output: None,
            });
            entry.last_touched_ms = now_ms();
            if entry.seal.is_some() {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "cannot append to a sealed transcript",
                ));
            }
            if from_offset > entry.total_bytes {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "transcript append starts past the current end",
                ));
            }
            let skip = (entry.total_bytes - from_offset).min(bytes.len() as u64) as usize;
            if skip < bytes.len() {
                if entry.output.is_none() {
                    let file = tokio::fs::OpenOptions::new()
                        .append(true)
                        .open(&entry.path)
                        .await?;
                    entry.output = Some(Arc::new(Mutex::new(TranscriptOutput::Open(file))));
                }
                entry
                    .output
                    .as_ref()
                    .expect("opened output")
                    .lock()
                    .await
                    .write(&bytes[skip..])
                    .await?;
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
        let target = logical_offset(entry, max_free);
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
        Ok(self.read_chunk(id, from_offset, max_bytes).await?.bytes)
    }

    pub async fn read_chunk(
        &self,
        id: &str,
        from_offset: u64,
        max_bytes: usize,
    ) -> std::io::Result<TranscriptReadChunk> {
        let entries = self.entries.lock().await;
        let entry = entries.get(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        if let Some(output) = &entry.output {
            output.lock().await.flush().await?;
        }
        let mut from = from_offset.clamp(entry.earliest_offset, entry.total_bytes);
        for gap in &entry.gaps {
            if gap.from_offset <= from && from < gap.to_offset {
                from = gap.to_offset;
            }
        }
        let end = entry
            .gaps
            .iter()
            .find(|gap| gap.from_offset > from)
            .map_or(entry.total_bytes, |gap| gap.from_offset);
        let available = end.saturating_sub(from).min(max_bytes as u64) as usize;
        let file_offset = physical_offset(entry, from);
        let mut file = tokio::fs::File::open(&entry.path).await?;
        file.seek(std::io::SeekFrom::Start(file_offset)).await?;
        let mut bytes = vec![0u8; available];
        file.read_exact(&mut bytes).await?;
        Ok(TranscriptReadChunk {
            from_offset: from,
            file_offset,
            total_bytes: entry.total_bytes,
            bytes,
        })
    }

    /// Save a missing logical suffix before acknowledging its source cursor.
    /// A replayed gap cannot overwrite an already archived prefix.
    pub async fn record_gap(
        &self,
        id: &str,
        from_offset: u64,
        to_offset: u64,
        reason: TranscriptGapReason,
    ) -> std::io::Result<()> {
        let mut entries = self.entries.lock().await;
        let entry = entries.get_mut(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        if entry.seal.is_some() {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "cannot add a gap to a sealed transcript",
            ));
        }
        if from_offset > entry.total_bytes || to_offset < from_offset {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "transcript gap is not contiguous with the logical end",
            ));
        }
        if to_offset > entry.total_bytes {
            let from = entry.total_bytes;
            if let Some(last) = entry
                .gaps
                .last_mut()
                .filter(|gap| gap.to_offset == from && gap.reason == reason)
            {
                last.to_offset = to_offset;
            } else {
                entry.gaps.push(TranscriptGap {
                    from_offset: from,
                    to_offset,
                    reason,
                });
            }
            entry.total_bytes = to_offset;
        }
        entry.last_touched_ms = now_ms();
        self.persist_entry(entry).await
    }

    /// Current `(earliest_offset, total_bytes)` for a transcript.
    pub async fn offsets(&self, id: &str) -> std::io::Result<(u64, u64)> {
        let entries = self.entries.lock().await;
        let entry = entries.get(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        Ok((entry.earliest_offset, entry.total_bytes))
    }

    pub async fn seal(&self, id: &str, seal: &TranscriptSeal) -> std::io::Result<()> {
        let mut entries = self.entries.lock().await;
        let entry = entries.get_mut(id).ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript")
        })?;
        if let Some(existing) = &entry.seal {
            if existing != seal {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "transcript already has a different completion",
                ));
            }
            return self.persist_entry(entry).await;
        }
        if seal.captured_through != entry.total_bytes {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "transcript seal cursor does not match captured output",
            ));
        }
        if let BrokerCompletion::Captured(terminal) = &seal.completion {
            let valid = match terminal.outcome {
                SourceOutcome::Exited(_) => seal.captured_through == terminal.final_offset,
                SourceOutcome::CaptureFailed(_) => seal.captured_through <= terminal.final_offset,
            };
            if !valid {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "transcript seal does not match source terminal boundary",
                ));
            }
        }
        let mut sealed = entry.clone();
        if let Some(output) = &entry.output {
            output.lock().await.flush().await?;
        }
        sealed.output = None;
        sealed.seal = Some(seal.clone());
        sealed.last_touched_ms = now_ms();
        self.persist_entry(&sealed).await?;
        *entry = sealed;
        Ok(())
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
                .aligned_offset(entry, logical_offset(entry, needed))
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
        if let Some(output) = &entry.output {
            output.lock().await.flush().await?;
        }
        entry.output.take();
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
        let physical = physical_offset(entry, offset.min(entry.total_bytes));
        if physical >= retained_bytes(entry) {
            return Ok(entry.total_bytes);
        }
        let start = physical.saturating_sub(3);
        let mut file = tokio::fs::File::open(&entry.path).await?;
        file.seek(std::io::SeekFrom::Start(start)).await?;
        let mut buffer = vec![0u8; (physical - start + 1) as usize];
        file.read_exact(&mut buffer).await?;
        for candidate in (start..=physical).rev() {
            if buffer[(candidate - start) as usize] & 0xC0 != 0x80 {
                return Ok(logical_offset(entry, candidate));
            }
        }
        Ok(entry.earliest_offset)
    }

    async fn trim_entry(&self, entry: &Entry, from_offset: u64) -> std::io::Result<()> {
        let temp_path = entry.path.with_extension("log.tmp");
        let mut source = tokio::fs::File::open(&entry.path).await?;
        source
            .seek(std::io::SeekFrom::Start(physical_offset(
                entry,
                from_offset,
            )))
            .await?;
        let mut temp = tokio::fs::File::create(&temp_path).await?;
        let mut remaining =
            retained_bytes(entry).saturating_sub(physical_offset(entry, from_offset));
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
            let mut discardable: Option<&Entry> = None;
            for entry in entries.values() {
                if retention_ready(entry).await
                    && discardable
                        .is_none_or(|previous| entry.last_touched_ms < previous.last_touched_ms)
                {
                    discardable = Some(entry);
                }
            }
            let (victim, discard) = if let Some(entry) = discardable {
                (entry.id.clone(), true)
            } else if let Some(entry) = entries.values().min_by_key(|entry| entry.last_touched_ms) {
                (entry.id.clone(), false)
            } else {
                break;
            };
            if discard {
                let entry = entries.get(&victim).expect("selected archive victim");
                let freed = retained_bytes(entry);
                self.remove_entry_files(entry).await?;
                entries.remove(&victim);
                rotations.push(TranscriptRotation {
                    session_id: victim,
                    freed_bytes: freed,
                    removed: true,
                });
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
                .aligned_offset(entry, logical_offset(entry, needed))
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
        let mut expired = Vec::new();
        for entry in entries.values() {
            if now.saturating_sub(entry.last_touched_ms) > ttl_ms && retention_ready(entry).await {
                expired.push(entry.id.clone());
            }
        }
        for id in expired {
            if let Some(entry) = entries.get(&id) {
                self.remove_entry_files(entry).await?;
                entries.remove(&id);
            }
        }
        Ok(())
    }

    async fn remove_entry_files(&self, entry: &Entry) -> std::io::Result<()> {
        // A Failed resource has already closed its file; a sealed entry has no
        // writer. Keep the entry and quota until both actual removals succeed.
        for path in [&entry.path, &metadata_path(&self.config.dir, &entry.id)] {
            match tokio::fs::remove_file(path).await {
                Ok(()) => {}
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
                Err(error) => return Err(error),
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

async fn retention_ready(entry: &Entry) -> bool {
    if entry.seal.is_some() {
        return true;
    }
    match &entry.output {
        Some(output) => output.lock().await.failed(),
        None => false,
    }
}

fn physical_offset(entry: &Entry, logical: u64) -> u64 {
    let end = logical.clamp(entry.earliest_offset, entry.total_bytes);
    let missing: u64 = entry
        .gaps
        .iter()
        .map(|gap| {
            gap.to_offset
                .min(end)
                .saturating_sub(gap.from_offset.max(entry.earliest_offset).min(end))
        })
        .sum();
    end - entry.earliest_offset - missing
}

fn logical_offset(entry: &Entry, physical: u64) -> u64 {
    let mut logical = entry.earliest_offset.saturating_add(physical);
    for gap in &entry.gaps {
        if gap.from_offset <= logical {
            logical = logical.saturating_add(
                gap.to_offset
                    .saturating_sub(gap.from_offset.max(entry.earliest_offset)),
            );
        } else {
            break;
        }
    }
    logical.min(entry.total_bytes)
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
        seal: entry.seal.clone(),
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

    fn completed_seal(offset: u64) -> remote_exec_proto::wire_contract::TranscriptSeal {
        use remote_exec_proto::wire_contract::*;
        TranscriptSeal {
            completion: BrokerCompletion::Captured(SourceTerminal {
                final_offset: offset,
                outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                wall_time_ms: 1,
            }),
            captured_through: offset,
            close_cause: None,
        }
    }

    async fn failed_archive(
        store: &TranscriptStore,
        id: &str,
        bytes: &[u8],
    ) -> super::TranscriptOpenResult {
        let opened = store.open_session(id).await.unwrap();
        let readonly = tokio::fs::File::from_std(std::fs::File::open(&opened.path).unwrap());
        store.entries.lock().await.get_mut(id).unwrap().output = Some(std::sync::Arc::new(
            tokio::sync::Mutex::new(super::TranscriptOutput::Open(readonly)),
        ));
        store.append(id, 0, bytes).await.unwrap();
        assert!(
            store
                .seal(id, &completed_seal(bytes.len() as u64))
                .await
                .is_err(),
            "the actual deferred write failure must remain observable"
        );
        opened
    }

    #[tokio::test]
    async fn failed_archive_is_reclaimed_under_quota_without_restarting_the_store() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 8;
        limits.max_entries = 1;
        limits.total_bytes = 8;
        let store = TranscriptStore::open(limits).await.unwrap();
        let failed = failed_archive(&store, "failed", b"unsaved!").await;
        assert!(store.open_session("failed").await.unwrap().seal.is_none());
        assert!(store.append("failed", 8, b"still-failed").await.is_err());
        let healthy = store.open_session("healthy").await.unwrap();
        let rotations = store.append("healthy", 0, b"new-data").await.unwrap();
        assert_eq!(
            rotations,
            vec![super::TranscriptRotation {
                session_id: "failed".into(),
                freed_bytes: 8,
                removed: true,
            }]
        );
        assert!(store.offsets("failed").await.is_err());
        assert!(!failed.path.exists());
        assert!(!super::metadata_path(root.path(), "failed").exists());
        store.seal("healthy", &completed_seal(8)).await.unwrap();
        assert_eq!(std::fs::read(healthy.path).unwrap(), b"new-data");
    }

    #[tokio::test]
    async fn failed_archive_deletion_error_keeps_the_entry_until_actual_removal() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 8;
        limits.max_entries = 1;
        limits.total_bytes = 8;
        let store = TranscriptStore::open(limits).await.unwrap();
        let failed = failed_archive(&store, "failed", b"unsaved!").await;
        std::fs::remove_file(&failed.path).unwrap();
        std::fs::create_dir(&failed.path).unwrap();
        store.open_session("healthy").await.unwrap();
        assert!(store.append("healthy", 0, b"new-data").await.is_err());
        assert!(
            store.offsets("failed").await.is_ok(),
            "failed physical deletion cannot release quota"
        );
        assert!(
            store.seal("failed", &completed_seal(8)).await.is_err(),
            "failure remains sticky while retained"
        );
        std::fs::remove_dir(&failed.path).unwrap();
        let rotations = store.append("healthy", 0, b"new-data").await.unwrap();
        assert_eq!(
            rotations,
            vec![super::TranscriptRotation {
                session_id: "failed".into(),
                freed_bytes: 8,
                removed: true
            }]
        );
        store.seal("healthy", &completed_seal(8)).await.unwrap();
    }

    #[tokio::test]
    async fn failed_archive_is_inactive_for_ttl_without_sealing_or_deleting_a_live_writer() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let failed = failed_archive(&store, "failed", b"broken").await;
        let live = store.open_session("live").await.unwrap();
        {
            let mut entries = store.entries.lock().await;
            entries.get_mut("failed").unwrap().last_touched_ms = 0;
            entries.get_mut("live").unwrap().last_touched_ms = 0;
        }
        store.cleanup_expired().await.unwrap();
        assert!(store.offsets("failed").await.is_err());
        assert!(!failed.path.exists());
        assert!(live.path.exists());
        assert!(store.open_session("live").await.unwrap().seal.is_none());
        store.append("live", 0, b"usable").await.unwrap();
        store.seal("live", &completed_seal(6)).await.unwrap();
    }

    #[tokio::test]
    async fn seal_preserves_typed_completion_and_accepts_only_the_same_retry() {
        use remote_exec_proto::wire_contract::*;
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let store = TranscriptStore::open(config.clone()).await.unwrap();
        store.open_session("typed").await.unwrap();
        store.append("typed", 0, b"pre").await.unwrap();
        let seal = TranscriptSeal {
            completion: BrokerCompletion::SourceLost(ExecSourceLost {
                reason: ExecLossReason::ReplayUnavailable,
                error: Some(super::super::session::output_pump::domain_to_wire(
                    remote_exec_proto::error::Error::new(
                        remote_exec_proto::rpc::RpcErrorCode::FileReadFailed,
                        "replay unavailable",
                    ),
                )),
                known_terminal: Some(SourceTerminal {
                    final_offset: 8,
                    outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
                    wall_time_ms: 5,
                }),
            }),
            captured_through: 3,
            close_cause: Some(ExecCloseCause::Abandoned),
        };
        store.seal("typed", &seal).await.unwrap();
        store.seal("typed", &seal).await.unwrap();
        let mut conflicting = seal.clone();
        conflicting.close_cause = Some(ExecCloseCause::CapacityEvicted);
        assert!(store.seal("typed", &conflicting).await.is_err());
        assert!(store.append("typed", 3, b"more").await.is_err());
        assert!(
            store
                .record_gap("typed", 3, 8, TranscriptGapReason::SinkOutage)
                .await
                .is_err()
        );
        drop(store);
        let reopened = TranscriptStore::open(config).await.unwrap();
        assert_eq!(
            reopened.open_session("typed").await.unwrap().seal,
            Some(seal)
        );
        assert_eq!(reopened.read("typed", 0, 99).await.unwrap(), b"pre");
    }

    #[tokio::test]
    async fn zero_output_seal_validates_capture_cursor_and_survives_reopen() {
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let store = TranscriptStore::open(config.clone()).await.unwrap();
        store.open_session("zero").await.unwrap();
        assert!(store.seal("zero", &completed_seal(1)).await.is_err());
        assert!(store.open_session("zero").await.unwrap().seal.is_none());
        let seal = completed_seal(0);
        store.seal("zero", &seal).await.unwrap();
        drop(store);
        assert_eq!(
            TranscriptStore::open(config)
                .await
                .unwrap()
                .open_session("zero")
                .await
                .unwrap()
                .seal,
            Some(seal)
        );
    }

    #[tokio::test]
    async fn failed_seal_persistence_cannot_publish_an_in_memory_completion() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("fault").await.unwrap();
        let temporary = super::metadata_path(root.path(), "fault").with_extension("json.tmp");
        std::fs::create_dir(&temporary).unwrap();
        let seal = completed_seal(0);
        assert!(store.seal("fault", &seal).await.is_err());
        std::fs::remove_dir(temporary).unwrap();
        assert!(store.open_session("fault").await.unwrap().seal.is_none());
        store.seal("fault", &seal).await.unwrap();
        assert_eq!(store.open_session("fault").await.unwrap().seal, Some(seal));
    }

    #[tokio::test]
    async fn seal_waits_for_pending_output_and_retains_a_real_deferred_write_error() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("output-fault").await.unwrap();
        let readonly = tokio::fs::File::from_std(std::fs::File::open(&opened.path).unwrap());
        store
            .entries
            .lock()
            .await
            .get_mut("output-fault")
            .unwrap()
            .output = Some(std::sync::Arc::new(tokio::sync::Mutex::new(
            super::TranscriptOutput::Open(readonly),
        )));
        store.append("output-fault", 0, b"pending").await.unwrap();
        let seal = completed_seal(7);
        assert!(store.seal("output-fault", &seal).await.is_err());
        assert!(
            store.seal("output-fault", &seal).await.is_err(),
            "observing a deferred error once cannot make a later seal succeed"
        );
        assert!(
            store
                .open_session("output-fault")
                .await
                .unwrap()
                .seal
                .is_none()
        );
        assert_eq!(std::fs::metadata(opened.path).unwrap().len(), 0);
        let good = store.open_session("good").await.unwrap();
        store.append("good", 0, b"written").await.unwrap();
        store.seal("good", &completed_seal(7)).await.unwrap();
        assert_eq!(std::fs::read(good.path).unwrap(), b"written");
    }

    #[tokio::test]
    async fn rotation_closes_the_previous_writer_before_later_appends() {
        let root = tempfile::tempdir().unwrap();
        let mut config = config(root.path());
        config.per_session_bytes = 4;
        let store = TranscriptStore::open(config).await.unwrap();
        store.open_session("rotate").await.unwrap();
        for (offset, bytes) in [(0, b"abc"), (3, b"def"), (6, b"ghi")] {
            store.append("rotate", offset, bytes).await.unwrap();
        }
        store.seal("rotate", &completed_seal(9)).await.unwrap();
        assert_eq!(store.read("rotate", 0, 99).await.unwrap(), b"fghi");
    }

    #[tokio::test]
    async fn logical_gaps_preserve_prefix_and_map_physical_reads_after_reopen() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("gap").await.unwrap();
        store.append("gap", 0, b"pre").await.unwrap();
        store
            .record_gap("gap", 3, 100, TranscriptGapReason::ReplayOverflow)
            .await
            .unwrap();
        store.append("gap", 100, b"END").await.unwrap();
        store
            .record_gap("gap", 3, 100, TranscriptGapReason::ReplayOverflow)
            .await
            .unwrap();
        store.append("gap", 100, b"END").await.unwrap();
        assert_eq!(std::fs::read(&opened.path).unwrap(), b"preEND");
        let prefix = store.read_chunk("gap", 0, 1000).await.unwrap();
        assert_eq!(
            (prefix.from_offset, prefix.file_offset, prefix.total_bytes),
            (0, 0, 103)
        );
        assert_eq!(prefix.bytes, b"pre");
        let tail = store.read_chunk("gap", 50, 1000).await.unwrap();
        assert_eq!(
            (tail.from_offset, tail.file_offset, tail.total_bytes),
            (100, 3, 103)
        );
        assert_eq!(tail.bytes, b"END");
        let seal = remote_exec_proto::wire_contract::TranscriptSeal {
            completion: remote_exec_proto::wire_contract::BrokerCompletion::Captured(
                remote_exec_proto::wire_contract::SourceTerminal {
                    final_offset: 103,
                    outcome: remote_exec_proto::wire_contract::SourceOutcome::Exited(
                        remote_exec_proto::wire_contract::ProcessExit::Code(0),
                    ),
                    wall_time_ms: 1,
                },
            ),
            captured_through: 103,
            close_cause: None,
        };
        store.seal("gap", &seal).await.unwrap();
        drop(store);
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("gap").await.unwrap();
        assert_eq!(
            (opened.received_offset, opened.seal.as_ref()),
            (103, Some(&seal))
        );
        assert_eq!(store.read_chunk("gap", 3, 100).await.unwrap().bytes, b"END");
    }

    #[tokio::test]
    async fn gap_without_tail_advances_cursor_without_consuming_quota() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("empty-gap").await.unwrap();
        store
            .record_gap(
                "empty-gap",
                0,
                1_000_000,
                TranscriptGapReason::ReplayOverflow,
            )
            .await
            .unwrap();
        assert_eq!(store.offsets("empty-gap").await.unwrap(), (0, 1_000_000));
        assert!(std::fs::read(opened.path).unwrap().is_empty());
        let chunk = store.read_chunk("empty-gap", 0, 32).await.unwrap();
        assert_eq!((chunk.from_offset, chunk.file_offset), (1_000_000, 0));
        assert!(chunk.bytes.is_empty());
        assert_eq!(store.rotate_for_quota("empty-gap", 10).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn rotation_counts_payload_bytes_across_a_logical_gap() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 4;
        let store = TranscriptStore::open(limits).await.unwrap();
        let opened = store.open_session("rotate-gap").await.unwrap();
        store.append("rotate-gap", 0, b"A").await.unwrap();
        store
            .record_gap("rotate-gap", 1, 100, TranscriptGapReason::ReplayOverflow)
            .await
            .unwrap();
        let rotations = store.append("rotate-gap", 100, b"BCDE").await.unwrap();
        assert_eq!(rotations[0].freed_bytes, 1);
        assert_eq!(store.offsets("rotate-gap").await.unwrap(), (100, 104));
        assert_eq!(std::fs::read(opened.path).unwrap(), b"BCDE");
        let read = store.read_chunk("rotate-gap", 0, 32).await.unwrap();
        assert_eq!((read.from_offset, read.file_offset), (100, 0));
        assert_eq!(read.bytes, b"BCDE");
    }

    #[tokio::test]
    async fn append_and_read_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("s1").await.unwrap();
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
        store.open_session("s1").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        store.append("s1", 3, b"lo world").await.unwrap();
        assert_eq!(store.read("s1", 0, 64).await.unwrap(), b"hello world");
    }

    #[tokio::test]
    async fn per_session_rotation_keeps_quota_and_records_no_gap() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.open_session("s1").await.unwrap();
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
        store.open_session("done-old").await.unwrap();
        store.append("done-old", 0, &[b'x'; 32]).await.unwrap();
        store.seal("done-old", &completed_seal(32)).await.unwrap();
        store.open_session("done-new").await.unwrap();
        store.append("done-new", 0, &[b'z'; 32]).await.unwrap();
        store.seal("done-new", &completed_seal(32)).await.unwrap();
        store.open_session("live").await.unwrap();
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
        store.open_session("s1").await.unwrap();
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
