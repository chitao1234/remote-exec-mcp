//! Agent-facing transcript store on the local endpoint.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use remote_exec_proto::generated::store_layouts::rust_transcript as layout;
use remote_exec_proto::id_tlv::store::{self, Record};
use remote_exec_proto::wire_contract::{BrokerCompletion, SourceOutcome, TranscriptSeal};

// Rust and C++ use separate private layouts. Retention age is recovered from
// filesystem mtimes rather than a second persisted clock.
use serde::{Deserialize, Serialize};
use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};
use tokio::sync::Mutex;

pub use super::transcript_config::TranscriptConfig;

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TranscriptGap {
    pub from_offset: u64,
    pub to_offset: u64,
    pub reason: TranscriptGapReason,
    #[serde(skip)]
    marker_bytes: u64,
    #[serde(skip)]
    persistent_fields: Record,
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
    pub gaps: Vec<TranscriptGap>,
}

/// Bytes reclaimed by local transcript rotation.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranscriptRotation {
    pub broker_id: String,
    pub session_id: String,
    pub freed_bytes: u64,
    pub removed: bool,
}

#[derive(Debug)]
pub struct TranscriptAppendResult {
    pub through_offset: u64,
    pub earliest_offset: u64,
    pub rotations: Vec<TranscriptRotation>,
}

#[derive(Debug)]
struct Entry {
    id: String,
    path: PathBuf,
    total_bytes: u64,
    earliest_offset: u64,
    seal: Option<TranscriptSeal>,
    last_touched_ms: u64,
    gaps: Vec<TranscriptGap>,
    gap_markers: u8,
    schema_minor: u16,
    persistent_fields: Record,
    output: Option<TranscriptOutput>,
    removed: bool,
    // A failed structural checkpoint is retried before any further payload.
    checkpoint_pending: bool,
    // Present only while accepted file work may outlive its waiting future.
    pending_append_end: Option<u64>,
}

/// One operation owner holds the file and its error together with all offsets.
/// There is no file mutex nested inside the archive operation mutex.
#[derive(Debug)]
enum TranscriptOutput {
    Open(tokio::fs::File),
    Failed(std::io::ErrorKind, String),
}

impl TranscriptOutput {
    async fn write(&mut self, bytes: &[u8]) -> std::io::Result<()> {
        let result = match self {
            Self::Open(file) => match file.write_all(bytes).await {
                Ok(()) => file.flush().await,
                Err(error) => Err(error),
            },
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

struct Archive {
    operation: Arc<Mutex<Entry>>,
    // Read-only projections for quota selection: updated by the operation
    // owner, never used as the authority for reading, appending or sealing.
    retained: std::sync::atomic::AtomicU64,
    touched: std::sync::atomic::AtomicU64,
    inactive: std::sync::atomic::AtomicBool,
    total: Arc<std::sync::atomic::AtomicU64>,
    owner_total: Arc<std::sync::atomic::AtomicU64>,
    // Diagnostics belong to this archive's maintenance, not its write result.
    maintenance_failure: std::sync::Mutex<Option<String>>,
}

impl Archive {
    fn new(
        entry: Entry,
        total: Arc<std::sync::atomic::AtomicU64>,
        owner_total: Arc<std::sync::atomic::AtomicU64>,
    ) -> Self {
        total.fetch_add(retained_bytes(&entry), std::sync::atomic::Ordering::Relaxed);
        owner_total.fetch_add(retained_bytes(&entry), std::sync::atomic::Ordering::Relaxed);
        Self {
            retained: std::sync::atomic::AtomicU64::new(retained_bytes(&entry)),
            touched: std::sync::atomic::AtomicU64::new(entry.last_touched_ms),
            inactive: std::sync::atomic::AtomicBool::new(retention_ready(&entry)),
            operation: Arc::new(Mutex::new(entry)),
            total,
            owner_total,
            maintenance_failure: std::sync::Mutex::new(None),
        }
    }

    fn maintenance_failed(&self, id: &TranscriptKey, operation: &str, error: &std::io::Error) {
        // Owner quota and global retention may reach the same failed cleanup.
        // Their scheduling labels must not turn it into alternating warnings.
        let reason = error.to_string();
        let mut previous = self
            .maintenance_failure
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        if previous.as_ref() != Some(&reason) {
            tracing::warn!(session_id = %id, %operation, %reason, "transcript maintenance failed; retaining cleanup ownership");
            *previous = Some(reason);
        }
    }

    fn maintenance_recovered(&self, id: &TranscriptKey) {
        if self
            .maintenance_failure
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .is_some()
        {
            tracing::info!(session_id = %id, "transcript maintenance recovered");
        }
    }

    fn publish(&self, entry: &Entry) {
        use std::sync::atomic::Ordering::Relaxed;
        let retained = if entry.removed {
            0
        } else {
            retained_bytes(entry)
        };
        let previous = self.retained.swap(retained, Relaxed);
        if retained >= previous {
            self.total.fetch_add(retained - previous, Relaxed);
            self.owner_total.fetch_add(retained - previous, Relaxed);
        } else {
            self.total.fetch_sub(previous - retained, Relaxed);
            self.owner_total.fetch_sub(previous - retained, Relaxed);
        }
        // A cancelled maintenance waiter may leave the removed entry in the
        // catalog. A zero touch projection makes the next pass finalize that
        // receipt before the ID can be reused; payload quota is already freed.
        self.touched.store(
            if entry.removed {
                0
            } else {
                entry.last_touched_ms
            },
            Relaxed,
        );
        self.inactive.store(retention_ready(entry), Relaxed);
    }
}

/// One contiguous retained payload range in source logical coordinates.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranscriptReadChunk {
    pub earliest_offset: u64,
    pub from_offset: u64,
    pub file_offset: u64,
    pub total_bytes: u64,
    pub bytes: Vec<u8>,
}

#[derive(Clone)]
pub struct TranscriptStore {
    root: Arc<TranscriptRoot>,
    broker_id: Arc<str>,
    owner_total: Arc<std::sync::atomic::AtomicU64>,
}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
struct TranscriptKey {
    broker_id: String,
    session_id: String,
}

impl std::fmt::Display for TranscriptKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}/{}", self.broker_id, self.session_id)
    }
}

struct TranscriptRoot {
    _directory_lock: crate::state_lock::StateLock,
    single_broker: Option<String>,
    config: TranscriptConfig,
    // Lock order: look up/clone an Archive, release the catalog, then acquire
    // its operation mutex. Never hold two archive mutexes or catalog + archive.
    entries: Mutex<HashMap<TranscriptKey, Arc<Archive>>>,
    // This lock is used only to bind a scope or load existing directories.
    // Appends update the counters already held by the archive, without it.
    owners: std::sync::Mutex<HashMap<String, Arc<std::sync::atomic::AtomicU64>>>,
    max_bytes_per_broker: u64,
    retained: Arc<std::sync::atomic::AtomicU64>,
    count: std::sync::atomic::AtomicUsize,
    next_maintenance_ms: std::sync::atomic::AtomicU64,
}

impl TranscriptStore {
    pub async fn open(config: TranscriptConfig) -> std::io::Result<Self> {
        // A standalone broker already owns its store's total budget. Daemons
        // explicitly select the per-broker budget when opening their shared root.
        Self::open_with_owner_limit(config, u64::MAX).await
    }

    pub async fn open_with_owner_limit(
        config: TranscriptConfig,
        max_bytes_per_broker: u64,
    ) -> std::io::Result<Self> {
        Self::open_root(config, max_bytes_per_broker, None).await
    }

    /// A broker owns this root directly; its identity is bound once in owner.tlv.
    pub async fn open_for_broker(
        config: TranscriptConfig,
        broker_id: &str,
    ) -> std::io::Result<Self> {
        validate_broker_id(broker_id)?;
        let root = Self::open_root(config, u64::MAX, Some(broker_id.to_string())).await?;
        root.for_broker(broker_id)
    }

    async fn open_root(
        config: TranscriptConfig,
        max_bytes_per_broker: u64,
        single_broker: Option<String>,
    ) -> std::io::Result<Self> {
        config
            .validate()
            .map_err(|error| std::io::Error::new(std::io::ErrorKind::InvalidInput, error))?;
        if !config.enabled {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "exec output storage is disabled",
            ));
        }
        tokio::fs::create_dir_all(&config.dir).await?;
        let lock_dir = config.dir.clone();
        let directory_lock = tokio::task::spawn_blocking(move || {
            crate::state_lock::StateLock::acquire_named(&lock_dir, "transcr.lck")
                .map_err(std::io::Error::other)
        })
        .await
        .map_err(std::io::Error::other)??;
        if max_bytes_per_broker == 0 {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "broker transcript byte limit must be greater than zero",
            ));
        }
        let owner_total = Arc::new(std::sync::atomic::AtomicU64::new(0));
        let store = Self {
            broker_id: Arc::from(""),
            owner_total: owner_total.clone(),
            root: Arc::new(TranscriptRoot {
                _directory_lock: directory_lock,
                single_broker,
                config,
                entries: Mutex::new(HashMap::new()),
                owners: std::sync::Mutex::new(HashMap::from([(String::new(), owner_total)])),
                max_bytes_per_broker,
                retained: Arc::new(std::sync::atomic::AtomicU64::new(0)),
                count: std::sync::atomic::AtomicUsize::new(0),
                next_maintenance_ms: std::sync::atomic::AtomicU64::new(0),
            }),
        };
        store.load_existing().await?;
        store.maintain().await?;
        Ok(store)
    }

    pub fn config(&self) -> &TranscriptConfig {
        &self.root.config
    }

    pub fn for_broker(&self, broker_id: &str) -> std::io::Result<Self> {
        validate_broker_id(broker_id)?;
        if self
            .root
            .single_broker
            .as_deref()
            .is_some_and(|owner| owner != broker_id)
        {
            return Err(std::io::Error::new(
                std::io::ErrorKind::PermissionDenied,
                "transcript root belongs to another broker",
            ));
        }
        Ok(Self {
            root: self.root.clone(),
            broker_id: Arc::from(broker_id),
            owner_total: self.owner_counter(broker_id),
        })
    }

    fn owner_counter(&self, broker_id: &str) -> Arc<std::sync::atomic::AtomicU64> {
        self.root
            .owners
            .lock()
            .unwrap_or_else(|error| error.into_inner())
            .entry(broker_id.to_string())
            .or_default()
            .clone()
    }

    fn key(&self, id: &str) -> TranscriptKey {
        TranscriptKey {
            broker_id: self.broker_id.to_string(),
            session_id: id.to_string(),
        }
    }

    async fn find(&self, id: &str) -> std::io::Result<Arc<Archive>> {
        self.root
            .entries
            .lock()
            .await
            .get(&self.key(id))
            .cloned()
            .ok_or_else(|| std::io::Error::new(std::io::ErrorKind::NotFound, "unknown transcript"))
    }

    fn directory(&self) -> PathBuf {
        if self.root.single_broker.is_some() {
            self.root.config.dir.clone()
        } else {
            broker_directory(&self.root.config.dir, &self.broker_id)
        }
    }

    async fn archive(&self, id: &str, initial_offset: u64) -> std::io::Result<Arc<Archive>> {
        let mut entries = self.root.entries.lock().await;
        if entries.contains_key(&self.key(id)) {
            return Err(std::io::ErrorKind::AlreadyExists.into());
        }
        Ok(entries
            .entry(self.key(id))
            .or_insert_with(|| {
                self.root
                    .count
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                let now = now_ms();
                Arc::new(Archive::new(
                    Entry {
                        id: id.to_string(),
                        path: self.directory().join(format!("{id}.log")),
                        total_bytes: initial_offset,
                        earliest_offset: initial_offset,
                        seal: None,
                        last_touched_ms: now,
                        gaps: Vec::new(),
                        gap_markers: 1,
                        schema_minor: layout::CURRENT_MINOR,
                        persistent_fields: Record::default(),
                        output: None,
                        removed: false,
                        checkpoint_pending: false,
                        pending_append_end: None,
                    },
                    self.root.retained.clone(),
                    self.owner_total.clone(),
                ))
            })
            .clone())
    }

    async fn ensure_open(
        &self,
        archive: Arc<Archive>,
        mut entry: tokio::sync::OwnedMutexGuard<Entry>,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<Entry>> {
        if entry.removed {
            return Err(std::io::Error::new(
                std::io::ErrorKind::NotFound,
                "transcript was removed",
            ));
        }
        entry = self.recover_pending_append(archive.clone(), entry).await?;
        if entry.gap_markers == 0
            || entry.gaps.iter().any(|gap| gap.marker_bytes == 0)
            || std::fs::metadata(&entry.path)
                .is_ok_and(|metadata| metadata.len() != physical_bytes(&entry))
        {
            entry.output.take();
            let (next_entry, result) = tokio::task::spawn_blocking(move || {
                let mut entry = entry;
                let result = ensure_gap_markers(&mut entry);
                (entry, result)
            })
            .await
            .map_err(std::io::Error::other)?;
            entry = next_entry;
            result?;
            archive.publish(&entry);
        }
        if entry.output.is_none() && entry.seal.is_none() {
            tokio::fs::create_dir_all(entry.path.parent().expect("broker directory")).await?;
            let file = tokio::fs::OpenOptions::new()
                .read(true)
                .append(true)
                .open(&entry.path)
                .await
                .map_err(|error| {
                    crate::error::io_context(
                        error,
                        format!("opening transcript payload `{}`", entry.path.display()),
                    )
                })?;
            if file.metadata().await?.len() != physical_bytes(&entry) {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "transcript file does not match its cursor",
                ));
            }
            entry.output = Some(TranscriptOutput::Open(file));
        }
        if entry.checkpoint_pending {
            entry = self.checkpoint_owned(archive, entry, None).await?;
        }
        Ok(entry)
    }

    /// Recovery never creates a new offset-zero archive.
    pub async fn open_session(&self, id: &str) -> std::io::Result<TranscriptOpenResult> {
        validate_session_id(id)?;
        let archive = self.find(id).await?;
        let entry = archive.operation.clone().lock_owned().await;
        if entry.removed {
            return Err(std::io::ErrorKind::NotFound.into());
        }
        let entry = self
            .ensure_open(archive, entry)
            .await
            .map_err(missing_payload)?;
        // A missing half-pair is damage, not expiration. In particular, do not
        // rebuild at zero merely because an external unlink removed a payload.
        for path in [&entry.path, &record_metadata_path(&entry.path)] {
            tokio::fs::metadata(path).await.map_err(|error| {
                missing_payload(crate::error::io_context(
                    error,
                    format!("inspecting transcript file `{}`", path.display()),
                ))
            })?;
        }
        Ok(open_result(&entry))
    }

    pub async fn create_session(&self, id: &str) -> std::io::Result<TranscriptOpenResult> {
        self.create_at(id, 0).await
    }

    async fn create_at(
        &self,
        id: &str,
        initial_offset: u64,
    ) -> std::io::Result<TranscriptOpenResult> {
        validate_session_id(id)?;
        let path = self.directory().join(format!("{id}.log"));
        if tokio::fs::try_exists(&record_metadata_path(&path)).await? {
            return Err(std::io::ErrorKind::AlreadyExists.into());
        }
        let archive = self.archive(id, initial_offset).await?;
        let entry = archive.operation.clone().lock_owned().await;
        let owner = archive.clone();
        // File creation and its initial checkpoint have one operation owner,
        // even if a caller stops waiting while the filesystem work is running.
        let (entry, result) = tokio::task::spawn_blocking(move || {
            let mut entry = entry;
            let result = (|| {
                let file = loop {
                    std::fs::create_dir_all(entry.path.parent().expect("broker directory"))?;
                    match std::fs::OpenOptions::new()
                        .create_new(true)
                        .read(true)
                        .append(true)
                        .open(&entry.path)
                    {
                        Err(error) if error.kind() == std::io::ErrorKind::NotFound => continue,
                        result => break result?,
                    }
                };
                entry.output = Some(TranscriptOutput::Open(tokio::fs::File::from_std(file)));
                entry.checkpoint_pending = true;
                checkpoint_entry(&mut entry)
            })();
            owner.publish(&entry);
            (entry, result)
        })
        .await
        .map_err(std::io::Error::other)?;
        match result {
            Ok(()) => Ok(open_result(&entry)),
            Err(error) => {
                drop(entry);
                if error.kind() == std::io::ErrorKind::AlreadyExists {
                    self.remove_from_catalog(&self.key(id), &archive).await;
                }
                Err(error)
            }
        }
    }

    /// A known session may continue after retention removed its old archive.
    /// Only an entirely absent archive is rebuilt; a partial pair is corruption.
    pub async fn continue_session(
        &self,
        id: &str,
        from_offset: u64,
    ) -> std::io::Result<TranscriptOpenResult> {
        let (_, entry) = self.continue_owned(id, from_offset).await?;
        for path in [&entry.path, &record_metadata_path(&entry.path)] {
            tokio::fs::metadata(path).await.map_err(missing_payload)?;
        }
        Ok(open_result(&entry))
    }

    async fn continue_owned(
        &self,
        id: &str,
        from_offset: u64,
    ) -> std::io::Result<(Arc<Archive>, tokio::sync::OwnedMutexGuard<Entry>)> {
        validate_session_id(id)?;
        loop {
            let archive = match self.find(id).await {
                Ok(archive) => archive,
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                    match self.create_at(id, from_offset).await {
                        Ok(_) => {}
                        Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
                            if self.find(id).await.is_err() {
                                return Err(std::io::Error::new(
                                    std::io::ErrorKind::InvalidData,
                                    "transcript files exist without a catalog entry",
                                ));
                            }
                        }
                        Err(error) => return Err(error),
                    }
                    continue;
                }
                Err(error) => return Err(error),
            };
            let entry = archive.operation.clone().lock_owned().await;
            if entry.removed {
                drop(entry);
                self.remove_from_catalog(&self.key(id), &archive).await;
                continue;
            }
            let entry = self
                .ensure_open(archive.clone(), entry)
                .await
                .map_err(missing_payload)?;
            return Ok((archive, entry));
        }
    }

    /// Startup failures can remove their unpublished empty reservation. This
    /// never deletes output or a result which another accepted operation saved.
    pub async fn discard_empty(&self, id: &str) -> std::io::Result<()> {
        let archive = match self.find(id).await {
            Ok(archive) => archive,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(error) => return Err(error),
        };
        let entry = archive.operation.clone().lock_owned().await;
        let entry = self.recover_pending_append(archive.clone(), entry).await?;
        if entry.total_bytes != entry.earliest_offset || entry.seal.is_some() {
            return Ok(());
        }
        let entry = self.remove_owned(archive.clone(), entry).await?;
        drop(entry);
        self.remove_from_catalog(&self.key(id), &archive).await;
        Ok(())
    }

    pub async fn append(
        &self,
        id: &str,
        from_offset: u64,
        bytes: &[u8],
    ) -> std::io::Result<TranscriptAppendResult> {
        let (archive, mut entry) = self.continue_owned(id, from_offset).await?;
        let mut rotations = Vec::new();
        let through_offset;
        let earliest_offset;
        {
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
                // If this waiting future is cancelled, the owned Tokio file
                // can still finish a write. Reconcile that physical prefix
                // before another operation retries this logical range.
                entry.pending_append_end = Some(entry.total_bytes + (bytes.len() - skip) as u64);
                let result = entry
                    .output
                    .as_mut()
                    .expect("opened archive")
                    .write(&bytes[skip..])
                    .await;
                if let Err(error) = result {
                    entry.pending_append_end = None;
                    archive.publish(&entry);
                    return Err(error);
                }
                entry.total_bytes = entry.pending_append_end.take().expect("accepted append");
            }
            entry.last_touched_ms = now_ms();
            if retained_bytes(&entry) > self.root.config.per_session_bytes {
                let low =
                    self.root.config.per_session_bytes - self.root.config.per_session_bytes / 4;
                let target = self
                    .aligned_offset(
                        &entry,
                        logical_payload_offset(&entry, retained_bytes(&entry) - low),
                    )
                    .await?;
                let (owner, freed_bytes) = self.compact(archive.clone(), entry, target).await?;
                entry = owner;
                rotations.push(TranscriptRotation {
                    broker_id: self.broker_id.to_string(),
                    session_id: id.to_string(),
                    freed_bytes,
                    removed: false,
                });
            }
            archive.publish(&entry);
            through_offset = entry.total_bytes;
            earliest_offset = entry.earliest_offset;
        }
        drop(entry);
        match self.maintain_if_due().await {
            Ok(maintenance) => rotations.extend(maintenance),
            Err(error) => {
                tracing::warn!(%error, "transcript maintenance failed after committed append")
            }
        }
        Ok(TranscriptAppendResult {
            through_offset,
            earliest_offset,
            rotations,
        })
    }

    /// Quota pressure, not a delivery acknowledgement. Physical data remains a
    /// normal text file; only exceptional size pressure rewrites its prefix.
    pub async fn rotate_for_quota(&self, id: &str, max_free: u64) -> std::io::Result<u64> {
        let archive = match self.find(id).await {
            Ok(value) => value,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(0),
            Err(error) => return Err(error),
        };
        let mut entry = archive.operation.clone().lock_owned().await;
        entry = self.recover_pending_append(archive.clone(), entry).await?;
        if entry.removed {
            return Ok(0);
        }
        if entry.checkpoint_pending {
            entry = self.checkpoint_owned(archive.clone(), entry, None).await?;
        }
        let target = self
            .aligned_offset(&entry, logical_payload_offset(&entry, max_free))
            .await?;
        let (_, freed) = self.compact(archive, entry, target).await?;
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
        let archive = self.find(id).await?;
        let mut entry = archive.operation.clone().lock_owned().await;
        entry = self.recover_pending_append(archive.clone(), entry).await?;
        if entry.removed {
            return Err(std::io::Error::new(
                std::io::ErrorKind::NotFound,
                "transcript was removed",
            ));
        }
        if let Some(output) = &mut entry.output {
            let result = output.flush().await;
            if result.is_err() {
                archive.publish(&entry);
            }
            result?;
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
        let file_offset = physical_offset(&entry, from);
        let mut file = tokio::fs::File::open(&entry.path)
            .await
            .map_err(missing_payload)?;
        file.seek(std::io::SeekFrom::Start(file_offset)).await?;
        let mut bytes = Vec::with_capacity(available);
        let mut selected = file.take(available as u64);
        while selected.limit() > 0 {
            if selected.read_buf(&mut bytes).await? == 0 {
                return Err(std::io::ErrorKind::UnexpectedEof.into());
            }
        }
        Ok(TranscriptReadChunk {
            earliest_offset: entry.earliest_offset,
            from_offset: from,
            file_offset,
            total_bytes: entry.total_bytes,
            bytes,
        })
    }

    pub async fn record_gap(
        &self,
        id: &str,
        from_offset: u64,
        to_offset: u64,
        reason: TranscriptGapReason,
    ) -> std::io::Result<TranscriptOpenResult> {
        let (archive, mut entry) = self.continue_owned(id, from_offset).await?;
        if entry.removed || entry.seal.is_some() {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "cannot add a gap to a closed transcript",
            ));
        }
        if from_offset > entry.total_bytes || to_offset < from_offset {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "transcript gap is not contiguous with the logical end",
            ));
        }
        if let Some(output) = &mut entry.output {
            output.flush().await?;
        }
        if to_offset > entry.total_bytes {
            let from = entry.total_bytes;
            entry.gaps.push(TranscriptGap {
                from_offset: from,
                to_offset,
                reason,
                marker_bytes: gap_marker_len(from, to_offset, reason),
                persistent_fields: Record::default(),
            });
            entry.total_bytes = to_offset;
            entry.gap_markers = 1;
            entry.last_touched_ms = now_ms();
            let marker = gap_marker(entry.gaps.last().unwrap());
            entry = self.checkpoint_owned(archive.clone(), entry, None).await?;
            entry.output.take();
            let path = entry.path.clone();
            let owner = archive.clone();
            let (next_entry, result) = tokio::task::spawn_blocking(move || {
                let result = append_gap_marker(&path, &marker);
                owner.publish(&entry);
                (entry, result)
            })
            .await
            .map_err(std::io::Error::other)?;
            entry = next_entry;
            result?;
        }
        entry.last_touched_ms = now_ms();
        // A gap changes logical/physical mapping and must precede its ACK.
        self.checkpoint_owned(archive, entry, None)
            .await
            .map(|entry| open_result(&entry))
    }

    pub async fn offsets(&self, id: &str) -> std::io::Result<(u64, u64)> {
        let archive = self.find(id).await?;
        let mut entry = archive.operation.clone().lock_owned().await;
        entry = self.recover_pending_append(archive.clone(), entry).await?;
        if entry.removed {
            return Err(std::io::Error::new(
                std::io::ErrorKind::NotFound,
                "transcript was removed",
            ));
        }
        Ok((entry.earliest_offset, entry.total_bytes))
    }

    pub async fn seal(
        &self,
        id: &str,
        seal: &TranscriptSeal,
    ) -> std::io::Result<TranscriptOpenResult> {
        let (archive, mut entry) = self.continue_owned(id, seal.captured_through).await?;
        if let Some(existing) = &entry.seal {
            if existing != seal {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    "transcript already has a different completion",
                ));
            }
            return Ok(open_result(&entry));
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
        if let Some(output) = &mut entry.output {
            output.flush().await?;
        }
        entry.last_touched_ms = now_ms();
        self.checkpoint_owned(archive, entry, Some(seal.clone()))
            .await
            .map(|entry| open_result(&entry))
    }

    pub async fn entries(&self) -> Vec<TranscriptOpenResult> {
        let archives: Vec<_> = self.root.entries.lock().await.values().cloned().collect();
        let mut entries = Vec::with_capacity(archives.len());
        for archive in archives {
            let entry = archive.operation.clone().lock_owned().await;
            if !entry.removed {
                entries.push(open_result(&entry));
            }
        }
        entries
    }

    async fn compact(
        &self,
        archive: Arc<Archive>,
        mut entry: tokio::sync::OwnedMutexGuard<Entry>,
        target: u64,
    ) -> std::io::Result<(tokio::sync::OwnedMutexGuard<Entry>, u64)> {
        if target <= entry.earliest_offset {
            return Ok((entry, 0));
        }
        if let Some(output) = &mut entry.output {
            if let Err(error) = output.flush().await {
                archive.publish(&entry);
                return Err(error);
            }
        }
        // No pending Tokio operation remains. Closing the writer before the
        // worker starts also permits replacement on Windows. Once submitted,
        // the worker owns this very guard until data, mapping and checkpoint
        // are complete, even if its waiting caller is cancelled.
        entry.output.take();
        let (entry, result) = tokio::task::spawn_blocking(move || {
            let result = compact_entry(&mut entry, target);
            archive.publish(&entry);
            (entry, result)
        })
        .await
        .map_err(std::io::Error::other)?;
        result.map(|freed| (entry, freed))
    }

    async fn aligned_offset(&self, entry: &Entry, offset: u64) -> std::io::Result<u64> {
        let physical = physical_offset(entry, offset.min(entry.total_bytes));
        if physical >= physical_bytes(entry) {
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

    /// Share the opportunistic scan cadence with periodic callers. Quota
    /// pressure bypasses the delay; idle history does not need per-append scans.
    pub async fn maintain_if_due(&self) -> std::io::Result<Vec<TranscriptRotation>> {
        use std::sync::atomic::Ordering::Relaxed;
        let now = now_ms();
        let due = self.root.next_maintenance_ms.load(Relaxed);
        if self.owner_total.load(Relaxed) > self.root.max_bytes_per_broker
            || self.root.retained.load(Relaxed) > self.root.config.total_bytes
            || self.root.count.load(Relaxed) > self.root.config.max_entries
            || (now >= due
                && self
                    .root
                    .next_maintenance_ms
                    .compare_exchange(due, now.saturating_add(1000), Relaxed, Relaxed)
                    .is_ok())
        {
            return self.maintain().await;
        }
        Ok(Vec::new())
    }

    /// Capacity is a post-append waterline, not a reservation. Counters are
    /// projections maintained by the file owner and rebuilt from disk at open.
    pub async fn maintain(&self) -> std::io::Result<Vec<TranscriptRotation>> {
        use std::sync::atomic::Ordering::Relaxed;
        let mut rotations = Vec::new();
        let owners: Vec<_> = self
            .root
            .owners
            .lock()
            .unwrap_or_else(|error| error.into_inner())
            .iter()
            .filter(|(_, bytes)| bytes.load(Relaxed) > self.root.max_bytes_per_broker)
            .map(|(id, bytes)| (id.clone(), bytes.clone()))
            .collect();
        for (owner, bytes) in owners {
            rotations.extend(self.maintain_owner(&owner, &bytes).await?);
        }
        let mut failed = std::collections::HashSet::new();
        let ttl = self.root.config.ttl.as_millis().min(u64::MAX as u128) as u64;
        loop {
            let archives: Vec<_> = self
                .root
                .entries
                .lock()
                .await
                .iter()
                .map(|(id, archive)| (id.clone(), archive.clone()))
                .collect();
            let total: u64 = archives
                .iter()
                .map(|(_, archive)| archive.retained.load(Relaxed))
                .sum();
            let now = now_ms();
            let expired = archives
                .iter()
                .filter(|(id, archive)| {
                    !failed.contains(id)
                        && (archive.touched.load(Relaxed) == 0
                            || now.saturating_sub(archive.touched.load(Relaxed)) > ttl)
                })
                .min_by_key(|(_, archive)| archive.touched.load(Relaxed));
            let inactive = archives
                .iter()
                .filter(|(id, archive)| !failed.contains(id) && archive.inactive.load(Relaxed))
                .min_by_key(|(_, archive)| archive.touched.load(Relaxed));
            let candidate = expired.or({
                if total > self.root.config.total_bytes
                    || archives.len() > self.root.config.max_entries
                {
                    inactive
                } else {
                    None
                }
            });
            if let Some((id, archive)) = candidate {
                let mut entry = archive.operation.clone().lock_owned().await;
                if entry.removed {
                    let freed_bytes = retained_bytes(&entry);
                    drop(entry);
                    if self.remove_from_catalog(id, archive).await {
                        rotations.push(TranscriptRotation {
                            broker_id: id.broker_id.clone(),
                            session_id: id.session_id.clone(),
                            freed_bytes,
                            removed: true,
                        });
                    }
                    continue;
                }
                let expired_now = now_ms().saturating_sub(entry.last_touched_ms) > ttl;
                if !expired_now
                    && (!retention_ready(&entry)
                        || (total <= self.root.config.total_bytes
                            && archives.len() <= self.root.config.max_entries))
                {
                    failed.insert(id.clone());
                    continue;
                }
                let freed_bytes = retained_bytes(&entry);
                entry = match self.remove_owned(archive.clone(), entry).await {
                    Ok(entry) => entry,
                    Err(error) => {
                        archive.maintenance_failed(id, "remove history", &error);
                        failed.insert(id.clone());
                        continue;
                    }
                };
                drop(entry);
                archive.maintenance_recovered(id);
                if !self.remove_from_catalog(id, archive).await {
                    continue;
                }
                rotations.push(TranscriptRotation {
                    broker_id: id.broker_id.clone(),
                    session_id: id.session_id.clone(),
                    freed_bytes,
                    removed: true,
                });
                continue;
            }
            if total <= self.root.config.total_bytes {
                break;
            }
            // All archives are active: preserve their owners and reclaim a
            // substantial oldest prefix outside the catalog, just as for the
            // per-session cap. Reclaiming only the excess would rewrite the
            // same file again on the next small append under total pressure.
            let Some((id, archive)) = archives
                .iter()
                .filter(|(id, archive)| !failed.contains(id) && archive.retained.load(Relaxed) > 0)
                .min_by_key(|(_, archive)| archive.touched.load(Relaxed))
            else {
                break;
            };
            let entry = archive.operation.clone().lock_owned().await;
            let entry = match self.recover_pending_append(archive.clone(), entry).await {
                Ok(entry) => entry,
                Err(error) => {
                    archive.maintenance_failed(id, "recover before quota rotation", &error);
                    failed.insert(id.clone());
                    continue;
                }
            };
            if entry.removed {
                continue;
            }
            let retained = retained_bytes(&entry);
            let required = total
                .saturating_sub(self.root.config.total_bytes)
                .max(retained / 4)
                .min(retained);
            let target = match self
                .aligned_offset(&entry, logical_payload_offset(&entry, required))
                .await
            {
                Ok(target) => target,
                Err(error) => {
                    archive.maintenance_failed(id, "locate quota boundary", &error);
                    failed.insert(id.clone());
                    continue;
                }
            };
            let freed_bytes = match self.compact(archive.clone(), entry, target).await {
                Ok((_, freed)) => freed,
                Err(error) => {
                    archive.maintenance_failed(id, "rotate for quota", &error);
                    failed.insert(id.clone());
                    continue;
                }
            };
            if freed_bytes == 0 {
                break;
            }
            archive.maintenance_recovered(id);
            rotations.push(TranscriptRotation {
                broker_id: id.broker_id.clone(),
                session_id: id.session_id.clone(),
                freed_bytes,
                removed: false,
            });
        }
        Ok(rotations)
    }

    async fn maintain_owner(
        &self,
        owner: &str,
        total: &std::sync::atomic::AtomicU64,
    ) -> std::io::Result<Vec<TranscriptRotation>> {
        use std::sync::atomic::Ordering::Relaxed;
        let target_bytes = self.root.max_bytes_per_broker - self.root.max_bytes_per_broker / 4;
        let mut rotations = Vec::new();
        let mut failed = std::collections::HashSet::new();
        while total.load(Relaxed) > target_bytes {
            // Select under the catalog, then own exactly one archive operation.
            let candidate = self
                .root
                .entries
                .lock()
                .await
                .iter()
                .filter(|(key, archive)| {
                    key.broker_id == owner
                        && !failed.contains(*key)
                        && archive.retained.load(Relaxed) > 0
                })
                .min_by_key(|(_, archive)| {
                    (
                        !archive.inactive.load(Relaxed),
                        archive.touched.load(Relaxed),
                    )
                })
                .map(|(key, archive)| (key.clone(), archive.clone()));
            let Some((key, archive)) = candidate else {
                break;
            };
            let result: std::io::Result<Option<TranscriptRotation>> = async {
                let entry = archive.operation.clone().lock_owned().await;
                let entry = self.recover_pending_append(archive.clone(), entry).await?;
                if total.load(Relaxed) <= target_bytes {
                    return Ok(None);
                }
                if entry.removed || entry.seal.is_some() {
                    let freed_bytes = retained_bytes(&entry);
                    let entry = if entry.removed {
                        entry
                    } else {
                        self.remove_owned(archive.clone(), entry).await?
                    };
                    drop(entry);
                    return Ok(self.remove_from_catalog(&key, &archive).await.then(|| {
                        TranscriptRotation {
                            broker_id: key.broker_id.clone(),
                            session_id: key.session_id.clone(),
                            freed_bytes,
                            removed: true,
                        }
                    }));
                }
                let retained = retained_bytes(&entry);
                let required = total
                    .load(Relaxed)
                    .saturating_sub(target_bytes)
                    .max(4)
                    .min(retained);
                let target = self
                    .aligned_offset(&entry, logical_payload_offset(&entry, required))
                    .await?;
                let (_, freed_bytes) = self.compact(archive.clone(), entry, target).await?;
                Ok((freed_bytes > 0).then(|| TranscriptRotation {
                    broker_id: key.broker_id.clone(),
                    session_id: key.session_id.clone(),
                    freed_bytes,
                    removed: false,
                }))
            }
            .await;
            match result {
                Ok(Some(rotation)) => {
                    archive.maintenance_recovered(&key);
                    rotations.push(rotation);
                }
                Ok(None) => break,
                Err(error) => {
                    archive.maintenance_failed(&key, "owner quota maintenance", &error);
                    failed.insert(key);
                }
            }
        }
        Ok(rotations)
    }

    async fn remove_from_catalog(&self, id: &TranscriptKey, archive: &Arc<Archive>) -> bool {
        let mut catalog = self.root.entries.lock().await;
        if catalog
            .get(id)
            .is_some_and(|current| Arc::ptr_eq(current, archive))
        {
            catalog.remove(id);
            self.root
                .count
                .fetch_sub(1, std::sync::atomic::Ordering::Relaxed);
            true
        } else {
            false
        }
    }

    async fn remove_owned(
        &self,
        archive: Arc<Archive>,
        mut entry: tokio::sync::OwnedMutexGuard<Entry>,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<Entry>> {
        let remove_owner_directory = self.root.single_broker.is_none();
        let (entry, result) = tokio::task::spawn_blocking(move || {
            if matches!(entry.output, Some(TranscriptOutput::Open(_))) {
                entry.output.take();
            }
            let result = remove_entry_files(&entry, remove_owner_directory);
            if result.is_ok() {
                entry.removed = true;
            }
            archive.publish(&entry);
            (entry, result)
        })
        .await
        .map_err(std::io::Error::other)?;
        result.map(|_| entry)
    }

    async fn load_existing(&self) -> std::io::Result<()> {
        let root = self.root.clone();
        let scopes = tokio::task::spawn_blocking(move || {
            prepare_layout(&root.config.dir, root.single_broker.as_deref())
        })
        .await
        .map_err(std::io::Error::other)??;
        for (directory, broker_id) in scopes {
            self.load_broker_directory(&directory, &broker_id).await?;
        }
        Ok(())
    }

    async fn load_broker_directory(
        &self,
        broker_dir: &Path,
        broker_id: &str,
    ) -> std::io::Result<()> {
        let cleanup_dir = broker_dir.to_path_buf();
        tokio::task::spawn_blocking(move || cleanup_unpublished_files(&cleanup_dir))
            .await
            .map_err(std::io::Error::other)??;
        let mut dir = tokio::fs::read_dir(broker_dir).await?;
        while let Some(file) = dir.next_entry().await? {
            let path = file.path();
            let extension = path.extension().and_then(|ext| ext.to_str());
            if extension == Some("json")
                && path
                    .file_name()
                    .and_then(|name| name.to_str())
                    .is_some_and(|name| name.starts_with("session-"))
            {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!(
                        "unsupported transcript metadata format in `{}`; existing records require explicit migration",
                        path.display()
                    ),
                ));
            }
            if extension != Some("tlv") || path.file_name().is_some_and(|name| name == "owner.tlv")
            {
                continue;
            }
            let read_path = path.clone();
            let bytes = tokio::task::spawn_blocking(move || store::read_file(&read_path))
                .await
                .map_err(std::io::Error::other)??;
            {
                let mut entry = decode_entry(&bytes, broker_dir)?;
                if record_metadata_path(&entry.path) != path {
                    return Err(std::io::Error::new(
                        std::io::ErrorKind::InvalidData,
                        "transcript metadata ID does not match its filename",
                    ));
                }
                entry
                    .gaps
                    .retain(|gap| gap.to_offset > entry.earliest_offset);
                for gap in &mut entry.gaps {
                    gap.from_offset = gap.from_offset.max(entry.earliest_offset);
                }
                let metadata = tokio::fs::metadata(&entry.path)
                    .await
                    .map_err(missing_payload)?;
                let modified = file.metadata().await?.modified()?.max(metadata.modified()?);
                let saved = if entry.gap_markers == 0 {
                    retained_bytes(&entry)
                } else {
                    physical_bytes(&entry)
                };
                let mut actual = metadata.len();
                if entry.seal.is_none() && actual > saved {
                    let path = entry.path.clone();
                    actual = tokio::task::spawn_blocking(move || complete_utf8_tail(&path, actual))
                        .await
                        .map_err(std::io::Error::other)??;
                }
                let missing_final_marker = entry.gap_markers != 0
                    && actual < saved
                    && entry.gaps.last().is_some_and(|gap| {
                        gap.to_offset == entry.total_bytes && saved - actual <= gap.marker_bytes
                    });
                if (actual < saved && !missing_final_marker)
                    || (entry.seal.is_some() && actual != saved && !missing_final_marker)
                {
                    return Err(std::io::Error::new(
                        std::io::ErrorKind::InvalidData,
                        format!(
                            "transcript `{}` data does not match its checkpoint",
                            entry.id
                        ),
                    ));
                }
                // Gap/rotation/seal always checkpoint. Only contiguous bytes
                // may follow that checkpoint, so their logical position follows
                // directly from the extra physical tail (even after a gap).
                entry.total_bytes = entry
                    .total_bytes
                    .checked_add(actual.saturating_sub(saved))
                    .ok_or_else(|| {
                        std::io::Error::new(
                            std::io::ErrorKind::InvalidData,
                            "transcript offset overflow",
                        )
                    })?;
                entry.last_touched_ms = modified
                    .duration_since(UNIX_EPOCH)
                    .unwrap_or_default()
                    .as_millis()
                    .min(u64::MAX as u128) as u64;
                self.root.entries.lock().await.insert(
                    TranscriptKey {
                        broker_id: broker_id.to_string(),
                        session_id: entry.id.clone(),
                    },
                    Arc::new(Archive::new(
                        entry,
                        self.root.retained.clone(),
                        self.owner_counter(broker_id),
                    )),
                );
                self.root
                    .count
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            }
        }
        let mut dir = tokio::fs::read_dir(broker_dir).await?;
        while let Some(file) = dir.next_entry().await? {
            let name = file.file_name();
            let Some(id) = name.to_str().and_then(|name| name.strip_suffix(".log")) else {
                continue;
            };
            let key = TranscriptKey {
                broker_id: broker_id.to_string(),
                session_id: id.to_string(),
            };
            if !self.root.entries.lock().await.contains_key(&key) {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!(
                        "transcript payload has no readable metadata: {}",
                        file.path().display()
                    ),
                ));
            }
        }
        if self.root.single_broker.is_none() {
            let _ = tokio::fs::remove_dir(broker_dir).await;
        }
        Ok(())
    }

    async fn recover_pending_append(
        &self,
        archive: Arc<Archive>,
        mut entry: tokio::sync::OwnedMutexGuard<Entry>,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<Entry>> {
        let Some(end) = entry.pending_append_end else {
            return Ok(entry);
        };
        if let Some(output) = &mut entry.output {
            if let Err(error) = output.flush().await {
                archive.publish(&entry);
                return Err(error);
            }
        }
        let (entry, result) = tokio::task::spawn_blocking(move || {
            let result = recover_append_tail(&mut entry, end);
            archive.publish(&entry);
            (entry, result)
        })
        .await
        .map_err(std::io::Error::other)?;
        result.map(|_| entry)
    }

    async fn checkpoint_owned(
        &self,
        archive: Arc<Archive>,
        mut entry: tokio::sync::OwnedMutexGuard<Entry>,
        seal: Option<TranscriptSeal>,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<Entry>> {
        // Tokio filesystem helpers submit blocking work that is not cancelled
        // with their waiting future. Keep the operation guard in that work,
        // including write+rename, so a later checkpoint cannot reuse its temp
        // path while an abandoned predecessor is still publishing metadata.
        let (entry, result) = tokio::task::spawn_blocking(move || {
            let previous_seal = entry.seal.clone();
            let sealing = seal.is_some();
            if sealing {
                entry.seal = seal;
            }
            let result = checkpoint_entry(&mut entry);
            if sealing {
                if result.is_ok() {
                    entry.output = None;
                } else {
                    entry.seal = previous_seal;
                }
            }
            archive.publish(&entry);
            (entry, result)
        })
        .await
        .map_err(std::io::Error::other)?;
        result.map(|_| entry)
    }
}

fn remove_entry_files(entry: &Entry, remove_owner_directory: bool) -> std::io::Result<()> {
    let metadata = record_metadata_path(&entry.path);
    let mut first_failure = None;
    let mut additional_failures = Vec::new();
    for path in [
        &entry.path,
        &metadata,
        &entry.path.with_extension("log.tmp"),
        &metadata.with_extension("tlv.tmp"),
    ] {
        match std::fs::remove_file(path) {
            Ok(()) => {}
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
            Err(error) => {
                let error = crate::error::io_context(
                    error,
                    format!("removing transcript file `{}`", path.display()),
                );
                if first_failure.is_none() {
                    first_failure = Some(error);
                } else {
                    additional_failures.push(error.to_string());
                }
            }
        }
    }
    // A shared daemon root may see many broker identities over its lifetime.
    // Remove an empty owner directory, but never the dedicated store root.
    if remove_owner_directory && first_failure.is_none() {
        let _ = std::fs::remove_dir(entry.path.parent().expect("broker directory"));
    }
    first_failure.map_or(Ok(()), |error| {
        if additional_failures.is_empty() {
            Err(error)
        } else {
            Err(crate::error::io_context(
                error,
                format!(
                    "transcript deletion also failed for {}",
                    additional_failures.join("; ")
                ),
            ))
        }
    })
}

fn cleanup_unpublished_files(directory: &Path) -> std::io::Result<()> {
    for item in std::fs::read_dir(directory)? {
        let item = item?;
        if !item.file_type()?.is_file() {
            continue;
        }
        let name = item.file_name();
        let Some(name) = name.to_str() else {
            continue;
        };
        if let Some(id) = name
            .strip_suffix(".log.tmp")
            .or_else(|| name.strip_suffix(".tlv.tmp"))
        {
            if validate_session_id(id).is_ok() {
                std::fs::remove_file(item.path())?;
            }
        } else if let Some(id) = name.strip_suffix(".log") {
            if validate_session_id(id).is_ok()
                && !directory.join(format!("{id}.tlv")).try_exists()?
                && item.metadata()?.len() == 0
            {
                // No append can be accepted before the initial checkpoint. A
                // nonempty orphan is never classified as an unused reservation.
                std::fs::remove_file(item.path())?;
            }
        }
    }
    Ok(())
}

fn retention_ready(entry: &Entry) -> bool {
    entry.seal.is_some() || matches!(entry.output, Some(TranscriptOutput::Failed(..)))
}

fn missing_payload(error: std::io::Error) -> std::io::Error {
    if error.kind() == std::io::ErrorKind::NotFound {
        std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            crate::error::io_context(error, "transcript metadata or payload is missing"),
        )
    } else {
        error
    }
}

fn recover_append_tail(entry: &mut Entry, end: u64) -> std::io::Result<()> {
    let actual = complete_utf8_tail(&entry.path, std::fs::metadata(&entry.path)?.len())?;
    let saved = physical_bytes(entry);
    if actual < saved || actual - saved > end - entry.total_bytes {
        let error = std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "interrupted transcript write changed an unexpected range",
        );
        entry.output = Some(TranscriptOutput::Failed(error.kind(), error.to_string()));
        return Err(error);
    }
    entry.total_bytes += actual - saved;
    entry.pending_append_end = None;
    entry.last_touched_ms = now_ms();
    Ok(())
}

// This worker runs under the archive's existing operation guard. A cancelled
// waiter cannot leave the physical text file and in-memory mapping disagreeing.
fn compact_entry(entry: &mut Entry, target: u64) -> std::io::Result<u64> {
    use std::io::{Read, Seek, Write};
    let before = physical_bytes(entry);
    let temp_path = entry.path.with_extension("log.tmp");
    let rewrite = || -> std::io::Result<()> {
        let mut source = std::fs::File::open(&entry.path)?;
        source.seek(std::io::SeekFrom::Start(physical_offset(entry, target)))?;
        let mut temp = std::fs::File::create(&temp_path)?;
        let mut remaining = before.saturating_sub(physical_offset(entry, target));
        let mut buffer = vec![0u8; 64 * 1024];
        while remaining > 0 {
            let take = remaining.min(buffer.len() as u64) as usize;
            source.read_exact(&mut buffer[..take])?;
            temp.write_all(&buffer[..take])?;
            remaining -= take as u64;
        }
        temp.flush()?;
        drop(temp);
        drop(source);
        std::fs::rename(&temp_path, &entry.path)
    };
    if let Err(error) = rewrite() {
        // The original payload and mapping are still authoritative. A failed
        // temporary rewrite must not make its healthy append writer sticky.
        if let Err(cleanup) = std::fs::remove_file(&temp_path) {
            if cleanup.kind() != std::io::ErrorKind::NotFound {
                tracing::warn!(path = %temp_path.display(), %cleanup, "failed to remove abandoned transcript rewrite");
            }
        }
        return Err(error);
    }
    entry.gaps.retain(|gap| gap.to_offset > target);
    for gap in &mut entry.gaps {
        gap.from_offset = gap.from_offset.max(target);
    }
    entry.earliest_offset = target;
    checkpoint_entry(entry)?;
    Ok(before.saturating_sub(physical_bytes(entry)))
}

// Runtime adapters keep path/mapping semantics local. The generated layout
// owns field IDs, presence, gap encoding and unknown/immutable raw preservation.
fn encode_entry(entry: &Entry) -> std::io::Result<Vec<u8>> {
    let gaps = entry
        .gaps
        .iter()
        .map(|gap| layout::GapRef {
            from_offset: gap.from_offset,
            to_offset: gap.to_offset,
            reason: match gap.reason {
                TranscriptGapReason::TranscriptTrim => layout::GapReason::TranscriptTrim,
                TranscriptGapReason::ReplayOverflow => layout::GapReason::ReplayOverflow,
                TranscriptGapReason::SinkOutage => layout::GapReason::SinkOutage,
            },
            marker_bytes: gap.marker_bytes,
            persistent_fields: &gap.persistent_fields,
        })
        .collect::<Vec<_>>();
    layout::RootRef {
        id: &entry.id,
        total_bytes: entry.total_bytes,
        earliest_offset: entry.earliest_offset,
        seal: entry.seal.as_ref(),
        gaps: &gaps,
        gap_markers: entry.gap_markers,
        persistent_fields: &entry.persistent_fields,
    }
    .encode_file(entry.schema_minor)
}
fn decode_entry(bytes: &[u8], dir: &Path) -> std::io::Result<Entry> {
    let (schema_minor, mut record) = layout::Root::decode_file(bytes)?;
    // Fields 5 and 6 stored creation and touch timestamps in minor 0. They are
    // retired, so discard them instead of preserving them into later checkpoints.
    record.persistent_fields.remove(5);
    record.persistent_fields.remove(6);
    if validate_session_id(&record.id).is_err() {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "invalid transcript metadata ID",
        ));
    }
    let mut end = record.earliest_offset;
    for gap in &record.gaps {
        if gap.from_offset < end
            || gap.to_offset <= gap.from_offset
            || gap.to_offset > record.total_bytes
        {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidData,
                "invalid transcript gap mapping",
            ));
        }
        end = gap.to_offset;
    }
    if record.earliest_offset > record.total_bytes {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "invalid transcript retained base",
        ));
    }
    // Minor 1 can contain rendered markers without persisted marker lengths.
    // A zero length is reconstructed only when the root selects the
    // marker-aware payload mapping.
    let has_gap_markers = record.gap_markers != 0;
    let gaps = record
        .gaps
        .into_iter()
        .map(|gap| TranscriptGap {
            from_offset: gap.from_offset,
            to_offset: gap.to_offset,
            reason: match gap.reason {
                layout::GapReason::TranscriptTrim => TranscriptGapReason::TranscriptTrim,
                layout::GapReason::ReplayOverflow => TranscriptGapReason::ReplayOverflow,
                layout::GapReason::SinkOutage => TranscriptGapReason::SinkOutage,
            },
            marker_bytes: if gap.marker_bytes == 0 && has_gap_markers {
                let reason = match gap.reason {
                    layout::GapReason::TranscriptTrim => TranscriptGapReason::TranscriptTrim,
                    layout::GapReason::ReplayOverflow => TranscriptGapReason::ReplayOverflow,
                    layout::GapReason::SinkOutage => TranscriptGapReason::SinkOutage,
                };
                gap_marker_len(gap.from_offset, gap.to_offset, reason)
            } else {
                gap.marker_bytes
            },
            persistent_fields: gap.persistent_fields,
        })
        .collect();
    Ok(Entry {
        path: dir.join(format!("{}.log", record.id)),
        id: record.id,
        total_bytes: record.total_bytes,
        earliest_offset: record.earliest_offset,
        seal: record.seal,
        last_touched_ms: 0,
        gaps,
        gap_markers: record.gap_markers,
        schema_minor,
        persistent_fields: record.persistent_fields,
        output: None,
        removed: false,
        checkpoint_pending: false,
        pending_append_end: None,
    })
}

fn checkpoint_entry(entry: &mut Entry) -> std::io::Result<()> {
    entry.checkpoint_pending = true;
    let bytes = encode_entry(entry)?;
    let metadata = record_metadata_path(&entry.path);
    let temporary = metadata.with_extension("tlv.tmp");
    std::fs::write(&temporary, bytes)?;
    std::fs::rename(&temporary, &metadata)?;
    entry.checkpoint_pending = false;
    Ok(())
}

// All committed output is UTF-8. An interrupted final write can only leave an
// incomplete last character; inspect at most four bytes rather than scanning
// the archive. Interior invalid text is an error, never silently repaired.
fn complete_utf8_tail(path: &Path, size: u64) -> std::io::Result<u64> {
    use std::io::{Read, Seek};
    let mut file = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(path)?;
    let take = size.min(4) as usize;
    file.seek(std::io::SeekFrom::Start(size - take as u64))?;
    let mut bytes = vec![0u8; take];
    file.read_exact(&mut bytes)?;
    let start = bytes
        .iter()
        .position(|byte| byte & 0xc0 != 0x80)
        .unwrap_or(bytes.len());
    if start == bytes.len() && !bytes.is_empty() {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "invalid UTF-8 at transcript tail",
        ));
    }
    match std::str::from_utf8(&bytes[start..]) {
        Ok(_) => Ok(size),
        Err(error) if error.error_len().is_none() => {
            let complete = size - (bytes.len() - start - error.valid_up_to()) as u64;
            file.set_len(complete)?;
            Ok(complete)
        }
        Err(_) => Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "invalid UTF-8 at transcript tail",
        )),
    }
}

fn gap_marker(gap: &TranscriptGap) -> Vec<u8> {
    gap_marker_text(gap.from_offset, gap.to_offset, gap.reason).into_bytes()
}

fn gap_marker_len(from_offset: u64, to_offset: u64, reason: TranscriptGapReason) -> u64 {
    gap_marker_text(from_offset, to_offset, reason).len() as u64
}

pub fn gap_marker_text(from_offset: u64, to_offset: u64, reason: TranscriptGapReason) -> String {
    let reason = match reason {
        TranscriptGapReason::TranscriptTrim => "transcript_trim",
        TranscriptGapReason::ReplayOverflow => "replay_overflow",
        TranscriptGapReason::SinkOutage => "sink_outage",
    };
    format!(
        "\n[remote-exec: output gap {}..{}; {} bytes unavailable; {}]\n",
        from_offset,
        to_offset,
        to_offset.saturating_sub(from_offset),
        reason
    )
}

fn old_physical_offset(entry: &Entry, logical: u64) -> u64 {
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

fn physical_offset(entry: &Entry, logical: u64) -> u64 {
    let end = logical.clamp(entry.earliest_offset, entry.total_bytes);
    let marker_bytes = if entry.gap_markers == 0 {
        0
    } else {
        entry
            .gaps
            .iter()
            .filter(|gap| gap.to_offset > entry.earliest_offset && gap.to_offset <= end)
            .map(|gap| gap.marker_bytes)
            .sum()
    };
    old_physical_offset(entry, end) + marker_bytes
}

fn physical_bytes(entry: &Entry) -> u64 {
    let marker_bytes = if entry.gap_markers == 0 {
        0
    } else {
        entry
            .gaps
            .iter()
            .filter(|gap| gap.to_offset > entry.earliest_offset)
            .map(|gap| gap.marker_bytes)
            .sum()
    };
    retained_bytes(entry) + marker_bytes
}

fn logical_offset(entry: &Entry, physical: u64) -> u64 {
    let mut logical = entry.earliest_offset;
    let mut physical_cursor = 0u64;
    for gap in &entry.gaps {
        let gap_start = gap.from_offset.max(entry.earliest_offset);
        if gap.to_offset <= entry.earliest_offset {
            continue;
        }
        let payload_before = gap_start.saturating_sub(logical);
        let marker_start = physical_cursor + payload_before;
        if physical < marker_start {
            return logical + physical.saturating_sub(physical_cursor);
        }
        physical_cursor = marker_start;
        if entry.gap_markers != 0 {
            let marker_end = physical_cursor + gap.marker_bytes;
            if physical < marker_end {
                return gap.to_offset;
            }
            physical_cursor = marker_end;
        }
        logical = gap.to_offset;
    }
    (logical + physical.saturating_sub(physical_cursor)).min(entry.total_bytes)
}

fn logical_payload_offset(entry: &Entry, payload: u64) -> u64 {
    let mut logical = entry
        .earliest_offset
        .saturating_add(payload.min(retained_bytes(entry)));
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
        gaps: entry.gaps.clone(),
    }
}

fn ensure_gap_markers(entry: &mut Entry) -> std::io::Result<()> {
    use std::io::{Read, Seek, Write};

    let markers_were_missing = entry.gap_markers == 0;
    if markers_were_missing {
        entry.gap_markers = 1;
    }
    if markers_were_missing || entry.gaps.iter().any(|gap| gap.marker_bytes == 0) {
        for gap in &mut entry.gaps {
            if gap.marker_bytes == 0 {
                gap.marker_bytes = gap_marker_len(gap.from_offset, gap.to_offset, gap.reason);
            }
        }
        entry.schema_minor = entry.schema_minor.max(layout::CURRENT_MINOR);
        checkpoint_entry(entry)?;
    }

    let expected = physical_bytes(entry);
    let actual = std::fs::metadata(&entry.path)?.len();
    if actual == expected {
        return Ok(());
    }
    if !entry.gaps.is_empty() && actual == retained_bytes(entry) {
        let temporary = entry.path.with_extension("log.tmp");
        let result = (|| {
            let mut source = std::fs::File::open(&entry.path)?;
            let mut target = std::fs::File::create(&temporary)?;
            let mut logical = entry.earliest_offset;
            let mut buffer = vec![0u8; 64 * 1024];
            for gap in &entry.gaps {
                if gap.to_offset <= entry.earliest_offset {
                    continue;
                }
                let gap_start = gap.from_offset.max(entry.earliest_offset);
                let length = gap_start.saturating_sub(logical);
                source.seek(std::io::SeekFrom::Start(old_physical_offset(
                    entry, logical,
                )))?;
                let mut remaining = length;
                while remaining > 0 {
                    let count = remaining.min(buffer.len() as u64) as usize;
                    source.read_exact(&mut buffer[..count])?;
                    target.write_all(&buffer[..count])?;
                    remaining -= count as u64;
                }
                target.write_all(&gap_marker(gap))?;
                logical = gap.to_offset;
            }
            let remaining =
                retained_bytes(entry).saturating_sub(old_physical_offset(entry, logical));
            source.seek(std::io::SeekFrom::Start(old_physical_offset(
                entry, logical,
            )))?;
            let mut remaining = remaining;
            while remaining > 0 {
                let count = remaining.min(buffer.len() as u64) as usize;
                source.read_exact(&mut buffer[..count])?;
                target.write_all(&buffer[..count])?;
                remaining -= count as u64;
            }
            target.flush()?;
            drop(target);
            drop(source);
            std::fs::rename(&temporary, &entry.path)
        })();
        if result.is_err() {
            let _ = std::fs::remove_file(&temporary);
            return result;
        }
        return Ok(());
    }
    if entry.gaps.is_empty() {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "transcript file does not match its cursor",
        ));
    }
    let last_gap = entry
        .gaps
        .iter()
        .rev()
        .find(|gap| gap.to_offset > entry.earliest_offset);
    if let Some(gap) = last_gap {
        let marker = gap_marker(gap);
        let marker_start = expected.saturating_sub(gap.marker_bytes);
        if actual >= marker_start && actual < expected && gap.to_offset == entry.total_bytes {
            let mut file = std::fs::OpenOptions::new().write(true).open(&entry.path)?;
            file.set_len(marker_start)?;
            file.seek(std::io::SeekFrom::Start(marker_start))?;
            file.write_all(&marker)?;
            file.flush()?;
            return Ok(());
        }
    }
    Err(std::io::Error::new(
        std::io::ErrorKind::InvalidData,
        "transcript file does not match its gap mapping",
    ))
}

fn append_gap_marker(path: &Path, marker: &[u8]) -> std::io::Result<()> {
    use std::io::Write;
    let mut file = std::fs::OpenOptions::new().append(true).open(path)?;
    file.write_all(marker)?;
    file.flush()
}

fn record_metadata_path(path: &Path) -> PathBuf {
    path.with_extension("tlv")
}

#[cfg(test)]
fn metadata_path(dir: &Path, id: &str) -> PathBuf {
    broker_directory(dir, "").join(format!("{id}.tlv"))
}

fn invalid_layout(message: impl Into<String>) -> std::io::Error {
    std::io::Error::new(std::io::ErrorKind::InvalidData, message.into())
}

// Transitional rename-only migration. Keeping the old metadata filename until
// its payload has moved makes an interrupted rename discoverable on next open.
fn migrate_session_names(directory: &Path) -> std::io::Result<()> {
    for file in std::fs::read_dir(directory)? {
        let file = file?;
        let path = file.path();
        let name = file.file_name();
        let Some(name) = name.to_str() else {
            continue;
        };
        if !name.starts_with("session-") || path.extension().is_none_or(|ext| ext != "tlv") {
            continue;
        }
        let (_, record) = layout::Root::decode_file(&store::read_file(&path)?)?;
        validate_session_id(&record.id)?;
        if name != format!("session-{}.tlv", record.id) {
            // A new session ID is allowed to begin with the old prefix.
            if name == format!("{}.tlv", record.id) {
                continue;
            }
            return Err(invalid_layout(
                "legacy transcript metadata filename does not match its ID",
            ));
        }
        for extension in ["log", "log.tmp", "tlv.tmp", "tlv"] {
            let source = directory.join(format!("session-{}.{}", record.id, extension));
            let destination = directory.join(format!("{}.{}", record.id, extension));
            if source.try_exists()? {
                if destination.try_exists()? {
                    return Err(invalid_layout(
                        "duplicate transcript files during layout migration",
                    ));
                }
                std::fs::rename(source, destination)?;
            }
        }
    }
    Ok(())
}

fn prepare_layout(
    root: &Path,
    single_broker: Option<&str>,
) -> std::io::Result<Vec<(PathBuf, String)>> {
    use remote_exec_proto::generated::store_layouts::transcript_owner as owner_layout;
    let owner_path = root.join("owner.tlv");
    if owner_path.try_exists()? {
        let (_, owner) = owner_layout::Root::decode_file(&store::read_file(&owner_path)?)?;
        if single_broker != Some(owner.broker_id.as_str()) {
            return Err(std::io::Error::new(
                std::io::ErrorKind::PermissionDenied,
                "transcript root belongs to another broker or store mode",
            ));
        }
    }
    let mut scopes = Vec::new();
    for item in std::fs::read_dir(root)? {
        let item = item?;
        let name = item.file_name();
        let Some(name) = name.to_str() else {
            continue;
        };
        if !item.file_type()?.is_dir()
            && single_broker.is_none()
            && item
                .path()
                .extension()
                .is_some_and(|ext| matches!(ext.to_str(), Some("log" | "tlv" | "json")))
        {
            return Err(invalid_layout(
                "legacy flat transcript layout is unsupported in a shared store",
            ));
        }
        let is_scope = name.starts_with("broker-")
            || name.starts_with('@')
            || uuid::Uuid::parse_str(name).is_ok_and(|id| id.to_string() == name);
        if !is_scope {
            continue;
        }
        if !item.file_type()?.is_dir() {
            return Err(invalid_layout("transcript broker entry is not a directory"));
        }
        let broker_id = decode_broker_directory(name)?;
        if single_broker.is_some_and(|owner| owner != broker_id) {
            return Err(invalid_layout(
                "broker transcript root contains another broker's archives",
            ));
        }
        scopes.push((item.path(), broker_id));
    }
    if let Some(broker_id) = single_broker {
        if !owner_path.try_exists()? {
            let bytes = owner_layout::RootRef {
                broker_id: &broker_id.to_string(),
                persistent_fields: &Record::default(),
            }
            .encode_file(owner_layout::CURRENT_MINOR)?;
            crate::state_lock::write_atomic(&owner_path, &bytes)?;
        }
        for (directory, _) in scopes {
            migrate_session_names(&directory)?;
            for file in std::fs::read_dir(&directory)? {
                let file = file?;
                let destination = root.join(file.file_name());
                if destination.try_exists()? {
                    return Err(invalid_layout(
                        "duplicate transcript during broker layout migration",
                    ));
                }
                std::fs::rename(file.path(), destination)?;
            }
            std::fs::remove_dir(directory)?;
        }
        migrate_session_names(root)?;
        return Ok(vec![(root.to_path_buf(), broker_id.to_string())]);
    }
    let mut migrated = Vec::new();
    for (directory, broker_id) in scopes {
        let destination = broker_directory(root, &broker_id);
        if directory != destination {
            if destination.try_exists()? {
                return Err(invalid_layout("duplicate transcript broker directories"));
            }
            std::fs::rename(directory, &destination)?;
        }
        migrate_session_names(&destination)?;
        migrated.push((destination, broker_id));
    }
    Ok(migrated)
}

fn broker_directory(root: &Path, broker_id: &str) -> PathBuf {
    if uuid::Uuid::parse_str(broker_id).is_ok_and(|id| id.to_string() == broker_id) {
        return root.join(broker_id);
    }
    let mut name = String::from("@");
    use std::fmt::Write;
    for byte in broker_id.as_bytes() {
        write!(&mut name, "{byte:02x}").expect("String write");
    }
    root.join(name)
}

fn decode_broker_directory(name: &str) -> std::io::Result<String> {
    if uuid::Uuid::parse_str(name).is_ok_and(|id| id.to_string() == name) {
        return Ok(name.to_string());
    }
    let hex = name
        .strip_prefix("broker-")
        .or_else(|| name.strip_prefix('@'))
        .ok_or_else(|| {
            std::io::Error::new(
                std::io::ErrorKind::InvalidData,
                "invalid transcript broker directory",
            )
        })?;
    let invalid = || {
        std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "invalid transcript broker directory",
        )
    };
    if hex.len() > 240
        || hex.len() % 2 != 0
        || !hex
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    {
        return Err(invalid());
    }
    let bytes: Result<Vec<_>, _> = (0..hex.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&hex[i..i + 2], 16))
        .collect();
    String::from_utf8(bytes.map_err(|_| invalid())?).map_err(|_| invalid())
}

fn validate_broker_id(broker_id: &str) -> std::io::Result<()> {
    if broker_id.is_empty() || broker_id.len() > 120 {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidInput,
            "transcript broker ID must contain 1 to 120 UTF-8 bytes",
        ));
    }
    Ok(())
}

fn validate_session_id(id: &str) -> std::io::Result<()> {
    if id.is_empty()
        || id.len() > 120
        || !id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_'))
    {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidInput,
            "invalid transcript session ID",
        ));
    }
    Ok(())
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_millis() as u64)
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::{TranscriptConfig, TranscriptGapReason, TranscriptStore, gap_marker_text};
    use remote_exec_proto::generated::store_layouts::rust_transcript as layout;
    use std::time::Duration;

    #[tokio::test]
    async fn dedicated_broker_root_is_flat_bound_and_migrates_legacy_paths() {
        let root = tempfile::tempdir().unwrap();
        let config = TranscriptConfig {
            dir: root.path().to_path_buf(),
            ..Default::default()
        };
        let id = "sess_0123456789abcdef0123456789abcdef";
        let legacy_directory = root.path().join("broker-62726f6b65722d61");
        {
            let shared = TranscriptStore::open(config.clone()).await.unwrap();
            let scoped = shared.for_broker("broker-a").unwrap();
            scoped.create_session(id).await.unwrap();
            scoped.append(id, 0, b"saved").await.unwrap();
        }
        let directory = super::broker_directory(root.path(), "broker-a");
        std::fs::rename(&directory, &legacy_directory).unwrap();
        for extension in ["log", "tlv"] {
            std::fs::rename(
                legacy_directory.join(format!("{id}.{extension}")),
                legacy_directory.join(format!("session-{id}.{extension}")),
            )
            .unwrap();
        }
        // Reproduce an interruption between the old payload and metadata renames.
        std::fs::rename(
            legacy_directory.join(format!("session-{id}.log")),
            legacy_directory.join(format!("{id}.log")),
        )
        .unwrap();
        {
            let dedicated = TranscriptStore::open_for_broker(config.clone(), "broker-a")
                .await
                .unwrap();
            assert_eq!(
                dedicated.open_session(id).await.unwrap().path,
                root.path().join(format!("{id}.log"))
            );
            assert_eq!(dedicated.read(id, 0, 100).await.unwrap(), b"saved");
            assert!(root.path().join("owner.tlv").exists());
            assert!(!legacy_directory.exists());
            assert!(dedicated.for_broker("broker-b").is_err());
        }
        assert!(
            TranscriptStore::open_for_broker(config.clone(), "broker-b")
                .await
                .is_err()
        );
        assert!(TranscriptStore::open(config.clone()).await.is_err());
        let dedicated = TranscriptStore::open_for_broker(config, "broker-a")
            .await
            .unwrap();
        assert_eq!(dedicated.read(id, 0, 100).await.unwrap(), b"saved");
    }

    #[tokio::test]
    async fn exclusive_creation_rejects_empty_populated_and_orphan_archives() {
        let root = tempfile::tempdir().unwrap();
        let config = TranscriptConfig {
            dir: root.path().to_path_buf(),
            ..Default::default()
        };
        {
            let store = TranscriptStore::open_for_broker(config.clone(), "broker-a")
                .await
                .unwrap();
            let (one, two) =
                tokio::join!(store.create_session("same"), store.create_session("same"));
            assert_eq!(usize::from(one.is_ok()) + usize::from(two.is_ok()), 1);
            assert_eq!(
                one.err().or_else(|| two.err()).unwrap().kind(),
                std::io::ErrorKind::AlreadyExists
            );
            store.append("same", 0, b"kept").await.unwrap();
            assert_eq!(
                store.create_session("same").await.unwrap_err().kind(),
                std::io::ErrorKind::AlreadyExists
            );
            assert_eq!(store.read("same", 0, 100).await.unwrap(), b"kept");
            std::fs::write(root.path().join("orphan.log"), b"foreign").unwrap();
            assert_eq!(
                store.create_session("orphan").await.unwrap_err().kind(),
                std::io::ErrorKind::AlreadyExists
            );
            assert_eq!(
                std::fs::read(root.path().join("orphan.log")).unwrap(),
                b"foreign"
            );
            std::fs::remove_file(root.path().join("orphan.log")).unwrap();
        }
        let store = TranscriptStore::open_for_broker(config, "broker-a")
            .await
            .unwrap();
        assert_eq!(
            store.create_session("same").await.unwrap_err().kind(),
            std::io::ErrorKind::AlreadyExists
        );
        assert_eq!(store.open_session("same").await.unwrap().received_offset, 4);
    }

    #[tokio::test]
    async fn resuming_missing_history_never_creates_an_archive() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        for _ in 0..3 {
            assert_eq!(
                store.open_session("missing").await.unwrap_err().kind(),
                std::io::ErrorKind::NotFound
            );
            assert!(store.read("missing", 0, 99).await.is_err());
        }
        assert!(store.entries().await.is_empty());
        assert!(!super::broker_directory(root.path(), "").exists());
        assert!(!super::metadata_path(root.path(), "missing").exists());
        assert_eq!(std::fs::read_dir(root.path()).unwrap().count(), 1);
    }

    #[tokio::test]
    async fn discard_empty_releases_failed_start_reservations_but_preserves_saved_work() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.max_entries = 8;
        let store = TranscriptStore::open(limits).await.unwrap();
        let empty = store.create_session("empty").await.unwrap();
        store.discard_empty("empty").await.unwrap();
        store.discard_empty("empty").await.unwrap();
        assert!(!empty.path.exists());
        assert!(!super::metadata_path(root.path(), "empty").exists());
        assert!(store.open_session("empty").await.is_err());
        store.create_session("output").await.unwrap();
        store.append("output", 0, b"saved").await.unwrap();
        store.discard_empty("output").await.unwrap();
        assert_eq!(store.read("output", 0, 99).await.unwrap(), b"saved");
        store.create_session("gap").await.unwrap();
        store
            .record_gap("gap", 0, 100, TranscriptGapReason::SinkOutage)
            .await
            .unwrap();
        store.discard_empty("gap").await.unwrap();
        assert_eq!(store.offsets("gap").await.unwrap(), (0, 100));
        store.create_session("sealed").await.unwrap();
        store.seal("sealed", &completed_seal(0)).await.unwrap();
        store.discard_empty("sealed").await.unwrap();
        assert_eq!(
            store.open_session("sealed").await.unwrap().seal,
            Some(completed_seal(0))
        );
    }

    #[tokio::test]
    async fn startup_ttl_uses_output_mtime_and_expires_abandoned_unsealed_archives() {
        let root = tempfile::tempdir().unwrap();
        let limits = config(root.path());
        let (old, recent);
        {
            let store = TranscriptStore::open(limits.clone()).await.unwrap();
            old = store.create_session("old").await.unwrap().path;
            recent = store.create_session("recent").await.unwrap().path;
            store.append("old", 0, b"old output").await.unwrap();
            store.append("recent", 0, b"recent output").await.unwrap();
        }
        let expired = std::time::SystemTime::now() - limits.ttl - Duration::from_secs(60);
        let times = std::fs::FileTimes::new().set_modified(expired);
        for path in [
            &old,
            &old.with_extension("tlv"),
            &recent.with_extension("tlv"),
        ] {
            std::fs::OpenOptions::new()
                .write(true)
                .open(path)
                .unwrap()
                .set_times(times)
                .unwrap();
        }
        let store = TranscriptStore::open(limits).await.unwrap();
        assert!(store.open_session("old").await.is_err());
        assert!(!old.exists() && !old.with_extension("tlv").exists());
        assert_eq!(store.read("recent", 0, 99).await.unwrap(), b"recent output");
        assert!(recent.exists());
    }

    #[tokio::test]
    async fn expired_history_can_continue_at_known_offsets_for_gap_and_seal() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        for id in ["gap", "seal"] {
            store.create_session(id).await.unwrap();
            store.append(id, 0, b"old").await.unwrap();
            let archive = store.find(id).await.unwrap();
            let mut entry = archive.operation.lock().await;
            entry.last_touched_ms = 0;
            archive.publish(&entry);
        }
        assert_eq!(store.maintain().await.unwrap().len(), 2);
        store
            .record_gap("gap", 3, 100, TranscriptGapReason::SinkOutage)
            .await
            .unwrap();
        store.append("gap", 100, b"tail").await.unwrap();
        let chunk = store.read_chunk("gap", 0, 99).await.unwrap();
        assert_eq!(
            (chunk.from_offset, chunk.file_offset, chunk.total_bytes),
            (
                100,
                b"\n[remote-exec: output gap 3..100; 97 bytes unavailable; sink_outage]\n".len()
                    as u64,
                104
            )
        );
        assert_eq!(chunk.bytes, b"tail");
        store.seal("seal", &completed_seal(3)).await.unwrap();
        let sealed = store.open_session("seal").await.unwrap();
        assert_eq!((sealed.earliest_offset, sealed.received_offset), (3, 3));
        assert_eq!(sealed.seal, Some(completed_seal(3)));
        assert!(store.read("seal", 0, 99).await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn startup_removes_empty_unpublished_files_and_abandoned_temporary_files() {
        let root = tempfile::tempdir().unwrap();
        let directory;
        {
            let store = TranscriptStore::open(config(root.path())).await.unwrap();
            directory = store
                .create_session("saved")
                .await
                .unwrap()
                .path
                .parent()
                .unwrap()
                .to_path_buf();
            store.append("saved", 0, b"retained").await.unwrap();
        }
        let orphan = directory.join("empty.log");
        let data_temp = directory.join("saved.log.tmp");
        let metadata_temp = directory.join("saved.tlv.tmp");
        std::fs::write(&orphan, b"").unwrap();
        std::fs::write(&data_temp, b"abandoned rewrite").unwrap();
        std::fs::write(&metadata_temp, b"abandoned checkpoint").unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        assert!(!orphan.exists() && !data_temp.exists() && !metadata_temp.exists());
        assert_eq!(store.read("saved", 0, 99).await.unwrap(), b"retained");
        assert_eq!(store.entries().await.len(), 1);
    }

    #[tokio::test]
    async fn partial_or_corrupt_archives_are_errors_and_are_never_replaced() {
        for damage in [
            "missing-data",
            "missing-metadata",
            "corrupt-metadata",
            "short-data",
        ] {
            let root = tempfile::tempdir().unwrap();
            let path;
            {
                let store = TranscriptStore::open(config(root.path())).await.unwrap();
                path = store.create_session("saved").await.unwrap().path;
                store.append("saved", 0, b"retained").await.unwrap();
                store.seal("saved", &completed_seal(8)).await.unwrap();
            }
            let metadata = path.with_extension("tlv");
            match damage {
                "missing-data" => std::fs::remove_file(&path).unwrap(),
                "missing-metadata" => std::fs::remove_file(&metadata).unwrap(),
                "corrupt-metadata" => std::fs::write(&metadata, b"invalid metadata").unwrap(),
                "short-data" => std::fs::write(&path, b"short").unwrap(),
                _ => unreachable!(),
            }
            let before_data = std::fs::read(&path).ok();
            let before_metadata = std::fs::read(&metadata).ok();
            for _ in 0..2 {
                assert!(
                    TranscriptStore::open(config(root.path())).await.is_err(),
                    "damage={damage}"
                );
                assert_eq!(std::fs::read(&path).ok(), before_data, "damage={damage}");
                assert_eq!(
                    std::fs::read(&metadata).ok(),
                    before_metadata,
                    "damage={damage}"
                );
            }
        }
    }

    #[tokio::test]
    async fn a_store_root_has_one_lifetime_owner_but_scopes_share_it() {
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let store = TranscriptStore::open(config.clone()).await.unwrap();
        let scope = store.for_broker("broker-a").unwrap();
        assert!(TranscriptStore::open(config.clone()).await.is_err());
        drop(store);
        assert!(TranscriptStore::open(config.clone()).await.is_err());
        drop(scope);
        TranscriptStore::open(config).await.unwrap();
    }

    #[tokio::test]
    async fn global_pressure_can_reclaim_across_broker_directories() {
        use std::sync::atomic::Ordering::Relaxed;
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open_with_owner_limit(
            TranscriptConfig {
                dir: root.path().to_path_buf(),
                per_session_bytes: 32,
                max_entries: 64,
                total_bytes: 12,
                ..Default::default()
            },
            64,
        )
        .await
        .unwrap();
        let a = store.for_broker("a").unwrap();
        let b = store.for_broker("b").unwrap();
        let done = a.create_session("same").await.unwrap();
        a.append("same", 0, b"12345678").await.unwrap();
        a.seal("same", &completed_seal(8)).await.unwrap();
        let active = b.create_session("same").await.unwrap();
        b.append("same", 0, b"abcdefgh").await.unwrap();
        assert!(!done.path.exists());
        assert_eq!(std::fs::read(active.path).unwrap(), b"abcdefgh");
        assert_eq!(a.owner_total.load(Relaxed), 0);
        assert_eq!(b.owner_total.load(Relaxed), 8);
        assert_eq!(store.root.retained.load(Relaxed), 8);
    }

    #[tokio::test]
    async fn broker_scopes_keep_paths_and_soft_capacity_separate_across_reopen() {
        use std::sync::atomic::Ordering::Relaxed;
        let root = tempfile::tempdir().unwrap();
        let limits = TranscriptConfig {
            dir: root.path().to_path_buf(),
            per_session_bytes: 128,
            max_entries: 16,
            total_bytes: 2048,
            ..Default::default()
        };
        {
            let store = TranscriptStore::open_with_owner_limit(limits.clone(), 16)
                .await
                .unwrap();
            let a = store.for_broker("broker-a").unwrap();
            let b = store.for_broker("../broker-b").unwrap();
            let a_path = a.create_session("same-session").await.unwrap().path;
            let b_path = b.create_session("same-session").await.unwrap().path;
            assert_ne!(a_path, b_path);
            assert!(a_path.starts_with(root.path().join("@62726f6b65722d61")));
            assert!(b_path.starts_with(root.path()));
            a.append("same-session", 0, b"12345678").await.unwrap();
            a.record_gap("same-session", 8, 108, TranscriptGapReason::SinkOutage)
                .await
                .unwrap();
            b.append("same-session", 0, b"other-owner").await.unwrap();
            assert_eq!(a.owner_total.load(Relaxed), 8);
            assert_eq!(b.owner_total.load(Relaxed), 11);
            // Leave a real contiguous file tail beyond the older checkpoint.
            // Reopen must get that byte count from the filesystem, not a ledger.
            a.append("same-session", 108, b"1234").await.unwrap();
            assert_eq!(
                std::fs::metadata(a_path).unwrap().len(),
                12 + b"\n[remote-exec: output gap 8..108; 100 bytes unavailable; sink_outage]\n"
                    .len() as u64
            );
        }
        let store = TranscriptStore::open_with_owner_limit(limits, 16)
            .await
            .unwrap();
        let a = store.for_broker("broker-a").unwrap();
        let b = store.for_broker("../broker-b").unwrap();
        assert_eq!(a.owner_total.load(Relaxed), 12);
        assert_eq!(a.offsets("same-session").await.unwrap(), (0, 112));
        a.create_session("second").await.unwrap();
        // Filesystem work can finish in one clock tick. Give this LRU fixture
        // an explicit older touch rather than relying on elapsed milliseconds.
        let older = a.find("same-session").await.unwrap();
        {
            let mut entry = older.operation.lock().await;
            entry.last_touched_ms = super::now_ms().saturating_sub(1000);
            older.publish(&entry);
        }
        // Both A files jointly cross the threshold: reclaim A's oldest prefix
        // to a 12-byte owner low waterline while B remains byte-for-byte intact.
        a.append("second", 0, b"new-data").await.unwrap();
        assert_eq!(a.owner_total.load(Relaxed), 12);
        assert_eq!(a.offsets("same-session").await.unwrap(), (108, 112));
        assert_eq!(b.read("same-session", 0, 64).await.unwrap(), b"other-owner");
        assert_eq!(store.root.retained.load(Relaxed), 23);
    }

    #[tokio::test]
    async fn owner_pressure_removes_finished_history_before_rewriting_active_output() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open_with_owner_limit(
            TranscriptConfig {
                dir: root.path().to_path_buf(),
                per_session_bytes: 128,
                max_entries: 16,
                total_bytes: 2048,
                ..Default::default()
            },
            16,
        )
        .await
        .unwrap()
        .for_broker("broker")
        .unwrap();
        store.create_session("done").await.unwrap();
        store.append("done", 0, b"12345678").await.unwrap();
        store.seal("done", &completed_seal(8)).await.unwrap();
        let active = store.create_session("active").await.unwrap();
        store.append("active", 0, b"abcdefghij").await.unwrap();
        assert!(store.offsets("done").await.is_err());
        assert_eq!(std::fs::read(active.path).unwrap(), b"abcdefghij");
    }

    #[tokio::test]
    async fn a_single_append_can_cross_the_owner_waterline_without_quota_failure() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open_with_owner_limit(
            TranscriptConfig {
                dir: root.path().to_path_buf(),
                per_session_bytes: 128,
                max_entries: 16,
                total_bytes: 2048,
                ..Default::default()
            },
            8,
        )
        .await
        .unwrap()
        .for_broker("broker")
        .unwrap();
        let opened = store.create_session("large").await.unwrap();
        let result = store
            .append("large", 0, b"01234567890123456789")
            .await
            .unwrap();
        assert_eq!(result.through_offset, 20);
        assert_eq!(std::fs::read(opened.path).unwrap(), b"456789");
        assert_eq!(store.offsets("large").await.unwrap(), (14, 20));
        store.append("large", 20, b"xy").await.unwrap();
        assert_eq!(store.read("large", 14, 64).await.unwrap(), b"456789xy");
    }

    #[tokio::test]
    async fn metadata_preserves_future_minor_fields_and_immutable_seal_payload() {
        use remote_exec_proto::id_tlv::{
            store::{self, Record},
            value::{self, Binary},
        };
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let archive = TranscriptStore::open(config.clone()).await.unwrap();
        archive.create_session("future").await.unwrap();
        archive.append("future", 0, b"pre").await.unwrap();
        archive
            .record_gap("future", 3, 8, TranscriptGapReason::SinkOutage)
            .await
            .unwrap();
        archive.append("future", 8, b"END").await.unwrap();
        archive.seal("future", &completed_seal(11)).await.unwrap();
        let path = super::metadata_path(root.path(), "future");
        let bytes = std::fs::read(&path).unwrap();
        let (_, body) = store::decode_file(&bytes, layout::MAGIC, layout::MAJOR).unwrap();
        let mut fields = Record::decode(body).unwrap();
        let future = vec![0, 255, 128, 7];
        fields.set_raw(901, future.clone());
        let mut seal =
            Record::decode(&fields.required::<Binary>(layout::Root::SEAL).unwrap().0).unwrap();
        seal.set_raw(902, future.clone());
        let seal_bytes = seal.encode().unwrap();
        fields.set_raw(layout::Root::SEAL, seal_bytes.clone());
        let mut gaps: Vec<Binary> = fields.required(layout::Root::GAPS).unwrap();
        let mut gap = Record::decode(&gaps[0].0).unwrap();
        gap.set_raw(903, future.clone());
        gaps[0] = Binary(gap.encode().unwrap());
        fields.set_raw(layout::Root::GAPS, value::encode(&gaps, 0).unwrap());
        std::fs::write(
            &path,
            store::encode_file(layout::MAGIC, layout::MAJOR, 9, &fields.encode().unwrap()).unwrap(),
        )
        .unwrap();
        drop(archive);
        let restored = TranscriptStore::open(config).await.unwrap();
        let opened = restored.open_session("future").await.unwrap();
        assert_eq!(opened.seal, Some(completed_seal(11)));
        let log = std::fs::read_to_string(&opened.path).unwrap();
        assert!(log.starts_with("pre\n[remote-exec: output gap 3..8;"));
        assert!(log.ends_with("END"));
        let bytes = std::fs::read(&path).unwrap();
        let (minor, body) = store::decode_file(&bytes, layout::MAGIC, layout::MAJOR).unwrap();
        assert_eq!(minor, 9);
        let fields = Record::decode(body).unwrap();
        assert_eq!(fields.required::<Binary>(901).unwrap().0, future);
        assert_eq!(
            fields.required::<Binary>(layout::Root::SEAL).unwrap().0,
            seal_bytes
        );
        let gaps: Vec<Binary> = fields.required(layout::Root::GAPS).unwrap();
        assert_eq!(
            Record::decode(&gaps[0].0)
                .unwrap()
                .required::<Binary>(903)
                .unwrap()
                .0,
            future
        );
    }

    #[tokio::test]
    async fn metadata_rejects_unknown_major_and_legacy_json_without_replacing_them() {
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let archive = TranscriptStore::open(config.clone()).await.unwrap();
        archive.create_session("major").await.unwrap();
        let path = super::metadata_path(root.path(), "major");
        let mut bytes = std::fs::read(&path).unwrap();
        bytes[8..10].copy_from_slice(&2u16.to_le_bytes());
        std::fs::write(&path, &bytes).unwrap();
        drop(archive);
        let error = TranscriptStore::open(config.clone()).await.err().unwrap();
        assert!(error.to_string().contains("major 2"));
        assert_eq!(std::fs::read(&path).unwrap(), bytes);
        std::fs::remove_file(&path).unwrap();
        std::fs::remove_file(path.with_extension("log")).unwrap();
        let legacy = root.path().join("session-old.json");
        std::fs::write(&legacy, b"{}").unwrap();
        let error = TranscriptStore::open(config).await.err().unwrap();
        assert!(error.to_string().contains("legacy flat transcript layout"));
        assert_eq!(std::fs::read(legacy).unwrap(), b"{}");
    }

    fn config(root: &std::path::Path) -> TranscriptConfig {
        TranscriptConfig {
            enabled: true,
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
        }
    }

    #[tokio::test]
    async fn reopening_a_shortened_payload_rejects_an_append_without_mutation() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("short-payload").await.unwrap();
        store.append("short-payload", 0, b"hello").await.unwrap();
        let archive = store.find("short-payload").await.unwrap();
        archive.operation.lock().await.output.take();
        let metadata = super::record_metadata_path(&opened.path);
        let saved_metadata = std::fs::read(&metadata).unwrap();
        std::fs::write(&opened.path, b"he").unwrap();

        let error = store.append("short-payload", 5, b"new").await.unwrap_err();
        assert_eq!(error.kind(), std::io::ErrorKind::InvalidData);
        assert_eq!(
            error.to_string(),
            "transcript file does not match its cursor"
        );
        assert_eq!(std::fs::read(&opened.path).unwrap(), b"he");
        assert_eq!(std::fs::read(&metadata).unwrap(), saved_metadata);
        assert_eq!(archive.operation.lock().await.total_bytes, 5);
    }

    #[tokio::test]
    async fn continuation_refuses_files_that_appeared_outside_the_catalog() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let payload = store.directory().join("orphan.log");
        let metadata = super::record_metadata_path(&payload);
        std::fs::create_dir_all(store.directory()).unwrap();
        std::fs::write(&payload, b"unowned").unwrap();
        std::fs::write(&metadata, b"unowned metadata").unwrap();

        let error = store.continue_session("orphan", 7).await.unwrap_err();
        assert_eq!(error.kind(), std::io::ErrorKind::InvalidData);
        assert_eq!(
            error.to_string(),
            "transcript files exist without a catalog entry"
        );
        assert_eq!(std::fs::read(payload).unwrap(), b"unowned");
        assert_eq!(std::fs::read(metadata).unwrap(), b"unowned metadata");
        assert!(store.find("orphan").await.is_err());
    }

    #[tokio::test]
    async fn seal_rejects_a_terminal_boundary_different_from_the_capture_cursor() {
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let store = TranscriptStore::open(config.clone()).await.unwrap();
        let opened = store.create_session("boundary").await.unwrap();
        store.append("boundary", 0, b"out").await.unwrap();
        let metadata = super::record_metadata_path(&opened.path);
        let saved_metadata = std::fs::read(&metadata).unwrap();
        let wrong = remote_exec_proto::wire_contract::TranscriptSeal {
            captured_through: 3,
            ..completed_seal(4)
        };

        let error = store.seal("boundary", &wrong).await.unwrap_err();
        assert_eq!(error.kind(), std::io::ErrorKind::InvalidInput);
        assert_eq!(
            error.to_string(),
            "transcript seal does not match source terminal boundary"
        );
        assert!(store.open_session("boundary").await.unwrap().seal.is_none());
        assert_eq!(std::fs::read(&metadata).unwrap(), saved_metadata);
        assert_eq!(std::fs::read(&opened.path).unwrap(), b"out");
        store.seal("boundary", &completed_seal(3)).await.unwrap();
        drop(store);
        let store = TranscriptStore::open(config).await.unwrap();
        assert_eq!(
            store.open_session("boundary").await.unwrap().seal,
            Some(completed_seal(3))
        );
    }

    fn hold_file_worker() -> (std::sync::mpsc::Sender<()>, tokio::task::JoinHandle<()>) {
        let (started_tx, started_rx) = std::sync::mpsc::channel();
        let (release, wait) = std::sync::mpsc::channel();
        let blocker = tokio::task::spawn_blocking(move || {
            started_tx.send(()).unwrap();
            let _ = wait.recv();
        });
        started_rx.recv().unwrap();
        (release, blocker)
    }

    async fn failed_archive(
        store: &TranscriptStore,
        id: &str,
        bytes: &[u8],
    ) -> super::TranscriptOpenResult {
        let opened = store.create_session(id).await.unwrap();
        let readonly = tokio::fs::File::from_std(std::fs::File::open(&opened.path).unwrap());
        store.find(id).await.unwrap().operation.lock().await.output =
            Some(super::TranscriptOutput::Open(readonly));
        assert!(store.append(id, 0, bytes).await.is_err());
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
    async fn quota_maintenance_bypasses_the_shared_scan_deadline() {
        use std::sync::atomic::Ordering::Relaxed;
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.max_entries = 1;
        limits.total_bytes = limits.per_session_bytes;
        let store = TranscriptStore::open(limits).await.unwrap();
        let old = store.create_session("old").await.unwrap();
        store.append("old", 0, b"old").await.unwrap();
        store.seal("old", &completed_seal(3)).await.unwrap();
        store.root.next_maintenance_ms.store(u64::MAX, Relaxed);
        assert!(store.maintain_if_due().await.unwrap().is_empty());
        assert!(old.path.exists());
        store.create_session("active").await.unwrap();
        let rotations = store.maintain_if_due().await.unwrap();
        assert!(
            rotations
                .iter()
                .any(|rotation| rotation.session_id == "old" && rotation.removed)
        );
        assert!(!old.path.exists());
        assert!(store.offsets("active").await.is_ok());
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
        let healthy = store.create_session("healthy").await.unwrap();
        let rotations = store
            .append("healthy", 0, b"new-data")
            .await
            .unwrap()
            .rotations;
        assert_eq!(
            rotations,
            vec![super::TranscriptRotation {
                broker_id: String::new(),
                session_id: "failed".into(),
                freed_bytes: 0,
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
        store.create_session("healthy").await.unwrap();
        assert!(
            store
                .append("healthy", 0, b"new-data")
                .await
                .unwrap()
                .rotations
                .is_empty(),
            "unrelated history cleanup cannot fail a committed append"
        );
        assert!(
            store.offsets("failed").await.is_ok(),
            "failed physical deletion cannot release quota"
        );
        assert!(
            !super::metadata_path(root.path(), "failed").exists(),
            "a payload removal failure must not skip remaining cleanup paths"
        );
        assert!(
            store.seal("failed", &completed_seal(8)).await.is_err(),
            "failure remains sticky while retained"
        );
        std::fs::remove_dir(&failed.path).unwrap();
        let rotations = store
            .append("healthy", 0, b"new-data")
            .await
            .unwrap()
            .rotations;
        assert_eq!(
            rotations,
            vec![super::TranscriptRotation {
                broker_id: String::new(),
                session_id: "failed".into(),
                freed_bytes: 0,
                removed: true
            }]
        );
        store.seal("healthy", &completed_seal(8)).await.unwrap();
    }

    #[tokio::test]
    async fn temporary_compaction_failure_keeps_original_output_recoverable() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 8;
        let store = TranscriptStore::open(limits).await.unwrap();
        let opened = store.create_session("rewrite-retry").await.unwrap();
        store.append("rewrite-retry", 0, b"abcdefgh").await.unwrap();
        let temporary = opened.path.with_extension("log.tmp");
        std::fs::create_dir(&temporary).unwrap();
        assert!(
            store.append("rewrite-retry", 8, b"i").await.is_err(),
            "the required current-archive cap still decides this append result"
        );
        assert_eq!(std::fs::read(&opened.path).unwrap(), b"abcdefghi");
        let archive = store.find("rewrite-retry").await.unwrap();
        assert!(!matches!(
            archive.operation.lock().await.output,
            Some(super::TranscriptOutput::Failed(..))
        ));
        std::fs::remove_dir(temporary).unwrap();
        let result = store.append("rewrite-retry", 9, b"!").await.unwrap();
        assert_eq!(result.through_offset, 10);
        store
            .seal("rewrite-retry", &completed_seal(10))
            .await
            .unwrap();
        assert_eq!(store.read("rewrite-retry", 0, 99).await.unwrap(), b"efghi!");
    }

    #[tokio::test]
    async fn owner_maintenance_keeps_committed_append_and_successful_rotations() {
        let root = tempfile::tempdir().unwrap();
        let limits = TranscriptConfig {
            dir: root.path().to_path_buf(),
            per_session_bytes: 128,
            max_entries: 16,
            total_bytes: 2048,
            ..Default::default()
        };
        let store = TranscriptStore::open_with_owner_limit(limits, 16)
            .await
            .unwrap()
            .for_broker("owner")
            .unwrap();
        let old = store.create_session("blocked-old").await.unwrap();
        store.append("blocked-old", 0, b"12345678").await.unwrap();
        store.seal("blocked-old", &completed_seal(8)).await.unwrap();
        store.create_session("healthy").await.unwrap();
        store.append("healthy", 0, b"abcdefgh").await.unwrap();
        std::fs::remove_file(&old.path).unwrap();
        std::fs::create_dir(&old.path).unwrap();
        let result = store.append("healthy", 8, b"i").await.unwrap();
        assert_eq!(result.through_offset, 9);
        assert!(
            result
                .rotations
                .iter()
                .any(|rotation| rotation.session_id == "healthy" && !rotation.removed)
        );
        assert!(
            store.find("blocked-old").await.is_ok(),
            "failed physical cleanup retains its accounting owner"
        );
        assert_eq!(store.read("healthy", 0, 99).await.unwrap(), b"fghi");
    }

    #[tokio::test]
    async fn ttl_reclaims_both_failed_and_unsealed_output_then_allows_continuation() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let failed = failed_archive(&store, "failed", b"broken").await;
        let live = store.create_session("live").await.unwrap();
        store.append("live", 0, b"old").await.unwrap();
        {
            for id in ["failed", "live"] {
                let archive = store.find(id).await.unwrap();
                let mut entry = archive.operation.clone().lock_owned().await;
                entry.last_touched_ms = 0;
                archive.publish(&entry);
            }
        }
        let removed = store.maintain().await.unwrap();
        assert_eq!(removed.len(), 2);
        assert!(store.offsets("failed").await.is_err());
        assert!(!failed.path.exists());
        assert!(!live.path.exists());
        assert_eq!(
            store.open_session("live").await.unwrap_err().kind(),
            std::io::ErrorKind::NotFound
        );
        let continued = store.append("live", 3, b"usable").await.unwrap();
        assert_eq!(
            (continued.earliest_offset, continued.through_offset),
            (3, 9)
        );
        assert_eq!(store.open_session("live").await.unwrap().path, live.path);
        let read = store.read_chunk("live", 0, 99).await.unwrap();
        assert_eq!(
            (read.from_offset, read.file_offset, read.total_bytes),
            (3, 0, 9)
        );
        assert_eq!(read.bytes, b"usable");
        store.seal("live", &completed_seal(9)).await.unwrap();
    }

    #[tokio::test]
    async fn seal_preserves_typed_completion_and_accepts_only_the_same_retry() {
        use remote_exec_proto::wire_contract::*;
        let root = tempfile::tempdir().unwrap();
        let config = config(root.path());
        let store = TranscriptStore::open(config.clone()).await.unwrap();
        store.create_session("typed").await.unwrap();
        store.append("typed", 0, b"pre").await.unwrap();
        let seal = TranscriptSeal {
            completion: BrokerCompletion::SourceLost(ExecSourceLost {
                reason: ExecLossReason::ReplayUnavailable,
                error: Some(
                    remote_exec_proto::error::Error::new(
                        remote_exec_proto::rpc::RpcErrorCode::FileReadFailed,
                        "replay unavailable",
                    )
                    .into(),
                ),
                known_terminal: Some(SourceTerminal {
                    final_offset: 8,
                    outcome: SourceOutcome::Exited(ProcessExit::Code(23)),
                    wall_time_ms: 5,
                }),
            }),
            captured_through: 3,
        };
        store.seal("typed", &seal).await.unwrap();
        store.seal("typed", &seal).await.unwrap();
        let mut conflicting = seal.clone();
        conflicting.captured_through = 1;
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
        store.create_session("zero").await.unwrap();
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
        store.create_session("fault").await.unwrap();
        let temporary = super::metadata_path(root.path(), "fault").with_extension("tlv.tmp");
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
        let opened = store.create_session("output-fault").await.unwrap();
        let readonly = tokio::fs::File::from_std(std::fs::File::open(&opened.path).unwrap());
        store
            .find("output-fault")
            .await
            .unwrap()
            .operation
            .lock()
            .await
            .output = Some(super::TranscriptOutput::Open(readonly));
        assert!(store.append("output-fault", 0, b"pending").await.is_err());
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
        let good = store.create_session("good").await.unwrap();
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
        store.create_session("rotate").await.unwrap();
        for (offset, bytes) in [(0, b"abc"), (3, b"def"), (6, b"ghi")] {
            store.append("rotate", offset, bytes).await.unwrap();
        }
        store.seal("rotate", &completed_seal(9)).await.unwrap();
        assert_eq!(store.read("rotate", 0, 99).await.unwrap(), b"ghi");
    }

    #[tokio::test]
    async fn logical_gaps_preserve_prefix_and_map_physical_reads_after_reopen() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("gap").await.unwrap();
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
        let log = std::fs::read_to_string(&opened.path).unwrap();
        assert!(log.starts_with("pre\n[remote-exec: output gap 3..100;"));
        assert!(log.ends_with("END"));
        let prefix = store.read_chunk("gap", 0, 1000).await.unwrap();
        assert_eq!(
            (prefix.from_offset, prefix.file_offset, prefix.total_bytes),
            (0, 0, 103)
        );
        assert_eq!(prefix.bytes, b"pre");
        let tail = store.read_chunk("gap", 50, 1000).await.unwrap();
        assert_eq!(
            (tail.from_offset, tail.file_offset, tail.total_bytes),
            (
                100,
                3 + b"\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\n"
                    .len() as u64,
                103
            )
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
        };
        store.seal("gap", &seal).await.unwrap();
        drop(store);
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.open_session("gap").await.unwrap();
        assert_eq!(
            opened
                .gaps
                .iter()
                .map(|gap| (gap.from_offset, gap.to_offset, gap.reason))
                .collect::<Vec<_>>(),
            vec![(3, 100, TranscriptGapReason::ReplayOverflow)]
        );
        let marker = gap_marker_text(3, 100, TranscriptGapReason::ReplayOverflow);
        assert_eq!(opened.gaps[0].marker_bytes, marker.len() as u64);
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
        let opened = store.create_session("empty-gap").await.unwrap();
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
        assert!(
            std::fs::read_to_string(opened.path)
                .unwrap()
                .contains("output gap 0..1000000")
        );
        let chunk = store.read_chunk("empty-gap", 0, 32).await.unwrap();
        assert_eq!(
            (chunk.from_offset, chunk.file_offset),
            (
                1_000_000,
                b"\n[remote-exec: output gap 0..1000000; 1000000 bytes unavailable; replay_overflow]\n"
                    .len() as u64
            )
        );
        assert!(chunk.bytes.is_empty());
        assert_eq!(
            store.rotate_for_quota("empty-gap", 10).await.unwrap(),
            b"\n[remote-exec: output gap 0..1000000; 1000000 bytes unavailable; replay_overflow]\n"
                .len() as u64
        );
    }

    #[tokio::test]
    async fn rotation_counts_payload_bytes_across_a_logical_gap() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 4;
        let store = TranscriptStore::open(limits).await.unwrap();
        let opened = store.create_session("rotate-gap").await.unwrap();
        store.append("rotate-gap", 0, b"A").await.unwrap();
        store
            .record_gap("rotate-gap", 1, 100, TranscriptGapReason::ReplayOverflow)
            .await
            .unwrap();
        let rotations = store
            .append("rotate-gap", 100, b"BCDE")
            .await
            .unwrap()
            .rotations;
        assert!(rotations[0].freed_bytes >= 2);
        assert_eq!(store.offsets("rotate-gap").await.unwrap(), (101, 104));
        assert_eq!(std::fs::read(opened.path).unwrap(), b"CDE");
        let read = store.read_chunk("rotate-gap", 0, 32).await.unwrap();
        assert_eq!((read.from_offset, read.file_offset), (101, 0));
        assert_eq!(read.bytes, b"CDE");
    }

    #[tokio::test]
    async fn rotation_preserves_marker_mapping_for_a_retained_gap() {
        let root = tempfile::tempdir().unwrap();
        let mut limits = config(root.path());
        limits.per_session_bytes = 128;
        limits.total_bytes = 256;
        let store = TranscriptStore::open(limits.clone()).await.unwrap();
        let opened = store.create_session("rotate-keeps-gap").await.unwrap();
        store
            .append("rotate-keeps-gap", 0, &[b'p'; 80])
            .await
            .unwrap();
        store
            .record_gap("rotate-keeps-gap", 80, 100, TranscriptGapReason::SinkOutage)
            .await
            .unwrap();
        store
            .append("rotate-keeps-gap", 100, &[b't'; 60])
            .await
            .unwrap();

        let transcript = std::fs::read_to_string(&opened.path).unwrap();
        let marker = gap_marker_text(80, 100, TranscriptGapReason::SinkOutage);
        assert!(transcript.contains(&marker));
        drop(store);

        let reopened = TranscriptStore::open(limits).await.unwrap();
        let metadata = reopened.open_session("rotate-keeps-gap").await.unwrap();
        assert_eq!(metadata.earliest_offset, 44);
        assert_eq!(metadata.gaps[0].marker_bytes, marker.len() as u64);
        let tail = reopened
            .read_chunk("rotate-keeps-gap", 100, 60)
            .await
            .unwrap();
        assert_eq!(tail.bytes, vec![b't'; 60]);
        assert_eq!(tail.file_offset, 36 + marker.len() as u64);
    }

    #[tokio::test]
    async fn append_and_read_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("s1").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        store.append("s1", 5, b" world").await.unwrap();
        let entries = store.entries().await;
        assert_eq!(entries[0].total_bytes, 11);
        assert_eq!(store.read("s1", 6, 16).await.unwrap(), b"world");
        assert_eq!(opened.path.file_name().unwrap(), "s1.log");
    }

    #[tokio::test]
    async fn duplicate_append_is_idempotent() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("s1").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        store.append("s1", 3, b"lo world").await.unwrap();
        assert_eq!(store.read("s1", 0, 64).await.unwrap(), b"hello world");
    }

    #[tokio::test]
    async fn per_session_rotation_keeps_quota_and_records_no_gap() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("s1").await.unwrap();
        let rotations = store
            .append("s1", 0, "aé".repeat(20).as_bytes())
            .await
            .unwrap()
            .rotations;
        assert_eq!(rotations.len(), 1);
        assert!(rotations[0].freed_bytes > 0);
        let entries = store.entries().await;
        assert!(entries[0].earliest_offset > 0);
        let bytes = store.read("s1", 0, 128).await.unwrap();
        assert!(std::str::from_utf8(&bytes).is_ok());
        assert!(store.entries().await[0].total_bytes - entries[0].earliest_offset <= 32);
        assert!(
            store
                .find("s1")
                .await
                .unwrap()
                .operation
                .lock()
                .await
                .gaps
                .is_empty()
        );
    }

    #[tokio::test]
    async fn total_cap_evicts_finished_entries_first() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("done-old").await.unwrap();
        store.append("done-old", 0, &[b'x'; 32]).await.unwrap();
        store.seal("done-old", &completed_seal(32)).await.unwrap();
        store.create_session("done-new").await.unwrap();
        store.append("done-new", 0, &[b'z'; 32]).await.unwrap();
        store.seal("done-new", &completed_seal(32)).await.unwrap();
        store.create_session("live").await.unwrap();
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
    async fn total_pressure_trims_in_bulk_without_removing_active_archives() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("old").await.unwrap();
        store.append("old", 0, &[b'a'; 32]).await.unwrap();
        store.create_session("next").await.unwrap();
        store.append("next", 0, &[b'b'; 32]).await.unwrap();
        let old = store.find("old").await.unwrap();
        {
            let mut entry = old.operation.lock().await;
            entry.last_touched_ms = super::now_ms().saturating_sub(1000);
            old.publish(&entry);
        }
        // max_entries protects active writers. With all three still active,
        // reclaim enough of the oldest payload to leave room for more output.
        store.create_session("latest").await.unwrap();
        let rotations = store.append("latest", 0, b"c").await.unwrap().rotations;
        assert_eq!(
            rotations,
            vec![super::TranscriptRotation {
                broker_id: String::new(),
                session_id: "old".to_string(),
                freed_bytes: 8,
                removed: false,
            }]
        );
        let metadata = super::metadata_path(root.path(), "old");
        let checkpoint = std::fs::read(&metadata).unwrap();
        assert!(
            store
                .append("latest", 1, b"1234567")
                .await
                .unwrap()
                .rotations
                .is_empty()
        );
        assert_eq!(std::fs::read(metadata).unwrap(), checkpoint);
        assert_eq!(store.offsets("old").await.unwrap(), (8, 32));
        assert_eq!(store.read("old", 0, 99).await.unwrap(), [b'a'; 24]);
        assert_eq!(store.entries().await.len(), 3);
    }

    #[tokio::test]
    async fn metadata_reloads_offsets() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("s1").await.unwrap();
        store.append("s1", 0, b"hello").await.unwrap();
        drop(store);
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.entries().await[0].total_bytes, 5);
    }

    #[tokio::test]
    async fn ordinary_appends_keep_the_text_path_and_do_not_rewrite_metadata() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("append-only").await.unwrap();
        let metadata = super::metadata_path(root.path(), "append-only");
        let initial = std::fs::read(&metadata).unwrap();
        for (from, bytes) in [(0, b"abc"), (3, b"def"), (6, b"ghi")] {
            assert!(
                store
                    .append("append-only", from, bytes)
                    .await
                    .unwrap()
                    .rotations
                    .is_empty()
            );
        }
        assert_eq!(std::fs::read(&opened.path).unwrap(), b"abcdefghi");
        assert_eq!(std::fs::read(metadata).unwrap(), initial);
        assert!(!opened.path.with_extension("log.tmp").exists());
        drop(store);
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.offsets("append-only").await.unwrap(), (0, 9));
        assert_eq!(
            reopened.read("append-only", 0, 99).await.unwrap(),
            b"abcdefghi"
        );
    }

    #[tokio::test]
    async fn overflow_reclaims_a_quarter_then_returns_to_append_only() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("bulk").await.unwrap();
        store.append("bulk", 0, &[b'a'; 32]).await.unwrap();
        let rotated = store.append("bulk", 32, b"B").await.unwrap().rotations;
        assert_eq!(rotated[0].freed_bytes, 9);
        assert_eq!(store.offsets("bulk").await.unwrap(), (9, 33));
        let checkpoint = std::fs::read(super::metadata_path(root.path(), "bulk")).unwrap();
        assert!(
            store
                .append("bulk", 33, b"12345678")
                .await
                .unwrap()
                .rotations
                .is_empty()
        );
        assert_eq!(
            std::fs::read(super::metadata_path(root.path(), "bulk")).unwrap(),
            checkpoint
        );
        assert_eq!(std::fs::read(opened.path).unwrap().len(), 32);
    }

    #[tokio::test]
    async fn reopen_recovers_a_contiguous_tail_after_a_checkpointed_gap() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("tail-gap").await.unwrap();
        store.append("tail-gap", 0, b"pre").await.unwrap();
        store
            .record_gap("tail-gap", 3, 100, TranscriptGapReason::ReplayOverflow)
            .await
            .unwrap();
        store.append("tail-gap", 100, b"tail").await.unwrap();
        drop(store);
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.offsets("tail-gap").await.unwrap(), (0, 104));
        let tail = reopened.read_chunk("tail-gap", 3, 99).await.unwrap();
        assert_eq!(
            (tail.from_offset, tail.file_offset),
            (
                100,
                3 + b"\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\n"
                    .len() as u64
            )
        );
        assert_eq!(tail.bytes, b"tail");
        reopened.append("tail-gap", 100, b"tail!").await.unwrap();
        assert_eq!(reopened.read("tail-gap", 100, 99).await.unwrap(), b"tail!");
    }

    #[tokio::test]
    async fn a_failed_gap_checkpoint_is_retried_before_appending_its_tail() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("gap-retry").await.unwrap();
        store.append("gap-retry", 0, b"pre").await.unwrap();
        let temporary = super::metadata_path(root.path(), "gap-retry").with_extension("tlv.tmp");
        std::fs::create_dir(&temporary).unwrap();
        assert!(
            store
                .record_gap("gap-retry", 3, 100, TranscriptGapReason::ReplayOverflow)
                .await
                .is_err()
        );
        assert!(store.append("gap-retry", 100, b"tail").await.is_err());
        std::fs::remove_dir(temporary).unwrap();
        store.append("gap-retry", 100, b"tail").await.unwrap();
        drop(store);
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.offsets("gap-retry").await.unwrap(), (0, 104));
        assert_eq!(reopened.read("gap-retry", 100, 99).await.unwrap(), b"tail");
    }

    #[tokio::test]
    async fn one_archive_waiter_does_not_hold_the_catalog_or_another_archive() {
        let root = tempfile::tempdir().unwrap();
        let store = std::sync::Arc::new(TranscriptStore::open(config(root.path())).await.unwrap());
        store.create_session("blocked").await.unwrap();
        store.create_session("other").await.unwrap();
        let archive = store.find("blocked").await.unwrap();
        let held = archive.operation.clone().lock_owned().await;
        let reader = {
            let store = store.clone();
            tokio::spawn(async move { store.read("blocked", 0, 99).await })
        };
        tokio::task::yield_now().await;
        tokio::time::timeout(Duration::from_secs(1), store.append("other", 0, b"ready"))
            .await
            .unwrap()
            .unwrap();
        drop(held);
        assert!(reader.await.unwrap().unwrap().is_empty());
    }

    #[tokio::test]
    async fn count_pressure_preserves_unsealed_output_but_ttl_reclaims_it() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        store.create_session("old").await.unwrap();
        store.seal("old", &completed_seal(0)).await.unwrap();
        store.create_session("new").await.unwrap();
        store.seal("new", &completed_seal(0)).await.unwrap();
        store.create_session("active").await.unwrap();
        let rotations = store.maintain().await.unwrap();
        assert_eq!(rotations.len(), 1);
        assert!(rotations[0].removed);
        assert!(store.offsets("active").await.is_ok());
        let history = match store.find("new").await {
            Ok(archive) => archive,
            Err(_) => store.find("old").await.unwrap(),
        };
        let mut entry = history.operation.lock().await;
        entry.last_touched_ms = 0;
        history.publish(&entry);
        drop(entry);
        assert_eq!(store.maintain().await.unwrap().len(), 1);
        assert_eq!(store.entries().await.len(), 1);
        assert!(store.offsets("active").await.is_ok());
        let active = store.find("active").await.unwrap();
        {
            let mut entry = active.operation.lock().await;
            entry.last_touched_ms = 0;
            active.publish(&entry);
        }
        assert_eq!(store.maintain().await.unwrap().len(), 1);
        assert!(store.entries().await.is_empty());
    }

    #[tokio::test]
    async fn maintenance_keeps_successful_rotations_when_another_history_cannot_be_deleted() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let old = store.create_session("old-cleanup").await.unwrap();
        store.seal("old-cleanup", &completed_seal(0)).await.unwrap();
        let blocked = store.create_session("blocked-cleanup").await.unwrap();
        store
            .seal("blocked-cleanup", &completed_seal(0))
            .await
            .unwrap();
        store.create_session("active").await.unwrap();
        for (id, touched) in [("old-cleanup", 0), ("blocked-cleanup", 1)] {
            let archive = store.find(id).await.unwrap();
            let mut entry = archive.operation.lock().await;
            entry.last_touched_ms = touched;
            archive.publish(&entry);
        }
        let data_temp = old.path.with_extension("log.tmp");
        let metadata_temp =
            super::metadata_path(root.path(), "old-cleanup").with_extension("tlv.tmp");
        std::fs::write(&data_temp, b"abandoned").unwrap();
        std::fs::write(&metadata_temp, b"abandoned").unwrap();
        std::fs::remove_file(&blocked.path).unwrap();
        std::fs::create_dir(&blocked.path).unwrap();
        let rotations = store.maintain().await.unwrap();
        assert_eq!(rotations.len(), 1);
        assert_eq!(rotations[0].session_id, "old-cleanup");
        assert!(rotations[0].removed);
        assert!(!data_temp.exists() && !metadata_temp.exists());
        assert!(store.offsets("blocked-cleanup").await.is_ok());
        store.append("active", 0, b"unaffected").await.unwrap();
        store.seal("active", &completed_seal(10)).await.unwrap();
    }

    #[tokio::test]
    async fn reopen_drops_only_an_incomplete_final_utf8_character() {
        let root = tempfile::tempdir().unwrap();
        let store = TranscriptStore::open(config(root.path())).await.unwrap();
        let opened = store.create_session("partial").await.unwrap();
        store.append("partial", 0, b"good").await.unwrap();
        drop(store);
        use std::io::Write;
        std::fs::OpenOptions::new()
            .append(true)
            .open(&opened.path)
            .unwrap()
            .write_all(&[0xe2, 0x82])
            .unwrap();
        let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
        assert_eq!(reopened.offsets("partial").await.unwrap(), (0, 4));
        assert_eq!(std::fs::read(opened.path).unwrap(), b"good");
    }

    #[test]
    fn cancelling_a_pending_append_cannot_duplicate_its_physical_prefix() {
        use std::future::Future;
        use std::task::Poll;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let store = TranscriptStore::open(config(root.path())).await.unwrap();
            let opened = store.create_session("cancelled").await.unwrap();
            // Hold the sole blocking worker so the owned file write is really
            // pending when its waiting future is cancelled, independent of disk
            // speed and scheduler timing. Dropping release also unblocks on panic.
            let (release, blocker) = hold_file_worker();
            let payload = b"only-once";
            let mut write = Box::pin(store.append("cancelled", 0, payload));
            let result = std::future::poll_fn(|cx| Poll::Ready(write.as_mut().poll(cx))).await;
            assert!(result.is_pending());
            drop(write);
            release.send(()).unwrap();
            blocker.await.unwrap();
            store.append("cancelled", 0, payload).await.unwrap();
            assert_eq!(
                store.offsets("cancelled").await.unwrap(),
                (0, payload.len() as u64)
            );
            assert_eq!(std::fs::read(opened.path).unwrap(), payload);
        });
    }

    #[test]
    fn cancelling_a_compaction_waiter_keeps_the_file_owner_until_checkpointed() {
        use std::future::Future;
        use std::task::Poll;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let store = TranscriptStore::open(config(root.path())).await.unwrap();
            let opened = store.create_session("compact-cancel").await.unwrap();
            store
                .append("compact-cancel", 0, b"abcdefghijklmnop")
                .await
                .unwrap();
            let archive = store.find("compact-cancel").await.unwrap();
            let owner = archive.operation.clone().lock_owned().await;
            let (release, blocker) = hold_file_worker();
            let mut compact = Box::pin(store.compact(archive.clone(), owner, 8));
            let result = std::future::poll_fn(|cx| Poll::Ready(compact.as_mut().poll(cx))).await;
            assert!(result.is_pending());
            drop(compact);
            assert!(
                archive.operation.try_lock().is_err(),
                "accepted compaction owns its resource after cancellation"
            );
            release.send(()).unwrap();
            blocker.await.unwrap();
            assert_eq!(store.offsets("compact-cancel").await.unwrap(), (8, 16));
            assert_eq!(std::fs::read(&opened.path).unwrap(), b"ijklmnop");
            drop(store);
            let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
            assert_eq!(reopened.offsets("compact-cancel").await.unwrap(), (8, 16));
            assert_eq!(
                reopened.read("compact-cancel", 0, 99).await.unwrap(),
                b"ijklmnop"
            );
        });
    }

    #[test]
    fn cancelling_a_checkpoint_waiter_serializes_later_mapping_publication() {
        use std::future::Future;
        use std::task::Poll;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let store = TranscriptStore::open(config(root.path())).await.unwrap();
            store.create_session("checkpoint-cancel").await.unwrap();
            store.append("checkpoint-cancel", 0, b"pre").await.unwrap();
            let archive = store.find("checkpoint-cancel").await.unwrap();
            let (release, blocker) = hold_file_worker();
            let mut gap = Box::pin(store.record_gap(
                "checkpoint-cancel",
                3,
                100,
                TranscriptGapReason::ReplayOverflow,
            ));
            let result = std::future::poll_fn(|cx| Poll::Ready(gap.as_mut().poll(cx))).await;
            assert!(result.is_pending());
            drop(gap);
            assert!(archive.operation.try_lock().is_err());
            release.send(()).unwrap();
            blocker.await.unwrap();
            // This later checkpoint must wait for its abandoned predecessor's
            // write AND rename. Reusing the same temp path is now serialized.
            store
                .record_gap(
                    "checkpoint-cancel",
                    100,
                    200,
                    TranscriptGapReason::ReplayOverflow,
                )
                .await
                .unwrap();
            store
                .append("checkpoint-cancel", 200, b"tail")
                .await
                .unwrap();
            drop(store);
            let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
            assert_eq!(
                reopened.offsets("checkpoint-cancel").await.unwrap(),
                (0, 204)
            );
            assert_eq!(
                reopened.read("checkpoint-cancel", 3, 99).await.unwrap(),
                b"tail"
            );
        });
    }

    #[test]
    fn cancelling_a_history_removal_keeps_cleanup_owned_until_catalog_retirement() {
        use std::future::Future;
        use std::sync::atomic::Ordering::Relaxed;
        use std::task::Poll;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let mut limits = config(root.path());
            // A completed retirement receipt must be finalized independently
            // of both configured TTL and the remaining quota pressure.
            limits.ttl = Duration::from_secs(u64::MAX);
            let store = TranscriptStore::open(limits).await.unwrap();
            let opened = store.create_session("remove-cancel").await.unwrap();
            store.append("remove-cancel", 0, b"old text").await.unwrap();
            store
                .seal("remove-cancel", &completed_seal(8))
                .await
                .unwrap();
            let archive = store.find("remove-cancel").await.unwrap();
            let owner = archive.operation.clone().lock_owned().await;
            let (release, blocker) = hold_file_worker();
            let mut remove = Box::pin(store.remove_owned(archive.clone(), owner));
            let result = std::future::poll_fn(|cx| Poll::Ready(remove.as_mut().poll(cx))).await;
            assert!(result.is_pending());
            drop(remove);
            assert!(
                archive.operation.try_lock().is_err(),
                "accepted unlink keeps its owner after the waiter is cancelled"
            );
            release.send(()).unwrap();
            blocker.await.unwrap();
            assert!(archive.operation.lock().await.removed);
            assert!(!opened.path.exists());
            assert!(!super::metadata_path(root.path(), "remove-cancel").exists());
            assert_eq!(store.root.retained.load(Relaxed), 0);
            assert_eq!(store.root.count.load(Relaxed), 1);

            let rotations = store.maintain().await.unwrap();
            assert_eq!(
                rotations,
                vec![super::TranscriptRotation {
                    broker_id: String::new(),
                    session_id: "remove-cancel".to_string(),
                    freed_bytes: 8,
                    removed: true,
                }]
            );
            assert_eq!(store.root.count.load(Relaxed), 0);
            assert!(store.maintain().await.unwrap().is_empty());
            assert!(store.find("remove-cancel").await.is_err());

            let recreated = store.create_session("remove-cancel").await.unwrap();
            store.append("remove-cancel", 0, b"new text").await.unwrap();
            assert!(
                !store
                    .remove_from_catalog(&store.key("remove-cancel"), &archive)
                    .await
            );
            assert_eq!(store.root.count.load(Relaxed), 1);
            assert_eq!(std::fs::read(recreated.path).unwrap(), b"new text");
            assert_eq!(store.offsets("remove-cancel").await.unwrap(), (0, 8));
        });
    }

    #[test]
    fn cancelling_interrupted_tail_repair_cannot_truncate_a_later_append() {
        use std::future::Future;
        use std::io::Write;
        use std::task::Poll;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let store = TranscriptStore::open(config(root.path())).await.unwrap();
            let opened = store.create_session("repair-cancel").await.unwrap();
            store.append("repair-cancel", 0, b"good").await.unwrap();
            // Model an accepted append stopped inside its final UTF-8 character.
            std::fs::OpenOptions::new()
                .append(true)
                .open(&opened.path)
                .unwrap()
                .write_all(b"tail\xe2\x82")
                .unwrap();
            let archive = store.find("repair-cancel").await.unwrap();
            let mut owner = archive.operation.clone().lock_owned().await;
            owner.pending_append_end = Some(11);
            let (release, blocker) = hold_file_worker();
            let mut repair = Box::pin(store.recover_pending_append(archive.clone(), owner));
            let result = std::future::poll_fn(|cx| Poll::Ready(repair.as_mut().poll(cx))).await;
            assert!(result.is_pending());
            drop(repair);
            assert!(
                archive.operation.try_lock().is_err(),
                "accepted truncation owns its file until its mapping is repaired"
            );
            release.send(()).unwrap();
            blocker.await.unwrap();

            // Retrying the original range keeps the complete prefix and adds
            // its missing character only after the abandoned repair finishes.
            store
                .append("repair-cancel", 4, "tail€".as_bytes())
                .await
                .unwrap();
            store.append("repair-cancel", 11, b"!").await.unwrap();
            assert_eq!(store.offsets("repair-cancel").await.unwrap(), (0, 12));
            assert_eq!(
                std::fs::read(&opened.path).unwrap(),
                "goodtail€!".as_bytes()
            );
            drop(store);
            let reopened = TranscriptStore::open(config(root.path())).await.unwrap();
            assert_eq!(reopened.offsets("repair-cancel").await.unwrap(), (0, 12));
            assert_eq!(
                reopened.read("repair-cancel", 0, 99).await.unwrap(),
                "goodtail€!".as_bytes()
            );
        });
    }

    #[test]
    fn gap_reason_uses_expected_wire_name() {
        let json = serde_json::to_string(&TranscriptGapReason::TranscriptTrim).unwrap();
        assert_eq!(json, "\"transcript_trim\"");
    }
}
