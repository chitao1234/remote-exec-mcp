//! Broker exec ownership. SessionRecord is the only result/delivery/intent authority.
use crate::daemon_client::DaemonClientError;
use crate::exec_stream::{ExecEvent, ExecStream};
use crate::session_store::{SessionRecord, SessionStore};
use crate::target::TargetBackend;
use crate::transcript_sink::RemoteTranscriptSink;
use futures_util::FutureExt;
use remote_exec_host::exec::transcript_store::{
    TranscriptConfig, TranscriptGapReason, TranscriptStore,
};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::limits;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::*;
use std::collections::{HashMap, VecDeque};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};
use tokio::sync::{Mutex, OnceCell, OwnedMutexGuard, watch};
use tokio_util::sync::CancellationToken;
const BYTES_PER_TOKEN: u64 = 4;
const DEFAULT_MAX_OUTPUT_TOKENS: u64 = 10_000;
const RELAY_MIN_BACKOFF: Duration = Duration::from_millis(100);
const RELAY_MAX_BACKOFF: Duration = Duration::from_secs(5);

pub(crate) fn cleanup_deadline() -> tokio::time::Instant {
    tokio::time::Instant::now() + Duration::from_secs(10)
}

async fn wait_cleanup_retry(delay: &mut Duration) {
    tokio::time::sleep(*delay).await;
    *delay = (*delay * 2).min(RELAY_MAX_BACKOFF);
}

#[derive(Clone)]
pub(crate) enum ViewTranscript {
    Local(Arc<TranscriptStore>),
    Remote(RemoteTranscriptSink),
    Memory,
}
#[derive(Debug, thiserror::Error)]
#[error("exec archive is unavailable: {error}")]
struct ArchiveFailure {
    error: DomainError,
    known_terminal: Option<SourceTerminal>,
}

// Only archive operations use this marker. In particular, an interrupted mux
// stream and a failed SessionRecord commit must not become archive failures.
fn archive_operation_error(
    transcript: &ViewTranscript,
    error: anyhow::Error,
    known_terminal: Option<SourceTerminal>,
    code: RpcErrorCode,
) -> anyhow::Error {
    let domain = match transcript {
        ViewTranscript::Memory => None,
        ViewTranscript::Local(_) => error
            .chain()
            .find_map(|cause| cause.downcast_ref::<std::io::Error>())
            .and_then(|io| {
                use std::io::ErrorKind;
                if matches!(
                    io.kind(),
                    ErrorKind::Interrupted | ErrorKind::WouldBlock | ErrorKind::TimedOut
                ) {
                    return None;
                }
                let phase = match code {
                    RpcErrorCode::FileReadFailed => "read",
                    _ => "write",
                };
                Some(remote_exec_proto::system_error::with_io(
                    DomainError::new(code, "")
                        .with_operation("exec_archive")
                        .with_extension(
                            "phase",
                            remote_exec_proto::id_tlv::extensions::ExtensionValue::string(phase),
                        ),
                    None,
                    io,
                ))
            }),
        ViewTranscript::Remote(_) => error
            .downcast_ref::<DomainError>()
            .filter(|domain| !domain.retryable)
            .cloned(),
    };
    if let Some(error) = domain {
        ArchiveFailure {
            error,
            known_terminal,
        }
        .into()
    } else {
        error
    }
}
struct ArchiveOpen {
    path: Option<String>,
    received: u64,
    total: u64,
    earliest: u64,
    seal: Option<TranscriptSeal>,
    gaps: Option<Vec<GapInfo>>,
}
impl ArchiveOpen {
    fn expired(record: &SessionRecord, seal: Option<TranscriptSeal>, through: u64) -> Self {
        let completion = seal
            .as_ref()
            .map(|seal| &seal.completion)
            .or(record.completion.as_ref());
        let terminal = completion.and_then(|completion| match completion {
            BrokerCompletion::Captured(terminal) => Some(terminal),
            BrokerCompletion::SourceLost(lost) => lost.known_terminal.as_ref(),
        });
        Self {
            path: None,
            received: through,
            total: terminal.map_or(through, |terminal| through.max(terminal.final_offset)),
            earliest: through,
            seal,
            gaps: None,
        }
    }
}

fn archive_missing(error: &anyhow::Error) -> bool {
    error
        .downcast_ref::<std::io::Error>()
        .is_some_and(|error| error.kind() == std::io::ErrorKind::NotFound)
        || error.downcast_ref::<DomainError>().is_some_and(|error| {
            error.code.as_str() == RpcErrorCode::TranscriptNotFound.wire_value()
        })
}

async fn open_archive(
    record: &SessionRecord,
    transcript: &ViewTranscript,
    create_new: bool,
    from_offset: u64,
) -> anyhow::Result<ArchiveOpen> {
    match transcript {
        ViewTranscript::Memory => Ok(if create_new {
            ArchiveOpen {
                path: None,
                received: 0,
                total: 0,
                earliest: 0,
                seal: None,
                gaps: Some(Vec::new()),
            }
        } else {
            ArchiveOpen::expired(record, None, record.captured_through)
        }),
        ViewTranscript::Local(store) => {
            let opened = if create_new {
                store.create_session(&record.session_id).await
            } else if record.completion.is_none() {
                store
                    .continue_session(&record.session_id, from_offset)
                    .await
            } else {
                store.open_session(&record.session_id).await
            }
            .map_err(|error| {
                if create_new && error.kind() == std::io::ErrorKind::AlreadyExists {
                    anyhow::Error::from(DomainError::new(
                        RpcErrorCode::TranscriptExists,
                        "transcript name is already in use",
                    ))
                } else {
                    error.into()
                }
            })?;
            Ok(ArchiveOpen {
                path: Some(opened.path.display().to_string()),
                received: opened.received_offset,
                total: opened.total_bytes,
                earliest: opened.earliest_offset,
                seal: opened.seal,
                gaps: Some(
                    opened
                        .gaps
                        .into_iter()
                        .map(|gap| GapInfo {
                            from_offset: gap.from_offset,
                            to_offset: gap.to_offset,
                            reason: match gap.reason {
                                TranscriptGapReason::TranscriptTrim => GapReason::TranscriptTrim,
                                TranscriptGapReason::ReplayOverflow => GapReason::ReplayOverflow,
                                TranscriptGapReason::SinkOutage => GapReason::SinkOutage,
                            },
                        })
                        .collect(),
                ),
            })
        }
        ViewTranscript::Remote(sink) => {
            let opened = if create_new {
                sink.open_with_mode(true).await
            } else if record.completion.is_none() {
                sink.continue_from(from_offset).await
            } else {
                sink.open().await
            }?;
            Ok(ArchiveOpen {
                path: Some(opened.path),
                received: opened.received_offset,
                total: opened.total_bytes,
                earliest: opened.earliest_offset,
                seal: opened.seal,
                gaps: opened.gaps,
            })
        }
    }
}
struct PreviewCache {
    delta: DeltaBuffer,
    total: u64,
    earliest: u64,
    gap_generation: u64,
    reported_gap: u64,
    // Sorted, non-overlapping logical ranges; insertions preserve this order.
    gaps: Vec<PendingGap>,
}
#[derive(Debug, Clone)]
struct PendingGap {
    generation: u64,
    info: GapInfo,
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ExecViewStatus {
    Running,
    Exited,
    Lost,
}
impl ExecViewStatus {
    pub(crate) fn wire_value(self) -> &'static str {
        match self {
            Self::Running => "running",
            Self::Exited => "exited",
            Self::Lost => "lost",
        }
    }
}
fn projection(
    completion: Option<&BrokerCompletion>,
) -> (ExecViewStatus, Option<i32>, Option<DomainError>, u64) {
    match completion {
        None => (ExecViewStatus::Running, None, None, 0),
        Some(BrokerCompletion::Captured(terminal)) => match &terminal.outcome {
            SourceOutcome::Exited(exit) => (
                ExecViewStatus::Exited,
                Some(match exit {
                    ProcessExit::Code(code) => *code,
                    ProcessExit::Signal(signal) => 128 + *signal,
                }),
                None,
                terminal.wall_time_ms,
            ),
            SourceOutcome::CaptureFailed(failure) => (
                ExecViewStatus::Lost,
                None,
                Some(remote_exec_mux::wire_to_domain(&failure.error)),
                terminal.wall_time_ms,
            ),
        },
        Some(BrokerCompletion::SourceLost(lost)) => (
            ExecViewStatus::Lost,
            None,
            lost.error.as_ref().map(remote_exec_mux::wire_to_domain),
            lost.known_terminal
                .as_ref()
                .map_or(0, |terminal| terminal.wall_time_ms),
        ),
    }
}
#[derive(Debug, Clone, PartialEq)]
pub(crate) struct ExecFetch {
    pub(crate) text: String,
    pub(crate) from_offset: u64,
    pub(crate) to_offset: u64,
    pub(crate) total_bytes: u64,
    pub(crate) earliest_offset: u64,
    pub(crate) delta_token_count: u64,
    pub(crate) truncated: bool,
    pub(crate) gap: bool,
    pub(crate) output_path: Option<String>,
    pub(crate) status: ExecViewStatus,
    pub(crate) exit_code: Option<i32>,
    pub(crate) wall_time_seconds: f64,
    pub(crate) running: bool,
    pub(crate) error: Option<DomainError>,
}
pub(crate) struct ExecView {
    pub(crate) public_session_id: String,
    pub(crate) target: String,
    sessions: SessionStore,
    transcript: ViewTranscript,
    transcript_path: Option<String>,
    started_at: Instant,
    cache: StdMutex<PreviewCache>,
    capture_lock: Mutex<()>,
    fetch_gate: Arc<Mutex<()>>,
    cancel: CancellationToken,
}
impl ExecView {
    pub(crate) fn received(&self) -> u64 {
        self.sessions
            .captured_through(&self.public_session_id)
            .unwrap_or_else(|| {
                self.cache
                    .lock()
                    .unwrap_or_else(|p| p.into_inner())
                    .delta
                    .end_offset()
            })
    }
    pub(crate) fn delivered(&self) -> u64 {
        self.sessions.delivered_through(&self.public_session_id)
    }
    pub(crate) fn is_running(&self) -> bool {
        self.sessions.is_running(&self.public_session_id)
    }
    pub(crate) fn status(&self) -> ExecViewStatus {
        projection(self.sessions.completion(&self.public_session_id).as_ref()).0
    }
    pub(crate) fn cancel(&self) {
        self.cancel.cancel();
    }
    pub(crate) async fn discard_unpublished(&self) {
        if let ViewTranscript::Local(store) = &self.transcript {
            if let Err(error) = store.discard_empty(&self.public_session_id).await {
                tracing::warn!(session_id = %self.public_session_id, error = %format_args!("{error:#}"),
                    "unused transcript cleanup deferred to retention");
            }
        }
    }
    pub(crate) fn is_closing(&self) -> bool {
        self.sessions.intent(&self.public_session_id).is_some()
    }
    async fn observe_replay(&self, replay: &ReplayInfo) {
        let mut cache = self.cache.lock().unwrap_or_else(|p| p.into_inner());
        cache.earliest = cache.earliest.max(replay.earliest_offset);
        cache.total = cache.total.max(replay.total_bytes);
    }
    #[cfg(test)]
    async fn append(&self, from: u64, text: &str) -> anyhow::Result<()> {
        self.append_bytes(from, text.as_bytes()).await
    }
    async fn append_bytes(&self, from: u64, text: &[u8]) -> anyhow::Result<()> {
        let _capture = self.capture_lock.lock().await;
        let through = self.received();
        anyhow::ensure!(from <= through, "exec output is missing an explicit gap");
        let skip = (through - from).min(text.len() as u64) as usize;
        if skip == text.len() {
            return Ok(());
        }
        let text = &text[skip..];
        let saved = match &self.transcript {
            ViewTranscript::Memory => Ok(self
                .cache
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .earliest),
            ViewTranscript::Local(store) => store
                .append(&self.public_session_id, through, text)
                .await
                .map(|result| result.earliest_offset)
                .map_err(anyhow::Error::from),
            ViewTranscript::Remote(sink) => sink
                .append(through, text)
                .await
                .map(|result| result.earliest_offset),
        };
        let earliest = saved.map_err(|error| {
            archive_operation_error(&self.transcript, error, None, RpcErrorCode::FileWriteFailed)
        })?;
        self.publish_append(through, text);
        self.observe_retention(earliest);
        Ok(())
    }

    fn observe_retention(&self, earliest: u64) {
        let delivered = self.delivered();
        let mut cache = self.cache.lock().unwrap_or_else(|p| p.into_inner());
        let previous = cache.earliest;
        cache.earliest = cache.earliest.max(earliest);
        if earliest > delivered {
            if earliest > previous {
                let from_offset = delivered.max(previous);
                let generation = cache.gap_generation.wrapping_add(1);
                if insert_uncovered_retention_gaps(
                    &mut cache.gaps,
                    from_offset,
                    earliest,
                    generation,
                ) {
                    cache.gap_generation = generation;
                }
            }
            // A cumulative receipt may cover several queued appends. Apply its
            // retained base to each published slice, including earlier slices.
            let end = earliest.min(cache.delta.end_offset());
            if end > cache.delta.start_offset {
                cache.delta.discard_through(end);
            }
        }
    }

    fn publish_append(&self, through: u64, text: &[u8]) {
        let end = through + text.len() as u64;
        {
            let mut cache = self.cache.lock().unwrap_or_else(|p| p.into_inner());
            cache.delta.push(through, text);
            cache.total = cache.total.max(end);
        }
        self.sessions.capture(&self.public_session_id, end);
    }
    async fn record_gap(&self, gap: GapInfo) -> anyhow::Result<()> {
        let _capture = self.capture_lock.lock().await;
        if gap.to_offset <= self.received() {
            return Ok(());
        }
        let saved = match &self.transcript {
            ViewTranscript::Memory => Ok(self
                .cache
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .earliest),
            ViewTranscript::Local(store) => {
                let reason = match gap.reason {
                    GapReason::ReplayOverflow => TranscriptGapReason::ReplayOverflow,
                    GapReason::SinkOutage => TranscriptGapReason::SinkOutage,
                    GapReason::TranscriptTrim => TranscriptGapReason::TranscriptTrim,
                };
                store
                    .record_gap(
                        &self.public_session_id,
                        gap.from_offset,
                        gap.to_offset,
                        reason,
                    )
                    .await
                    .map(|result| result.earliest_offset)
                    .map_err(anyhow::Error::from)
            }
            ViewTranscript::Remote(sink) => sink
                .record_gap(gap.clone())
                .await
                .map(|result| result.earliest_offset),
        };
        let earliest = saved.map_err(|error| {
            archive_operation_error(&self.transcript, error, None, RpcErrorCode::FileWriteFailed)
        })?;
        self.observe_retention(earliest);
        let gap_end = gap.to_offset;
        {
            let mut cache = self.cache.lock().unwrap_or_else(|p| p.into_inner());
            if matches!(&self.transcript, ViewTranscript::Memory) {
                cache.delta = DeltaBuffer::recovered(
                    gap.to_offset,
                    gap.to_offset,
                    Vec::new(),
                    gap.to_offset,
                    Vec::new(),
                );
            }
            cache.delta.break_at_gap(gap.to_offset);
            cache.delta.advance_to(gap.to_offset);
            cache.total = cache.total.max(gap.to_offset);
            cache.earliest = cache.earliest.max(gap.to_offset);
            cache.gap_generation = cache.gap_generation.wrapping_add(1);
            let generation = cache.gap_generation;
            insert_pending_gap(
                &mut cache.gaps,
                PendingGap {
                    generation,
                    info: gap,
                },
            );
        }
        self.sessions.capture(&self.public_session_id, gap_end);
        Ok(())
    }
    async fn seal_completion(&self, completion: &BrokerCompletion) -> anyhow::Result<Option<u64>> {
        if let Some(existing) = self.sessions.completion(&self.public_session_id) {
            anyhow::ensure!(&existing == completion, "conflicting broker completion");
            return Ok(None);
        }
        let captured_through = self
            .sessions
            .captured_through(&self.public_session_id)
            .context("exec mapping disappeared before completion")?;
        let seal = TranscriptSeal {
            completion: completion.clone(),
            captured_through,
        };
        let sealed = match &self.transcript {
            ViewTranscript::Memory => Ok(None),
            ViewTranscript::Local(store) => store
                .seal(&self.public_session_id, &seal)
                .await
                .map(|result| result.earliest_offset)
                .map(Some)
                .map_err(anyhow::Error::from),
            ViewTranscript::Remote(sink) => sink
                .seal(seal)
                .await
                .map(|result| Some(result.earliest_offset)),
        };
        let earliest = sealed.map_err(|error| {
            let terminal = match completion {
                BrokerCompletion::Captured(terminal) => Some(terminal.clone()),
                BrokerCompletion::SourceLost(lost) => lost.known_terminal.clone(),
            };
            archive_operation_error(
                &self.transcript,
                error,
                terminal,
                RpcErrorCode::FileWriteFailed,
            )
        })?;
        if let Some(earliest) = earliest {
            self.observe_retention(earliest);
        }
        Ok(Some(captured_through))
    }

    async fn commit_completion(&self, completion: BrokerCompletion) -> anyhow::Result<()> {
        if let Some(captured_through) = self.seal_completion(&completion).await? {
            self.sessions
                .complete(&self.public_session_id, captured_through, completion)
                .await?;
        }
        Ok(())
    }
    pub(crate) async fn mark_lost(&self, reason: ExecLossReason) -> anyhow::Result<()> {
        if self.sessions.has_completion(&self.public_session_id) {
            return Ok(());
        }
        self.commit_completion(BrokerCompletion::SourceLost(ExecSourceLost {
            reason,
            error: None,
            known_terminal: None,
        }))
        .await
    }
    pub(crate) async fn wait_until_finished(&self, timeout: Duration) {
        let mut changes = self.sessions.subscribe();
        let _ = tokio::time::timeout(timeout, async {
            while self.is_running() {
                if changes.changed().await.is_err() {
                    break;
                }
            }
        })
        .await;
    }
    pub(crate) async fn prepare_fetch(
        self: &Arc<Self>,
        max: Option<u32>,
    ) -> anyhow::Result<ExecFetchHandoff> {
        let gate = self.fetch_gate.clone().lock_owned().await;
        let _capture = self.capture_lock.lock().await;
        let record = self
            .sessions
            .snapshot(&self.public_session_id)
            .ok_or_else(|| {
                DomainError::new(
                    RpcErrorCode::UnknownSession,
                    "exec mapping ended before the fetch was prepared",
                )
            })?;
        let cache = self.cache.lock().unwrap_or_else(|p| p.into_inner());
        let rendered = cache.delta.render(
            self.transcript_path.as_deref(),
            max,
            &cache.gaps,
            cache.reported_gap,
        );
        let (status, exit_code, error, wall) = projection(record.completion.as_ref());
        let fetch = ExecFetch {
            text: rendered.text,
            from_offset: rendered.from_offset,
            to_offset: record.captured_through,
            total_bytes: cache.total.max(record.captured_through),
            earliest_offset: cache.earliest,
            delta_token_count: output_bytes_between_pending(
                record.delivery.through_offset(),
                record.captured_through,
                &cache.gaps,
            )
            .div_ceil(BYTES_PER_TOKEN),
            truncated: rendered.omitted > 0,
            gap: cache.gap_generation > cache.reported_gap,
            output_path: self.transcript_path.clone(),
            status,
            exit_code,
            wall_time_seconds: if record.completion.is_none() {
                self.started_at.elapsed().as_secs_f64()
            } else {
                wall as f64 / 1000.0
            },
            running: record.completion.is_none(),
            error,
        };
        let receipt = ExecDeliveryReceipt {
            through: fetch.to_offset,
            terminal: !fetch.running,
            gap_generation: cache.gap_generation,
            view: self.clone(),
            _gate: gate,
            creation: None,
        };
        Ok(ExecFetchHandoff { fetch, receipt })
    }
}
pub(crate) struct ExecFetchHandoff {
    fetch: ExecFetch,
    receipt: ExecDeliveryReceipt,
}
impl ExecFetchHandoff {
    #[cfg(test)]
    pub(crate) fn fetch(&self) -> &ExecFetch {
        &self.fetch
    }
    pub(crate) fn into_parts(self) -> (ExecFetch, ExecDeliveryReceipt) {
        (self.fetch, self.receipt)
    }
    pub(crate) fn with_creation(mut self, creation: ExecCreationInterest) -> Self {
        self.receipt.creation = Some(creation);
        self
    }
    #[cfg(test)]
    pub(crate) fn accept(self) {
        self.receipt.accept();
    }
}

/// The publication boundary retains only delivery metadata and its gate. The
/// rendered output allocation has already moved into the caller's result.
pub(crate) struct ExecDeliveryReceipt {
    through: u64,
    terminal: bool,
    gap_generation: u64,
    view: Arc<ExecView>,
    _gate: OwnedMutexGuard<()>,
    creation: Option<ExecCreationInterest>,
}
impl ExecDeliveryReceipt {
    pub(crate) fn accept(mut self) {
        self.view.sessions.publish_delivered(
            &self.view.public_session_id,
            self.through,
            self.terminal,
        );
        let mut cache = self.view.cache.lock().unwrap_or_else(|p| p.into_inner());
        cache.delta.discard_through(self.through);
        cache.reported_gap = cache.reported_gap.max(self.gap_generation);
        cache
            .gaps
            .retain(|gap| gap.generation > self.gap_generation);
        if let Some(creation) = self.creation.take() {
            creation.accept();
        }
    }
}
pub(crate) struct ExecCreationInterest {
    cancel: CancellationToken,
    accepted: bool,
}
impl ExecCreationInterest {
    pub(crate) fn new() -> Self {
        Self {
            cancel: CancellationToken::new(),
            accepted: false,
        }
    }
    pub(crate) fn cancellation(&self) -> CancellationToken {
        self.cancel.clone()
    }
    fn accept(mut self) {
        self.accepted = true;
    }
}
impl Drop for ExecCreationInterest {
    fn drop(&mut self) {
        if !self.accepted {
            self.cancel.cancel();
        }
    }
}
use anyhow::Context;
struct Rendered {
    text: String,
    from_offset: u64,
    omitted: u64,
}

#[derive(Default)]
struct DeltaBuffer {
    head: Vec<u8>,
    tail: VecDeque<u8>,
    start_offset: u64,
    tail_start_offset: u64,
    end_offset: u64,
}

impl DeltaBuffer {
    #[cfg(test)]
    fn new(offset: u64) -> Self {
        Self {
            start_offset: offset,
            tail_start_offset: offset,
            end_offset: offset,
            ..Self::default()
        }
    }

    fn recovered(
        start_offset: u64,
        end_offset: u64,
        head: Vec<u8>,
        tail_start_offset: u64,
        tail: Vec<u8>,
    ) -> Self {
        Self {
            head,
            tail: tail.into_iter().collect(),
            start_offset,
            tail_start_offset,
            end_offset,
        }
    }

    #[cfg(test)]
    fn start_offset(&self) -> u64 {
        self.start_offset
    }

    fn end_offset(&self) -> u64 {
        self.end_offset
    }

    fn advance_to(&mut self, offset: u64) {
        self.end_offset = self.end_offset.max(offset);
    }

    fn break_at_gap(&mut self, offset: u64) {
        self.tail.clear();
        self.tail_start_offset = offset;
    }

    fn push(&mut self, from: u64, bytes: &[u8]) {
        let head_limit = max_head_bytes();
        let mut remaining = bytes;
        let mut remaining_from = from;
        if self.head.len() < head_limit && self.start_offset + self.head.len() as u64 == from {
            let take = (head_limit - self.head.len()).min(remaining.len());
            self.head.extend_from_slice(&remaining[..take]);
            remaining = &remaining[take..];
            remaining_from += take as u64;
        }
        let tail_limit = max_tail_bytes();
        if tail_limit == 0 {
            self.tail.clear();
        } else if !remaining.is_empty() {
            if self.tail.is_empty()
                || self.tail_start_offset + self.tail.len() as u64 != remaining_from
            {
                self.tail.clear();
                self.tail_start_offset = remaining_from;
            }
            if remaining.len() >= tail_limit {
                self.tail = remaining[remaining.len() - tail_limit..]
                    .iter()
                    .copied()
                    .collect();
                self.tail_start_offset =
                    remaining_from + remaining.len() as u64 - tail_limit as u64;
            } else {
                let overflow = self
                    .tail
                    .len()
                    .saturating_add(remaining.len())
                    .saturating_sub(tail_limit);
                self.tail.drain(..overflow);
                self.tail_start_offset += overflow as u64;
                self.tail.extend(remaining.iter().copied());
            }
        }
        self.end_offset = self.end_offset.max(from + bytes.len() as u64);
    }

    fn discard_through(&mut self, offset: u64) {
        let offset = offset.clamp(self.start_offset, self.end_offset);
        let head_end = self.start_offset + self.head.len() as u64;
        let head_remove = offset
            .saturating_sub(self.start_offset)
            .min(self.head.len() as u64);
        self.head.drain(..head_remove as usize);
        let tail_remove = offset
            .saturating_sub(self.tail_start_offset)
            .min(self.tail.len() as u64);
        self.tail.drain(..tail_remove as usize);
        self.tail_start_offset += tail_remove;
        self.start_offset = offset;
        if offset >= head_end && self.tail_start_offset == offset {
            let take = self.tail.len().min(max_head_bytes());
            self.head.extend(self.tail.drain(..take));
            self.tail_start_offset += take as u64;
        }
    }

    fn render(
        &self,
        path: Option<&str>,
        max_output_tokens: Option<u32>,
        gaps: &[PendingGap],
        reported_gap: u64,
    ) -> Rendered {
        let limit_tokens = u64::from(max_output_tokens.unwrap_or(DEFAULT_MAX_OUTPUT_TOKENS as u32))
            .min(limits::MAX_PREVIEW_TOKENS);
        let budget = (limit_tokens * BYTES_PER_TOKEN) as usize;
        if budget == 0 && !gaps.iter().any(|gap| gap.generation > reported_gap) {
            return Rendered {
                text: String::new(),
                from_offset: self.start_offset,
                omitted: output_bytes_between_pending(self.start_offset, self.end_offset, gaps),
            };
        }
        let head_len = self.head.len().min(budget / 2);
        let tail_len = self.tail.len().min(budget - head_len);
        let tail_skip = self.tail.len() - tail_len;
        let tail_from = self.tail_start_offset + tail_skip as u64;
        let tail: Vec<u8> = self.tail.iter().copied().skip(tail_skip).collect();
        let mut parts = Vec::new();
        if head_len > 0 {
            parts.push(PreviewPart::Output {
                from: self.start_offset,
                to: self.start_offset + head_len as u64,
                text: String::from_utf8_lossy(&self.head[..head_len]).into_owned(),
            });
        }
        if tail_len > 0 {
            parts.push(PreviewPart::Output {
                from: tail_from,
                to: tail_from + tail_len as u64,
                text: String::from_utf8_lossy(&tail).into_owned(),
            });
        }
        for gap in gaps
            .iter()
            .filter(|gap| gap.generation > reported_gap)
            .map(|gap| &gap.info)
        {
            let from = gap.from_offset.max(self.start_offset);
            let to = gap.to_offset.min(self.end_offset);
            if to > from {
                parts.push(PreviewPart::Gap(from, to, gap.reason));
            }
        }
        parts.sort_by_key(PreviewPart::from);

        let mut text = String::new();
        let mut cursor = self.start_offset;
        let mut omitted = 0u64;
        let mut gap_cursor = 0;
        for part in parts {
            let from = part.from().max(cursor);
            if from > cursor {
                let bytes = output_bytes_between_pending_from(cursor, from, gaps, &mut gap_cursor);
                if bytes > 0 {
                    omitted += bytes;
                    text.push_str(&omitted_marker(path, bytes, cursor, from));
                }
            }
            match part {
                PreviewPart::Output {
                    to, text: output, ..
                } => {
                    if to > cursor {
                        text.push_str(&output);
                        cursor = to;
                    }
                }
                PreviewPart::Gap(from, to, reason) => {
                    if to > cursor {
                        let from = from.max(cursor);
                        text.push_str(&gap_marker(from, to, reason));
                        cursor = to;
                    }
                }
            }
        }
        if cursor < self.end_offset {
            let bytes =
                output_bytes_between_pending_from(cursor, self.end_offset, gaps, &mut gap_cursor);
            if bytes > 0 {
                omitted += bytes;
                text.push_str(&omitted_marker(path, bytes, cursor, self.end_offset));
            }
        }
        Rendered {
            text,
            from_offset: self.start_offset,
            omitted,
        }
    }
}

enum PreviewPart {
    Output { from: u64, to: u64, text: String },
    Gap(u64, u64, GapReason),
}

impl PreviewPart {
    fn from(&self) -> u64 {
        match self {
            Self::Output { from, .. } | Self::Gap(from, ..) => *from,
        }
    }
}

fn output_bytes_between_pending(from: u64, to: u64, gaps: &[PendingGap]) -> u64 {
    let mut cursor = 0;
    output_bytes_between_pending_from(from, to, gaps, &mut cursor)
}

/// Count retained payload in an increasing interval, using the already sorted
/// gap list. `next_gap` lets preview rendering sweep the ranges once instead
/// of rescanning every gap for each omitted output part.
fn output_bytes_between_pending_from(
    from: u64,
    to: u64,
    gaps: &[PendingGap],
    next_gap: &mut usize,
) -> u64 {
    if to <= from {
        return 0;
    }
    while *next_gap < gaps.len() && gaps[*next_gap].info.to_offset <= from {
        *next_gap += 1;
    }
    let mut missing = 0u64;
    let mut cursor = from;
    let mut index = *next_gap;
    while index < gaps.len() {
        let gap = &gaps[index].info;
        if gap.from_offset >= to {
            break;
        }
        if gap.to_offset > cursor {
            let end = gap.to_offset.min(to);
            missing = missing.saturating_add(end - gap.from_offset.max(cursor));
            cursor = end;
        }
        if gap.to_offset <= to {
            index += 1;
        } else {
            break;
        }
    }
    *next_gap = index;
    to - from - missing
}

fn fill_gap_range(gaps: &mut Vec<GapInfo>, from: u64, to: u64, reason: GapReason) {
    let uncovered = uncovered_gap_ranges(
        gaps.iter().map(|gap| (gap.from_offset, gap.to_offset)),
        from,
        to,
        reason,
    );
    gaps.extend(uncovered);
}

fn pending_gap_key(gap: &PendingGap) -> (u64, u64, u64) {
    (gap.info.from_offset, gap.info.to_offset, gap.generation)
}

fn insert_pending_gap(gaps: &mut Vec<PendingGap>, gap: PendingGap) {
    let key = pending_gap_key(&gap);
    let index = gaps.partition_point(|existing| pending_gap_key(existing) <= key);
    gaps.insert(index, gap);
}

/// Merge two offset-sorted gap lists without re-sorting or changing their
/// publication generations. Retention additions are disjoint from existing
/// gaps and are emitted in offset order by `uncovered_gap_ranges`.
fn merge_pending_gap_ranges(
    existing: &[PendingGap],
    additions: Vec<PendingGap>,
) -> Vec<PendingGap> {
    let mut existing = existing.iter().cloned().peekable();
    let mut additions = additions.into_iter().peekable();
    let mut merged = Vec::with_capacity(existing.len() + additions.len());

    while existing.peek().is_some() && additions.peek().is_some() {
        match (existing.peek(), additions.peek()) {
            (Some(left), Some(right)) if pending_gap_key(left) <= pending_gap_key(right) => {
                merged.push(existing.next().expect("peeked existing gap"));
            }
            (Some(_), Some(_)) => {
                merged.push(additions.next().expect("peeked retention gap"));
            }
            _ => unreachable!("both gap lists were checked as non-empty"),
        }
    }
    merged.extend(existing);
    merged.extend(additions);
    merged
}

fn insert_uncovered_retention_gaps(
    gaps: &mut Vec<PendingGap>,
    from: u64,
    to: u64,
    generation: u64,
) -> bool {
    if to <= from {
        return false;
    }
    // Retention only advances. Binary-search directly to the portion that can
    // overlap this newly lost range; ordinary trims then append at the end
    // without walking or rebuilding older pending gaps.
    let start = gaps.partition_point(|gap| gap.info.to_offset <= from);
    let end = start + gaps[start..].partition_point(|gap| gap.info.from_offset < to);
    let additions = uncovered_gap_ranges(
        gaps[start..end]
            .iter()
            .map(|gap| (gap.info.from_offset, gap.info.to_offset)),
        from,
        to,
        GapReason::TranscriptTrim,
    )
    .into_iter()
    .map(|info| PendingGap { generation, info })
    .collect::<Vec<_>>();
    if additions.is_empty() {
        return false;
    }
    let replacement = merge_pending_gap_ranges(&gaps[start..end], additions);
    gaps.splice(start..end, replacement);
    true
}

fn uncovered_gap_ranges(
    gaps: impl Iterator<Item = (u64, u64)>,
    from: u64,
    to: u64,
    reason: GapReason,
) -> Vec<GapInfo> {
    if to <= from {
        return Vec::new();
    }
    // Callers provide gaps sorted by offset. Walking that list directly avoids
    // allocating and sorting all existing ranges on each retention update.
    let mut cursor = from;
    let mut uncovered = Vec::new();
    for (gap_from, gap_to) in gaps {
        if gap_to <= cursor {
            continue;
        }
        if gap_from >= to {
            break;
        }
        let start = gap_from.max(from);
        let end = gap_to.min(to);
        if start > cursor {
            uncovered.push(GapInfo {
                from_offset: cursor,
                to_offset: start,
                reason,
            });
        }
        cursor = cursor.max(end);
    }
    if cursor < to {
        uncovered.push(GapInfo {
            from_offset: cursor,
            to_offset: to,
            reason,
        });
    }
    uncovered
}

fn omitted_marker(path: Option<&str>, bytes: u64, from: u64, to: u64) -> String {
    match path {
        Some(path) => format!(
            "\n[... {bytes} output bytes omitted (offsets {from}..{to}); full output: {path} ...]\n"
        ),
        None => format!(
            "\n[... {bytes} output bytes omitted (offsets {from}..{to}); omitted output was not retained ...]\n"
        ),
    }
}

fn gap_marker(from: u64, to: u64, reason: GapReason) -> String {
    let reason = match reason {
        GapReason::ReplayOverflow => "replay_overflow",
        GapReason::SinkOutage => "sink_outage",
        GapReason::TranscriptTrim => "transcript_trim",
    };
    format!(
        "\n[... output gap {from}..{to} ({} bytes unavailable; {reason}) ...]\n",
        to.saturating_sub(from)
    )
}

async fn recover_preview<F, Fut, E>(
    earliest_offset: u64,
    received_offset: u64,
    initial_delivered: Option<u64>,
    mut read: F,
) -> anyhow::Result<(u64, Vec<u8>, u64, Vec<u8>, bool)>
where
    F: FnMut(u64, u64) -> Fut,
    Fut: std::future::Future<Output = Result<(u64, Vec<u8>), E>>,
    E: Into<anyhow::Error>,
{
    let Some(delivered) = initial_delivered else {
        return Ok((
            received_offset,
            Vec::new(),
            received_offset,
            Vec::new(),
            false,
        ));
    };
    if delivered > received_offset {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "broker delivery cursor is past the transcript end",
        )
        .into());
    }

    let mut start = delivered.max(earliest_offset);
    let gap = delivered < earliest_offset;
    if start >= received_offset {
        return Ok((start, Vec::new(), start, Vec::new(), gap));
    }

    let head_limit = max_head_bytes() as u64;
    let tail_limit = max_tail_bytes() as u64;
    let (actual, mut head) = read(start, (received_offset - start).min(head_limit))
        .await
        .map_err(Into::into)?;
    let mut found_gap = gap || actual > start;
    start = actual;
    let mut cursor = actual + head.len() as u64;
    let mut tail = Vec::new();
    // Keep only contiguous head/tail ranges. Concatenating across a logical
    // hole would mislabel file bytes and make the cache claim gap bytes exist.
    let mut tail_start = received_offset.saturating_sub(tail_limit).max(cursor);
    cursor = tail_start;
    while cursor < received_offset && (tail.len() as u64) < tail_limit {
        let (actual, bytes) = read(
            cursor,
            (received_offset - cursor).min(tail_limit - tail.len() as u64),
        )
        .await
        .map_err(Into::into)?;
        anyhow::ensure!(actual >= cursor, "transcript read moved backwards");
        if actual > cursor {
            found_gap = true;
            tail.clear();
            tail_start = actual;
        }
        let next = actual + bytes.len() as u64;
        if next <= cursor {
            break;
        }
        if tail.is_empty()
            && actual == start + head.len() as u64
            && head.len() + bytes.len() <= max_head_bytes()
        {
            head.extend(bytes);
        } else {
            if tail.is_empty() {
                tail_start = actual;
            }
            tail.extend(bytes);
        }
        cursor = next;
    }
    Ok((start, head, tail_start, tail, found_gap))
}

fn max_head_bytes() -> usize {
    ((limits::MAX_PREVIEW_TOKENS / 2) * BYTES_PER_TOKEN) as usize
}

fn max_tail_bytes() -> usize {
    ((limits::MAX_PREVIEW_TOKENS / 2) * BYTES_PER_TOKEN) as usize
}

#[derive(Clone)]
pub(crate) struct ExecTranscripts {
    inner: Arc<Inner>,
}

struct Inner {
    store: Arc<OnceCell<Arc<TranscriptStore>>>,
    store_config: TranscriptConfig,
    broker_id: String,
    views: Mutex<HashMap<String, watch::Receiver<RuntimePublication>>>,
    work: StdMutex<tokio::task::JoinSet<()>>,
    shutdown: CancellationToken,
}

type RuntimePublication = Option<Result<Arc<ExecView>, DomainError>>;

impl Inner {
    fn spawn_work(&self, work: impl std::future::Future<Output = ()> + Send + 'static) -> bool {
        let mut tasks = self.work.lock().unwrap_or_else(|p| p.into_inner());
        if self.shutdown.is_cancelled() {
            return false;
        }
        while let Some(result) = tasks.try_join_next() {
            if let Err(error) = result {
                tracing::error!(error = %format_args!("{error:#}"), "exec observer task failed");
            }
        }
        let shutdown = self.shutdown.clone();
        // Keep the work out of the select wrapper's inline coroutine state.
        let work = Box::pin(work);
        tasks.spawn(async move {
            tokio::select! { biased; _ = shutdown.cancelled() => {}, _ = work => {} }
        });
        true
    }
}

impl Drop for Inner {
    fn drop(&mut self) {
        self.shutdown.cancel();
        for (_, entry) in self.views.get_mut().drain() {
            if let Some(Ok(view)) = entry.borrow().as_ref() {
                view.cancel();
            }
        }
        self.work
            .get_mut()
            .unwrap_or_else(|p| p.into_inner())
            .abort_all();
    }
}

pub(crate) struct ExecRuntimeStart {
    pub(crate) view: Arc<ExecView>,
    pub(crate) backend: Option<TargetBackend>,
    pub(crate) daemon_identity: (String, String),
    pub(crate) daemon_session_id: String,
    pub(crate) stream: Option<ExecStream>,
    pub(crate) startup_cancel: Option<CancellationToken>,
    pub(crate) sessions: SessionStore,
}

// The failed initialization work owns its cleanup context. This is not a
// second result record, and ExecView does not retain a permanent failure flag.
pub(crate) struct ExecInitializationFailure {
    error: DomainError,
    cleanup: Option<Box<FailedArchiveRecovery>>,
}

struct FailedArchiveRecovery {
    record: SessionRecord,
    sessions: SessionStore,
    backend: Option<TargetBackend>,
    failure: ArchiveFailure,
}

impl ExecInitializationFailure {
    pub(crate) fn retry(error: DomainError) -> Self {
        Self {
            error,
            cleanup: None,
        }
    }

    pub(crate) fn archive(
        error: anyhow::Error,
        record: SessionRecord,
        sessions: SessionStore,
        backend: Option<TargetBackend>,
    ) -> Self {
        match error.downcast::<ArchiveFailure>() {
            Ok(failure) => Self {
                error: failure.error.clone(),
                cleanup: Some(Box::new(FailedArchiveRecovery {
                    record,
                    sessions,
                    backend,
                    failure,
                })),
            },
            Err(error) => Self {
                error: crate::error_context::domain_error(&error).unwrap_or_else(|| {
                    DomainError::new(RpcErrorCode::DaemonUnavailable, format!("{error:#}"))
                }),
                cleanup: None,
            },
        }
    }
}

impl ExecTranscripts {
    pub(crate) async fn open(config: TranscriptConfig, broker_id: &str) -> std::io::Result<Self> {
        Ok(Self {
            inner: Arc::new(Inner {
                store: Arc::new(OnceCell::new()),
                store_config: config,
                broker_id: broker_id.to_owned(),
                views: Mutex::new(HashMap::new()),
                work: StdMutex::new(tokio::task::JoinSet::new()),
                shutdown: CancellationToken::new(),
            }),
        })
    }

    pub(crate) async fn local_store(&self) -> std::io::Result<Arc<TranscriptStore>> {
        let stopped = || {
            std::io::Error::new(
                std::io::ErrorKind::Interrupted,
                "exec observers are shutting down",
            )
        };
        if self.inner.shutdown.is_cancelled() {
            return Err(stopped());
        }
        if !self.inner.store_config.enabled {
            return Err(std::io::Error::other("exec output storage is disabled"));
        }
        if let Some(store) = self.inner.store.get() {
            return Ok(store.clone());
        }
        let store = self.inner.store.clone();
        let config = self.inner.store_config.clone();
        let broker_id = self.inner.broker_id.clone();
        let (send, receive) = tokio::sync::oneshot::channel();
        // Initialization belongs to the observer work group, including when
        // its first caller disappears. Concurrent waiters share the same open;
        // shutdown closes admission and joins it with the other observers.
        if !self.inner.spawn_work(async move {
            let result = store
                .get_or_try_init(|| async {
                    Ok::<_, std::io::Error>(Arc::new(
                        TranscriptStore::open_for_broker(config, &broker_id).await?,
                    ))
                })
                .await
                .cloned();
            let _ = send.send(result);
        }) {
            return Err(stopped());
        }
        receive.await.map_err(|_| stopped())?
    }

    pub(crate) fn output_enabled(&self) -> bool {
        self.inner.store_config.enabled
    }

    pub(crate) async fn maintain_local_if_initialized(&self) -> std::io::Result<()> {
        if let Some(store) = self.inner.store.get() {
            store.maintain_if_due().await?;
        }
        Ok(())
    }

    pub(crate) fn remote_sink(
        &self,
        backend: TargetBackend,
        session_id: String,
        gaps_from_offset: u64,
    ) -> Result<RemoteTranscriptSink, DomainError> {
        let (sink, manager) = RemoteTranscriptSink::start(backend, session_id, gaps_from_offset);
        if !self.inner.spawn_work(manager) {
            return Err(DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                "exec observers are shutting down",
            ));
        }
        Ok(sink)
    }

    /// End broker observers without abandoning retained daemon sessions. Their
    /// source owners continue to support reconnect and broker restart.
    pub(crate) async fn shutdown(&self) {
        self.inner.shutdown.cancel();
        self.inner.views.lock().await.clear();
        let mut work =
            std::mem::take(&mut *self.inner.work.lock().unwrap_or_else(|p| p.into_inner()));
        while let Some(result) = work.join_next().await {
            if let Err(error) = result {
                tracing::error!(error = %format_args!("{error:#}"), "joining exec observer during shutdown");
            }
        }
    }

    pub(crate) async fn open_view(
        &self,
        record: &SessionRecord,
        sessions: SessionStore,
        transcript: ViewTranscript,
    ) -> anyhow::Result<Arc<ExecView>> {
        self.open_view_with_mode(record, sessions, transcript, false)
            .await
    }

    pub(crate) async fn create_view(
        &self,
        record: &SessionRecord,
        sessions: SessionStore,
        transcript: ViewTranscript,
    ) -> anyhow::Result<Arc<ExecView>> {
        self.open_view_with_mode(record, sessions, transcript, true)
            .await
    }

    async fn open_view_with_mode(
        &self,
        record: &SessionRecord,
        sessions: SessionStore,
        transcript: ViewTranscript,
        create_new: bool,
    ) -> anyhow::Result<Arc<ExecView>> {
        let mut opened =
            match open_archive(record, &transcript, create_new, record.captured_through).await {
                Ok(opened) => opened,
                Err(error)
                    if !create_new && record.completion.is_some() && archive_missing(&error) =>
                {
                    ArchiveOpen::expired(record, None, record.captured_through)
                }
                Err(error) => {
                    return Err(archive_operation_error(
                        &transcript,
                        error,
                        None,
                        RpcErrorCode::FileReadFailed,
                    ));
                }
            };
        let delivered = record.delivery.through_offset();
        let read_earliest = std::sync::atomic::AtomicU64::new(opened.earliest);
        let read_earliest = &read_earliest;
        let (start, head, tail_start, tail, inferred_gap) =
            if matches!(&transcript, ViewTranscript::Memory) {
                let start = opened.received;
                (
                    start,
                    Vec::new(),
                    start,
                    Vec::new(),
                    delivered < start || opened.total > start,
                )
            } else {
                loop {
                    let recovered = recover_preview(
                        opened.earliest,
                        opened.received,
                        Some(delivered),
                        |offset, max_bytes| {
                            let transcript = transcript.clone();
                            let id = record.session_id.clone();
                            async move {
                                match transcript {
                                    ViewTranscript::Memory => {
                                        anyhow::bail!("memory-only exec output has no archive")
                                    }
                                    ViewTranscript::Local(store) => {
                                        let chunk = store
                                            .read_chunk(&id, offset, max_bytes as usize)
                                            .await?;
                                        read_earliest.fetch_max(
                                            chunk.earliest_offset,
                                            std::sync::atomic::Ordering::Relaxed,
                                        );
                                        anyhow::Ok((chunk.from_offset, chunk.bytes))
                                    }
                                    ViewTranscript::Remote(sink) => {
                                        let (result, bytes) = sink.read(offset, max_bytes).await?;
                                        read_earliest.fetch_max(
                                            result.earliest_offset,
                                            std::sync::atomic::Ordering::Relaxed,
                                        );
                                        Ok((result.from_offset, bytes))
                                    }
                                }
                            }
                        },
                    )
                    .await;
                    match recovered {
                        Ok(recovered) => break recovered,
                        Err(error) if archive_missing(&error) => {
                            // Retention can win between open and read. A known seal
                            // remains authoritative even before its broker commit.
                            if record.completion.is_some() || opened.seal.is_some() {
                                opened = ArchiveOpen::expired(record, opened.seal, opened.received);
                            } else {
                                opened = open_archive(record, &transcript, false, opened.received)
                                    .await
                                    .map_err(|error| {
                                        archive_operation_error(
                                            &transcript,
                                            error,
                                            None,
                                            RpcErrorCode::FileReadFailed,
                                        )
                                    })?;
                            }
                        }
                        Err(error) => {
                            let terminal =
                                opened
                                    .seal
                                    .as_ref()
                                    .and_then(|seal| match &seal.completion {
                                        BrokerCompletion::Captured(terminal) => {
                                            Some(terminal.clone())
                                        }
                                        BrokerCompletion::SourceLost(lost) => {
                                            lost.known_terminal.clone()
                                        }
                                    });
                            return Err(archive_operation_error(
                                &transcript,
                                error,
                                terminal,
                                RpcErrorCode::FileReadFailed,
                            ));
                        }
                    }
                }
            };
        opened.earliest = opened
            .earliest
            .max(read_earliest.load(std::sync::atomic::Ordering::Relaxed));
        let explicit_gap_support = opened.gaps.is_some();
        let mut preview_gaps: Vec<GapInfo> = opened
            .gaps
            .unwrap_or_default()
            .into_iter()
            .filter(|gap| gap.to_offset > delivered)
            .collect();
        if delivered < opened.earliest {
            fill_gap_range(
                &mut preview_gaps,
                delivered,
                opened.earliest,
                GapReason::TranscriptTrim,
            );
        }
        preview_gaps.sort_by_key(|gap| gap.from_offset);
        let gap = !preview_gaps.is_empty() || (!explicit_gap_support && inferred_gap);
        // The archive can be ahead of the asynchronously persisted broker record.
        // Align the memory authority before publishing a cache containing those bytes.
        sessions.capture(&record.session_id, opened.received);
        if let Some(seal) = &opened.seal {
            // A durable archive seal can precede the broker metadata commit.
            // Finish that commit before callers can observe the restored view.
            sessions
                .complete(
                    &record.session_id,
                    seal.captured_through,
                    seal.completion.clone(),
                )
                .await?;
        }
        let view = Arc::new(ExecView {
            public_session_id: record.session_id.clone(),
            target: record.target.clone(),
            sessions,
            transcript,
            transcript_path: opened.path,
            started_at: Instant::now(),
            cache: StdMutex::new(PreviewCache {
                delta: DeltaBuffer::recovered(start, opened.received, head, tail_start, tail),
                total: opened.total,
                earliest: opened.earliest,
                gap_generation: u64::from(gap),
                reported_gap: 0,
                gaps: preview_gaps
                    .into_iter()
                    .map(|info| PendingGap {
                        generation: u64::from(gap),
                        info,
                    })
                    .collect(),
            }),
            capture_lock: Mutex::new(()),
            fetch_gate: Arc::new(Mutex::new(())),
            cancel: self.inner.shutdown.child_token(),
        });
        Ok(view)
    }

    pub(crate) async fn wait_closed(&self, public_session_id: &str, timeout: Duration) -> bool {
        let Some(mut ready) = self
            .inner
            .views
            .lock()
            .await
            .get(public_session_id)
            .cloned()
        else {
            return true;
        };
        tokio::time::timeout(timeout, async { while ready.changed().await.is_ok() {} })
            .await
            .is_ok()
    }

    /// Insert ownership before polling initialization. A dropped waiter cannot
    /// strand a published Running view or launch a second restore operation.
    pub(crate) async fn get_or_start<F>(
        &self,
        public_session_id: &str,
        initialize: F,
    ) -> Result<Arc<ExecView>, DomainError>
    where
        F: std::future::Future<Output = Result<ExecRuntimeStart, ExecInitializationFailure>>
            + Send
            + 'static,
    {
        let mut entries = self.inner.views.lock().await;
        if self.inner.shutdown.is_cancelled() {
            return Err(DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                "exec observers are shutting down",
            ));
        }
        let ready = if let Some(entry) = entries.get(public_session_id) {
            entry.clone()
        } else {
            let (publish, ready) = watch::channel(None);
            let identity = ready.clone();
            let inner = Arc::downgrade(&self.inner);
            let session_id = public_session_id.to_string();
            let initialize = Box::pin(initialize);
            if !self.inner.spawn_work(async move {
                let initialized = std::panic::AssertUnwindSafe(initialize)
                    .catch_unwind()
                    .await;
                if let Ok(Ok(mut runtime)) = initialized {
                    if runtime.backend.is_none() {
                        Box::pin(finish_removed_endpoint(
                            &runtime.view,
                            &runtime.daemon_identity.0,
                            &runtime.sessions,
                        ))
                        .await;
                    }
                    publish.send_replace(Some(Ok(runtime.view.clone())));
                    let mut cleanup_delay = RELAY_MIN_BACKOFF;
                    loop {
                        let recovery = ExecRuntimeStart {
                            view: runtime.view.clone(),
                            backend: runtime.backend.clone(),
                            daemon_identity: runtime.daemon_identity.clone(),
                            daemon_session_id: runtime.daemon_session_id.clone(),
                            stream: None,
                            startup_cancel: runtime.startup_cancel.clone(),
                            sessions: runtime.sessions.clone(),
                        };
                        let result = std::panic::AssertUnwindSafe(run_runtime(runtime))
                            .catch_unwind()
                            .await;
                        let Err(payload) = result else {
                            break;
                        };
                        tracing::error!(
                            session_id,
                            cause = remote_exec_util::panic_message(payload.as_ref()),
                            "exec runtime panicked; restoring its owned session"
                        );
                        wait_cleanup_retry(&mut cleanup_delay).await;
                        runtime = recovery;
                    }
                } else if let Ok(Err(failed)) = initialized {
                    publish.send_replace(Some(Err(failed.error)));
                    if let Some(cleanup) = failed.cleanup {
                        Box::pin(finish_failed_archive_recovery(*cleanup)).await;
                    }
                } else if let Err(payload) = initialized {
                    tracing::error!(
                        session_id,
                        cause = remote_exec_util::panic_message(payload.as_ref()),
                        "exec runtime initialization panicked; removing failed entry"
                    );
                }
                if let Some(inner) = inner.upgrade() {
                    let mut entries = inner.views.lock().await;
                    if entries
                        .get(&session_id)
                        .is_some_and(|entry| entry.same_channel(&identity))
                    {
                        entries.remove(&session_id);
                    }
                }
            }) {
                return Err(DomainError::new(
                    RpcErrorCode::DaemonUnavailable,
                    "exec observers are shutting down",
                ));
            }
            entries.insert(public_session_id.to_string(), ready.clone());
            ready
        };
        drop(entries);
        wait_for_runtime(ready).await
    }
}

async fn wait_for_runtime(
    mut ready: watch::Receiver<RuntimePublication>,
) -> Result<Arc<ExecView>, DomainError> {
    loop {
        if let Some(view) = ready.borrow().clone() {
            return view;
        }
        if ready.changed().await.is_err() {
            return Err(DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                "exec runtime initialization ended before publication",
            ));
        }
    }
}

async fn preserve_archive_failure(sessions: &SessionStore, id: &str, failure: &ArchiveFailure) {
    tracing::error!(session_id=id,error=%failure.error,"exec archive failed; retaining captured prefix and abandoning source capture");
    sessions
        .complete_cleanup(
            id,
            BrokerCompletion::SourceLost(ExecSourceLost {
                reason: ExecLossReason::ArchiveUnavailable,
                error: Some(remote_exec_mux::domain_to_wire(&failure.error)),
                known_terminal: failure.known_terminal.clone(),
            }),
        )
        .await;
}

async fn commit_owned_completion(view: &ExecView, completion: BrokerCompletion) {
    let id = &view.public_session_id;
    match view.seal_completion(&completion).await {
        Ok(Some(_)) => view.sessions.complete_cleanup(id, completion).await,
        Ok(None) => {}
        Err(error) => {
            if let Some(failure) = error.downcast_ref::<ArchiveFailure>() {
                preserve_archive_failure(&view.sessions, id, failure).await;
            } else {
                tracing::warn!(session_id = id, %error, "preserving exec cleanup result in memory");
                view.sessions.complete_cleanup(id, completion).await;
            }
        }
    }
}

async fn finish_failed_archive_recovery(failed: FailedArchiveRecovery) {
    let FailedArchiveRecovery {
        record,
        sessions,
        backend,
        failure,
    } = failed;
    let deadline = sessions
        .cleanup_deadline(&record.session_id)
        .unwrap_or_else(cleanup_deadline);
    preserve_archive_failure(&sessions, &record.session_id, &failure).await;
    let mode = sessions
        .release_mode(&record.session_id)
        .unwrap_or_else(|| record.release_mode());
    if let Some(backend) = backend {
        release_source(
            &backend,
            &(record.daemon_id, record.daemon_instance_id),
            &record.daemon_session_id,
            mode,
            deadline,
            &CancellationToken::new(),
        )
        .await;
    } else {
        tracing::warn!(session_id=%record.session_id,"failed exec archive has no configured source endpoint; relinquishing broker recovery without a release receipt; daemon owner TTL remains responsible for source cleanup");
    }
    if sessions.removal_status(&record.session_id) == Some(true) {
        sessions.remove_after_cleanup(&record.session_id).await;
    }
}

async fn finish_removed_endpoint(view: &ExecView, daemon_id: &str, sessions: &SessionStore) {
    tracing::warn!(
        session_id = %view.public_session_id,
        daemon_id = %daemon_id,
        "exec endpoint removed; abandoning broker recovery without a source release receipt; daemon owner TTL remains responsible for source cleanup"
    );
    if sessions.is_running(&view.public_session_id) {
        let completion = BrokerCompletion::SourceLost(ExecSourceLost {
            reason: ExecLossReason::EndpointRemoved,
            error: Some(remote_exec_mux::domain_to_wire(&DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                "exec endpoint was removed from broker configuration; broker recovery was abandoned without confirming source release; daemon owner TTL remains responsible for source cleanup",
            ))),
            known_terminal: None,
        });
        commit_owned_completion(view, completion).await;
    }
}

async fn run_runtime(runtime: ExecRuntimeStart) {
    let view = runtime.view.clone();
    let sessions = runtime.sessions.clone();
    // Source capture and release can finish well before the caller takes the
    // result. Keep their future out of the resident delivery waiter.
    if !Box::pin(capture_and_release(runtime)).await {
        return;
    }
    // Preserve the archived result until delivery, independently of the release outcome.
    let mut changes = sessions.subscribe();
    loop {
        let Some(should_remove) = sessions.removal_status(&view.public_session_id) else {
            return;
        };
        if should_remove {
            sessions.remove_after_cleanup(&view.public_session_id).await;
            return;
        }
        tokio::select! {_=view.cancel.cancelled()=>return,result=changes.changed()=>if result.is_err(){return;}}
    }
}

async fn capture_and_release(runtime: ExecRuntimeStart) -> bool {
    let ExecRuntimeStart {
        view,
        backend,
        daemon_identity,
        daemon_session_id,
        mut stream,
        startup_cancel,
        sessions,
    } = runtime;
    if backend.is_none() && sessions.is_running(&view.public_session_id) {
        Box::pin(finish_removed_endpoint(
            &view,
            &daemon_identity.0,
            &sessions,
        ))
        .await;
    }
    if let Some(backend) = &backend {
        let abandon_capture = CancellationToken::new();
        let capture = relay_loop(
            backend.clone(),
            view.clone(),
            daemon_identity.clone(),
            daemon_session_id.clone(),
            stream.take(),
            abandon_capture.clone(),
        );
        tokio::pin!(capture);
        let stop = async {
            let mut changes = sessions.subscribe();
            let cause = loop {
                if let Some(cause) = sessions.intent(&view.public_session_id) {
                    break cause;
                }
                if changes.changed().await.is_err() {
                    return;
                }
            };
            let deadline = sessions.cleanup_deadline(&view.public_session_id);
            if cause == ExecCloseCause::Abandoned {
                return;
            }
            let request = ExecStop {
                daemon_session_id: daemon_session_id.clone(),
                cause,
            };
            let result = cleanup_rpc(
                backend,
                &daemon_identity,
                deadline.unwrap_or_else(cleanup_deadline),
                &view.cancel,
                |link, timeout| {
                    let request = &request;
                    async move { link.exec_stop(request, timeout).await }
                },
            )
            .await;
            if let Err(error) = &result {
                tracing::warn!(daemon_session_id, %error, "exec stop unconfirmed");
            }
            if let Some(deadline) = deadline {
                if result.is_ok() {
                    tokio::time::sleep_until(deadline).await;
                }
            } else {
                // An operator stop leaves the active capture available.
                std::future::pending::<()>().await;
            }
        };
        let abandoned = async {
            if let Some(cancel) = &startup_cancel {
                cancel.cancelled().await;
                sessions.abandon_start(&view.public_session_id).await;
            } else {
                std::future::pending::<()>().await;
            }
        };
        if sessions.is_running(&view.public_session_id) {
            let abandon = tokio::select! {
                _ = &mut capture => false,
                _ = stop => true,
                _ = abandoned => true,
                _ = view.cancel.cancelled() => return false,
            };
            if abandon {
                // Give already accepted archive writes the remaining cleanup budget.
                abandon_capture.cancel();
                let deadline = sessions
                    .cleanup_deadline(&view.public_session_id)
                    .unwrap_or_else(cleanup_deadline);
                let _ = tokio::time::timeout_at(deadline, &mut capture).await;
            }
        }
        if startup_cancel
            .as_ref()
            .is_some_and(CancellationToken::is_cancelled)
        {
            sessions.abandon_start(&view.public_session_id).await;
        }
        let deadline = sessions
            .cleanup_deadline(&view.public_session_id)
            .unwrap_or_else(cleanup_deadline);
        let Some(mode) = sessions.release_mode(&view.public_session_id) else {
            return false;
        };
        release_source(
            backend,
            &daemon_identity,
            &daemon_session_id,
            mode,
            deadline,
            &view.cancel,
        )
        .await;
        return !view.cancel.is_cancelled();
    }
    true
}

pub(crate) fn bound_exec_link(
    backend: &TargetBackend,
    identity: &(String, String),
) -> Result<Arc<crate::daemon_link::DaemonLink>, DaemonClientError> {
    let link = backend.daemon_link().ok_or_else(|| {
        DaemonClientError::Transport(anyhow::anyhow!("execution endpoint is reconnecting"))
    })?;
    let info = link.cached_info();
    if info.daemon_id != identity.0 {
        return Err(DaemonClientError::Transport(anyhow::anyhow!(
            "execution endpoint selects another daemon principal"
        )));
    }
    if info.daemon_instance_id != identity.1 {
        return Err(DaemonClientError::Rpc {
            error: DomainError::new(
                RpcErrorCode::UnknownSession,
                "execution daemon instance changed",
            ),
        });
    }
    Ok(link)
}
pub(crate) fn exec_request_timeout(backend: &TargetBackend) -> Duration {
    backend.remote_client().map_or_else(
        || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
        crate::daemon_client::DaemonClient::request_timeout,
    )
}
async fn bound_exec_attach(
    backend: &TargetBackend,
    identity: &(String, String),
    resume: &ExecResume,
) -> Result<ExecStream, DaemonClientError> {
    let link = bound_exec_link(backend, identity)?;
    tokio::time::timeout(exec_request_timeout(backend), link.attach_exec(resume))
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("exec open initialization timed out"))
        })?
}
async fn release_source(
    backend: &TargetBackend,
    identity: &(String, String),
    id: &str,
    mode: ExecReleaseMode,
    deadline: tokio::time::Instant,
    cancel: &CancellationToken,
) {
    let request = ExecRelease {
        daemon_session_id: id.to_owned(),
        mode,
    };
    let result = cleanup_rpc(backend, identity, deadline, cancel, |link, timeout| {
        let request = &request;
        async move { link.exec_release(request, timeout).await }
    })
    .await;
    if let Err(error) = result {
        tracing::warn!(daemon_session_id = id, %error, "exec source release unconfirmed");
    }
}

async fn cleanup_rpc<T, F>(
    backend: &TargetBackend,
    identity: &(String, String),
    deadline: tokio::time::Instant,
    cancel: &CancellationToken,
    rpc: impl Fn(Arc<crate::daemon_link::DaemonLink>, Duration) -> F,
) -> anyhow::Result<()>
where
    F: std::future::Future<Output = Result<T, DaemonClientError>>,
{
    let retry = async {
        let mut backoff = RELAY_MIN_BACKOFF;
        let mut connections = backend
            .remote_client()
            .map(|client| client.subscribe_connection());
        loop {
            let remaining = deadline.saturating_duration_since(tokio::time::Instant::now());
            anyhow::ensure!(!remaining.is_zero(), "exec cleanup deadline elapsed");
            let previous = connections
                .as_mut()
                .and_then(|changes| changes.borrow_and_update().link.clone());
            let result = match bound_exec_link(backend, identity) {
                Ok(link) => rpc(link, remaining.min(exec_request_timeout(backend))).await,
                // bound_exec_link only creates this error for a verified new
                // instance of the same principal. RPC errors go through result below.
                Err(error) if error.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
                    return Ok(());
                }
                Err(error) => Err(error),
            };
            match result {
                Ok(_) => return Ok(()),
                Err(DaemonClientError::Rpc { error }) if !error.retryable => {
                    return Err(error.into());
                }
                Err(error) => {
                    tracing::debug!(%error, "exec cleanup RPC will retry within its deadline")
                }
            }
            tokio::select! {
                _ = exec_connection_changed(&mut connections, &previous) => {},
                _ = tokio::time::sleep(backoff) => {},
            }
            backoff = (backoff * 2).min(RELAY_MAX_BACKOFF);
        }
    };
    tokio::select! {
        biased;
        _ = cancel.cancelled() => anyhow::bail!("exec cleanup owner ended"),
        result = tokio::time::timeout_at(deadline, retry) => result.context("exec cleanup deadline elapsed")?,
    }
}

async fn exec_connection_changed(
    changes: &mut Option<tokio::sync::watch::Receiver<crate::daemon_client::ConnectionSnapshot>>,
    previous: &Option<Arc<crate::daemon_link::DaemonLink>>,
) {
    let Some(changes) = changes else {
        return std::future::pending().await;
    };
    loop {
        let current = changes.borrow_and_update().link.clone();
        let same = match (&current, previous) {
            (Some(current), Some(previous)) => Arc::ptr_eq(current, previous),
            (None, None) => true,
            _ => false,
        };
        if !same {
            return;
        }
        if changes.changed().await.is_err() {
            return std::future::pending().await;
        }
    }
}

async fn relay_loop(
    backend: TargetBackend,
    view: Arc<ExecView>,
    identity: (String, String),
    id: String,
    mut stream: Option<ExecStream>,
    abandon: CancellationToken,
) {
    let mut backoff = RELAY_MIN_BACKOFF;
    let mut connections = backend
        .remote_client()
        .map(|client| client.subscribe_connection());
    loop {
        // Subscribe before trying the link, so readiness during the attempt
        // cannot be missed. Health changes on the same link retain backoff.
        let previous = connections
            .as_mut()
            .and_then(|changes| changes.borrow_and_update().link.clone());
        if view.sessions.has_completion(&view.public_session_id) {
            return;
        }
        if let Some(attached) = stream.take() {
            match relay_stream(&view, attached, &abandon).await {
                Ok(false) => return,
                Ok(true) => {
                    finish_abandoned_capture(&view).await;
                    return;
                }
                Err(error) => {
                    if let Some(failed) = error.downcast_ref::<ArchiveFailure>() {
                        preserve_archive_failure(&view.sessions, &view.public_session_id, failed)
                            .await;
                        return;
                    }
                    tracing::debug!(error = %format_args!("{error:#}"),"exec output stream interrupted; resuming");
                }
            }
        }
        if abandon.is_cancelled() {
            finish_abandoned_capture(&view).await;
            return;
        }
        let resume = ExecResume {
            daemon_session_id: id.clone(),
            from_offset: view.received(),
        };
        let attaching = bound_exec_attach(&backend, &identity, &resume);
        let opened = tokio::select! {
            _ = abandon.cancelled() => { finish_abandoned_capture(&view).await; return; },
            opened = attaching => opened,
        };
        match opened {
            Ok(next) => {
                stream = Some(next);
                backoff = RELAY_MIN_BACKOFF;
            }
            Err(error) if error.is_rpc_error_code(RpcErrorCode::UnknownSession) => {
                let reason = if backend
                    .daemon_link()
                    .map(|link| link.cached_info())
                    .is_some_and(|info| {
                        info.daemon_id == identity.0 && info.daemon_instance_id != identity.1
                    }) {
                    ExecLossReason::DaemonRestarted
                } else {
                    ExecLossReason::SourceGone
                };
                if let Err(error) = view.mark_lost(reason).await {
                    if let Some(failed) = error.downcast_ref::<ArchiveFailure>() {
                        preserve_archive_failure(&view.sessions, &view.public_session_id, failed)
                            .await;
                        return;
                    }
                    tracing::warn!(error = %format_args!("{error:#}"),"preserving lost exec outcome");
                } else {
                    return;
                }
            }
            Err(error) => {
                tracing::debug!(error = %format_args!("{error:#}"),"exec open remains recoverable");
                tokio::select! {
                    _ = view.cancel.cancelled() => return,
                    _ = abandon.cancelled() => {},
                    _ = exec_connection_changed(&mut connections, &previous) => {},
                    _ = tokio::time::sleep(backoff) => {},
                }
                backoff = (backoff * 2).min(RELAY_MAX_BACKOFF);
            }
        }
    }
}
async fn finish_abandoned_capture(view: &ExecView) {
    let completion = BrokerCompletion::SourceLost(ExecSourceLost {
        reason: ExecLossReason::SourceGone,
        error: Some(remote_exec_mux::domain_to_wire(&DomainError::new(
            RpcErrorCode::UnknownSession,
            "exec creation was abandoned before its first result",
        ))),
        known_terminal: None,
    });
    commit_owned_completion(view, completion).await;
}

async fn relay_stream(
    view: &ExecView,
    mut stream: ExecStream,
    abandon: &CancellationToken,
) -> anyhow::Result<bool> {
    struct PendingSave {
        from: u64,
        text: bytes::Bytes,
        receipt: crate::transcript_sink::PendingTranscriptAppend,
    }
    let mut pending = std::collections::VecDeque::<PendingSave>::new();
    let mut submitted = view.received();
    let mut barrier = None;
    let mut draining = false;
    loop {
        if draining && pending.is_empty() {
            return Ok(true);
        }
        let event = if barrier.is_some() && pending.is_empty() {
            barrier.take()
        } else {
            tokio::select! {
                biased;
                saved = async { pending.front_mut().unwrap().receipt.wait().await }, if !pending.is_empty() => {
                    let location = saved.map_err(|error| archive_operation_error(
                        &view.transcript, error, None, RpcErrorCode::FileWriteFailed,
                    ))?;
                    let saved = pending.pop_front().unwrap();
                    {
                        let _capture = view.capture_lock.lock().await;
                        view.publish_append(saved.from, &saved.text);
                        view.observe_retention(location.earliest_offset);
                    }
                    stream.saved(view.received());
                    continue;
                }
                _ = abandon.cancelled(), if !draining => { draining = true; continue; },
                event = stream.recv(), if !draining && barrier.is_none()
                    && pending.len() < crate::transcript_sink::SINK_QUEUE => event,
            }
        };
        let Some(event) = event else {
            anyhow::bail!("exec output stream ended before a captured terminal");
        };
        // Gap, terminal and read failure are ordered after the actual payload
        // receipts. They cannot seal or advance the source past pending writes.
        if !pending.is_empty() && !matches!(event, ExecEvent::Output { .. } | ExecEvent::Replay(_))
        {
            barrier = Some(event);
            continue;
        }
        match event {
            ExecEvent::Replay(info) => view.observe_replay(&info).await,
            ExecEvent::Output { from_offset, text } => {
                if let ViewTranscript::Remote(sink) = &view.transcript {
                    anyhow::ensure!(
                        from_offset <= submitted,
                        "exec output is missing an explicit gap"
                    );
                    let skip = (submitted - from_offset).min(text.len() as u64) as usize;
                    if skip == text.len() {
                        continue;
                    }
                    let text = if skip == 0 { text } else { text.slice(skip..) };
                    let receipt =
                        sink.queue_append(submitted, text.clone())
                            .await
                            .map_err(|error| {
                                archive_operation_error(
                                    &view.transcript,
                                    error,
                                    None,
                                    RpcErrorCode::FileWriteFailed,
                                )
                            })?;
                    let from = submitted;
                    submitted += text.len() as u64;
                    pending.push_back(PendingSave {
                        from,
                        text,
                        receipt,
                    });
                } else {
                    view.append_bytes(from_offset, &text).await?;
                    submitted = view.received();
                    stream.saved(submitted);
                }
            }
            ExecEvent::Gap(gap) => {
                view.record_gap(gap).await?;
                submitted = view.received();
                stream.saved(submitted);
            }
            ExecEvent::Terminal(terminal) => {
                let terminal = SourceTerminal::from(terminal);
                if matches!(terminal.outcome, SourceOutcome::Exited(_)) {
                    anyhow::ensure!(
                        terminal.final_offset == view.received(),
                        "source terminal does not match saved logical cursor"
                    );
                }
                view.cache.lock().unwrap_or_else(|p| p.into_inner()).total =
                    terminal.final_offset.max(view.received());
                view.commit_completion(BrokerCompletion::Captured(terminal))
                    .await?;
                return Ok(false);
            }
            ExecEvent::ReadFailure(failure) => {
                view.commit_completion(BrokerCompletion::SourceLost(ExecSourceLost {
                    reason: ExecLossReason::ReplayUnavailable,
                    error: Some(failure.error),
                    known_terminal: failure.known_terminal,
                }))
                .await?;
                return Ok(false);
            }
            ExecEvent::Interrupted(error) => return Err((*error).into_anyhow()),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::session_store::{SessionDelivery, TranscriptEndpoint};

    #[tokio::test]
    async fn lazy_store_has_one_owner_after_waiter_cancellation_and_stops_with_observers() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("transcripts");
        let transcripts = ExecTranscripts::open(
            TranscriptConfig {
                dir: path.clone(),
                ..Default::default()
            },
            "broker-test",
        )
        .await
        .unwrap();
        transcripts.maintain_local_if_initialized().await.unwrap();
        assert!(!path.exists());
        {
            let first = transcripts.local_store();
            tokio::pin!(first);
            assert!(first.as_mut().now_or_never().is_none());
        }
        let (one, two) = tokio::join!(transcripts.local_store(), transcripts.local_store());
        let (one, two) = (one.unwrap(), two.unwrap());
        assert!(
            Arc::ptr_eq(&one, &two),
            "cancelled initialization must not open a second store"
        );
        one.create_session("sess_lazy_owner").await.unwrap();
        one.append("sess_lazy_owner", 0, b"kept").await.unwrap();
        assert_eq!(two.read("sess_lazy_owner", 0, 4).await.unwrap(), b"kept");
        transcripts.shutdown().await;
        assert!(transcripts.local_store().await.is_err());
    }

    async fn context() -> (
        tempfile::TempDir,
        ExecTranscripts,
        Arc<ExecView>,
        SessionStore,
    ) {
        context_with_ttl(Duration::from_secs(24 * 60 * 60)).await
    }

    async fn context_with_ttl(
        ttl: Duration,
    ) -> (
        tempfile::TempDir,
        ExecTranscripts,
        Arc<ExecView>,
        SessionStore,
    ) {
        let root = tempfile::tempdir().unwrap();
        let sessions = SessionStore::load(root.path().join("sessions.tlv"), "broker-test", 64)
            .await
            .unwrap();
        let record = sessions
            .insert_new(
                "builder-a".into(),
                "daemon-a".into(),
                "private".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let transcripts = ExecTranscripts::open(
            TranscriptConfig {
                dir: root.path().join("transcripts"),
                ttl,
                ..TranscriptConfig::default()
            },
            "broker-test",
        )
        .await
        .unwrap();
        let view = transcripts
            .create_view(
                &record,
                sessions.clone(),
                ViewTranscript::Local(transcripts.local_store().await.unwrap()),
            )
            .await
            .unwrap();
        (root, transcripts, view, sessions)
    }

    #[tokio::test]
    async fn removed_mapping_ends_output_wait() {
        let (_root, _transcripts, view, sessions) = context().await;
        tokio::time::timeout(Duration::from_secs(5), async {
            tokio::join!(view.wait_until_finished(Duration::from_secs(30)), async {
                sessions.remove(&view.public_session_id).await.unwrap();
            });
        })
        .await
        .expect("mapping removal must end the 30s wait");
        let Err(error) = view.prepare_fetch(None).await else {
            panic!("removed mapping must fail the output fetch");
        };
        let error = error.downcast_ref::<DomainError>().unwrap();
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::UnknownSession.wire_value()
        );
    }

    #[tokio::test]
    async fn local_archive_failure_keeps_native_io_and_operation_phase() {
        let (_root, transcripts, _view, _sessions) = context().await;
        let store = transcripts.local_store().await.unwrap();
        let error = archive_operation_error(
            &ViewTranscript::Local(store),
            anyhow::Error::new(std::io::Error::from_raw_os_error(13))
                .context("writing archive payload"),
            None,
            RpcErrorCode::FileWriteFailed,
        );
        let archive = error.downcast_ref::<ArchiveFailure>().unwrap();
        assert_eq!(archive.error.code.as_str(), "file_write_failed");
        assert_eq!(archive.error.message, "");
        assert_eq!(archive.error.operation.as_deref(), Some("exec_archive"));
        assert_eq!(
            archive
                .error
                .details
                .get("phase")
                .and_then(|value| value.as_str()),
            Some("write")
        );
        assert_eq!(
            archive
                .error
                .system
                .as_ref()
                .and_then(|system| system.os_code),
            Some(13)
        );
    }

    fn event_stream(values: Vec<ExecEvent>) -> ExecStream {
        let (send, receive) = tokio::sync::mpsc::channel(1);
        let (progress, _updates) = watch::channel(0);
        let task = tokio::spawn(async move {
            for value in values {
                if send.send(value).await.is_err() {
                    break;
                }
            }
        });
        ExecStream::new(receive, progress, task)
    }

    #[tokio::test]
    async fn attachment_failure_preserves_saved_cursor_and_later_terminal_can_complete() {
        let (_root, transcripts, view, sessions) = context().await;
        let interrupted = event_stream(vec![
            ExecEvent::Replay(ReplayInfo {
                earliest_offset: 0,
                total_bytes: 6,
            }),
            ExecEvent::Output {
                from_offset: 0,
                text: bytes::Bytes::from_static(b"abc"),
            },
            ExecEvent::interrupted(DaemonClientError::Decode(
                anyhow::anyhow!("missing required field 2").context("decoding exec output event"),
            )),
        ]);
        let cause = relay_stream(&view, interrupted, &CancellationToken::new())
            .await
            .unwrap_err();
        let cause = format!("{cause:#}");
        assert!(cause.contains("decoding exec output event"));
        assert!(cause.contains("missing required field 2"));
        assert_eq!(view.received(), 3);
        assert_eq!(view.status(), ExecViewStatus::Running);
        assert!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion
                .is_none()
        );
        let terminal = SourceTerminal {
            final_offset: 6,
            outcome: SourceOutcome::Exited(ProcessExit::Code(17)),
            wall_time_ms: 12,
        };
        let resumed = event_stream(vec![
            ExecEvent::Replay(ReplayInfo {
                earliest_offset: 0,
                total_bytes: 6,
            }),
            ExecEvent::Output {
                from_offset: 3,
                text: bytes::Bytes::from_static(b"def"),
            },
            ExecEvent::Terminal(terminal.clone().into()),
        ]);
        assert!(
            !relay_stream(&view, resumed, &CancellationToken::new())
                .await
                .unwrap()
        );
        assert_eq!(view.received(), 6);
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion,
            Some(BrokerCompletion::Captured(terminal))
        );
        let ViewTranscript::Local(store) = &view.transcript else {
            unreachable!()
        };
        assert_eq!(
            store.read(&view.public_session_id, 0, 6).await.unwrap(),
            b"abcdef"
        );
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn invalid_source_endings_preserve_output_and_read_failure_retains_the_known_terminal() {
        let (_root, transcripts, view, sessions) = context().await;
        let abandon = CancellationToken::new();
        let terminal = SourceTerminal {
            final_offset: 6,
            outcome: SourceOutcome::Exited(ProcessExit::Code(17)),
            wall_time_ms: 12,
        };
        let eof = event_stream(vec![ExecEvent::Output {
            from_offset: 0,
            text: bytes::Bytes::from_static(b"abc"),
        }]);
        for (stream, error) in [
            (eof, "ended before a captured terminal"),
            (
                event_stream(vec![ExecEvent::Output {
                    from_offset: 4,
                    text: bytes::Bytes::from_static(b"ef"),
                }]),
                "missing an explicit gap",
            ),
            (
                event_stream(vec![ExecEvent::Terminal(terminal.clone().into())]),
                "does not match saved logical cursor",
            ),
        ] {
            let failure = relay_stream(&view, stream, &abandon).await.unwrap_err();
            assert!(failure.to_string().contains(error), "{failure:#}");
            assert_eq!(view.received(), 3);
            assert_eq!(view.status(), ExecViewStatus::Running);
            assert!(
                sessions
                    .snapshot(&view.public_session_id)
                    .unwrap()
                    .completion
                    .is_none()
            );
        }

        let error = remote_exec_mux::domain_to_wire(&DomainError::new(
            RpcErrorCode::FileReadFailed,
            "source replay could not be read",
        ));
        let failure = remote_exec_proto::wire_contract::ExecReadFailure {
            error: error.clone(),
            known_terminal: Some(terminal.clone()),
        };
        assert!(
            !relay_stream(
                &view,
                event_stream(vec![ExecEvent::ReadFailure(Box::new(failure))]),
                &abandon
            )
            .await
            .unwrap()
        );
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion,
            Some(BrokerCompletion::SourceLost(ExecSourceLost {
                reason: ExecLossReason::ReplayUnavailable,
                error: Some(error),
                known_terminal: Some(terminal),
            })),
        );
        let ViewTranscript::Local(store) = &view.transcript else {
            unreachable!()
        };
        assert_eq!(
            store.read(&view.public_session_id, 0, 6).await.unwrap(),
            b"abc"
        );
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn disabled_output_uses_only_the_bounded_memory_preview_and_restores_a_gap() {
        let root = tempfile::tempdir().unwrap();
        let output_dir = root.path().join("must-not-exist");
        let sessions = SessionStore::load(root.path().join("sessions.tlv"), "broker-test", 64)
            .await
            .unwrap();
        let record = sessions
            .insert_new(
                "builder-a".into(),
                "daemon-a".into(),
                "private".into(),
                "instance".into(),
                TranscriptEndpoint::EmbeddedLocal,
            )
            .await
            .unwrap();
        let transcripts = ExecTranscripts::open(
            TranscriptConfig {
                enabled: false,
                dir: output_dir.clone(),
                ..Default::default()
            },
            "broker-test",
        )
        .await
        .unwrap();
        let view = transcripts
            .create_view(&record, sessions.clone(), ViewTranscript::Memory)
            .await
            .unwrap();
        view.append(0, "head").await.unwrap();
        let middle = "x".repeat(1024 * 1024);
        view.append(4, &middle).await.unwrap();
        view.append(4 + middle.len() as u64, "tail").await.unwrap();
        let total = 8 + middle.len() as u64;
        view.commit_completion(BrokerCompletion::Captured(terminal(total)))
            .await
            .unwrap();

        let fetched = offer(&view).await;
        assert!(fetched.fetch().text.starts_with("head"));
        assert!(fetched.fetch().text.ends_with("tail"));
        assert!(
            fetched
                .fetch()
                .text
                .contains("omitted output was not retained")
        );
        assert!(fetched.fetch().output_path.is_none());
        assert!(fetched.fetch().truncated);
        assert!(!output_dir.exists());
        assert!(transcripts.local_store().await.is_err());

        let restored_record = sessions.snapshot(&record.session_id).unwrap();
        let restored = transcripts
            .open_view(&restored_record, sessions, ViewTranscript::Memory)
            .await
            .unwrap();
        let fetched = offer(&restored).await;
        assert!(fetched.fetch().text.is_empty());
        assert!(fetched.fetch().gap);
        assert!(fetched.fetch().output_path.is_none());
        transcripts.shutdown().await;
    }

    fn terminal(offset: u64) -> SourceTerminal {
        SourceTerminal {
            final_offset: offset,
            outcome: SourceOutcome::Exited(ProcessExit::Code(7)),
            wall_time_ms: 1200,
        }
    }
    async fn offer(view: &Arc<ExecView>) -> ExecFetchHandoff {
        view.prepare_fetch(Some(100)).await.unwrap()
    }

    #[tokio::test]
    async fn retention_between_archive_open_and_read_preserves_the_remote_seal() {
        use remote_exec_proto::generated::contract::MessageKind;
        use remote_exec_proto::generated::messages::message as msg;

        let (_root, transcripts, initial, sessions) = context().await;
        let id = &initial.public_session_id;
        let record = sessions.snapshot(id).unwrap();
        assert!(record.completion.is_none());
        let completion = BrokerCompletion::Captured(terminal(8));
        let (sink, manager, backend, mut inbound) =
            crate::transcript_sink::tests::test_sink_for(id).await;
        let responder = async {
            // One initial open and one internal read retry, followed by
            // preservation of the durable seal even though both reads failed.
            for mode in [TranscriptOpenMode::Continue, TranscriptOpenMode::Resume] {
                let mut peer = inbound.recv().await.unwrap();
                let (kind, body) = remote_exec_mux::read_frame(&mut peer).await.unwrap();
                assert_eq!(kind, MessageKind::TranscriptOpen);
                let open: TranscriptOpen = remote_exec_proto::message_codec::decode::<
                    msg::TranscriptOpen,
                >(&body, peer.protocol_minor())
                .unwrap();
                assert_eq!(open.public_session_id, *id);
                assert_eq!(open.mode, mode);
                if mode == TranscriptOpenMode::Continue {
                    remote_exec_mux::write_message::<msg::TranscriptOpenResult>(
                        &mut peer,
                        &TranscriptOpenResult {
                            path: "gone.log".into(),
                            received_offset: 8,
                            total_bytes: 8,
                            earliest_offset: 0,
                            seal: Some(TranscriptSeal {
                                captured_through: 8,
                                completion: completion.clone(),
                            }),
                            gaps: None,
                        },
                    )
                    .await
                    .unwrap();
                    assert_eq!(
                        remote_exec_mux::read_frame(&mut peer).await.unwrap().0,
                        MessageKind::TranscriptRead
                    );
                }
                remote_exec_mux::write_error(
                    &mut peer,
                    &DomainError::new(
                        RpcErrorCode::TranscriptNotFound,
                        "retention removed the archive",
                    ),
                )
                .await
                .unwrap();
                tokio::io::AsyncWriteExt::shutdown(&mut peer).await.unwrap();
            }
        };
        let (restored, ()) = tokio::time::timeout(Duration::from_secs(5), async {
            tokio::join!(
                transcripts.open_view(&record, sessions.clone(), ViewTranscript::Remote(sink)),
                responder
            )
        })
        .await
        .unwrap();
        let restored = restored.unwrap();
        assert_eq!(sessions.snapshot(id).unwrap().completion, Some(completion));
        let fetched = offer(&restored).await;
        assert_eq!(fetched.fetch().exit_code, Some(7));
        assert_eq!(fetched.fetch().to_offset, 8);
        assert!(fetched.fetch().gap);
        assert!(fetched.fetch().text.is_empty());
        assert!(fetched.fetch().output_path.is_none());
        drop(fetched);
        drop(restored);
        manager.await.unwrap();
        backend.shutdown().await;
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn unsealed_archive_removed_during_read_reopens_at_its_durable_cursor() {
        use remote_exec_proto::generated::contract::MessageKind;
        use remote_exec_proto::generated::messages::message as msg;
        use remote_exec_proto::message_codec;

        for reopen_succeeds in [false, true] {
            let (_root, transcripts, initial, sessions) = context().await;
            let id = &initial.public_session_id;
            sessions.capture(id, 3);
            let record = sessions.snapshot(id).unwrap();
            let (sink, manager, backend, mut inbound) =
                crate::transcript_sink::tests::test_sink_for(id).await;
            let reopen_error = DomainError::new(
                RpcErrorCode::FileReadFailed,
                "replacement archive cannot be opened",
            );
            let responder = async {
                for (mode, from_offset) in [
                    (TranscriptOpenMode::Continue, 3),
                    (TranscriptOpenMode::Resume, 0),
                    (TranscriptOpenMode::Continue, 8),
                ] {
                    let mut peer = inbound.recv().await.unwrap();
                    let (kind, body) = remote_exec_mux::read_frame(&mut peer).await.unwrap();
                    assert_eq!(kind, MessageKind::TranscriptOpen);
                    let open =
                        message_codec::decode::<msg::TranscriptOpen>(&body, peer.protocol_minor())
                            .unwrap();
                    assert_eq!(open.public_session_id, *id);
                    assert_eq!((open.mode, open.from_offset), (mode, from_offset));
                    let recovery = from_offset == 8;
                    if mode == TranscriptOpenMode::Continue && (!recovery || reopen_succeeds) {
                        remote_exec_mux::write_message::<msg::TranscriptOpenResult>(
                            &mut peer,
                            &TranscriptOpenResult {
                                path: if recovery { "restored.log" } else { "gone.log" }.into(),
                                received_offset: 8,
                                total_bytes: 8,
                                earliest_offset: 0,
                                seal: None,
                                gaps: None,
                            },
                        )
                        .await
                        .unwrap();
                        let (kind, body) = remote_exec_mux::read_frame(&mut peer).await.unwrap();
                        assert_eq!(kind, MessageKind::TranscriptRead);
                        let read = message_codec::decode::<msg::TranscriptRead>(
                            &body,
                            peer.protocol_minor(),
                        )
                        .unwrap();
                        assert_eq!(read.from_offset, 0);
                        assert!(read.max_bytes >= 8);
                        if recovery {
                            remote_exec_mux::write_message::<msg::TranscriptReadResult>(
                                &mut peer,
                                &TranscriptReadResult {
                                    earliest_offset: 0,
                                    from_offset: 0,
                                    file_offset: 0,
                                    length: 8,
                                    total_bytes: 8,
                                },
                            )
                            .await
                            .unwrap();
                            remote_exec_mux::write_frame(
                                &mut peer,
                                MessageKind::RawData,
                                b"restored",
                            )
                            .await
                            .unwrap();
                            break;
                        }
                    }
                    let error = if recovery {
                        reopen_error.clone()
                    } else {
                        DomainError::new(
                            RpcErrorCode::TranscriptNotFound,
                            "retention removed the archive",
                        )
                    };
                    remote_exec_mux::write_error(&mut peer, &error)
                        .await
                        .unwrap();
                    tokio::io::AsyncWriteExt::shutdown(&mut peer).await.unwrap();
                }
            };
            let (restored, ()) = tokio::time::timeout(Duration::from_secs(5), async {
                tokio::join!(
                    transcripts.open_view(&record, sessions.clone(), ViewTranscript::Remote(sink)),
                    responder,
                )
            })
            .await
            .unwrap();
            if reopen_succeeds {
                let restored = restored.unwrap();
                let fetched = offer(&restored).await;
                assert_eq!(fetched.fetch().text, "restored");
                assert_eq!(fetched.fetch().to_offset, 8);
                assert_eq!(fetched.fetch().output_path.as_deref(), Some("restored.log"));
                assert!(!fetched.fetch().gap);
            } else {
                let Err(error) = restored else {
                    panic!("an unavailable archive must not publish a view");
                };
                let archive_error = error.downcast::<ArchiveFailure>().unwrap();
                assert_eq!(archive_error.error, reopen_error);
                assert!(archive_error.known_terminal.is_none());
            }
            let current = sessions.snapshot(id).unwrap();
            assert!(current.completion.is_none());
            assert_eq!(
                current.captured_through,
                if reopen_succeeds { 8 } else { 3 }
            );
            manager.await.unwrap();
            backend.shutdown().await;
            transcripts.shutdown().await;
        }
    }

    #[tokio::test]
    async fn exec_attachment_rejects_a_foreign_principal_and_times_out_a_silent_peer() {
        use remote_exec_proto::generated::contract::MessageKind;
        let (link, _peer, mut inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
        let info = link.cached_info();
        let backend = crate::transcript_sink::tests::test_backend(link, 200);
        let resume = ExecResume {
            daemon_session_id: "saved-source".into(),
            from_offset: 3,
        };
        let foreign = ("another-daemon".into(), info.daemon_instance_id.clone());
        let Err(error) = bound_exec_attach(&backend, &foreign, &resume).await else {
            panic!("foreign principal accepted a resume");
        };
        assert!(
            error
                .to_string()
                .contains("selects another daemon principal"),
            "{error}"
        );
        assert!(matches!(
            inbound.try_recv(),
            Err(tokio::sync::mpsc::error::TryRecvError::Empty)
        ));

        let identity = (info.daemon_id.clone(), info.daemon_instance_id.clone());
        let (result, ()) = tokio::time::timeout(Duration::from_secs(3), async {
            tokio::join!(bound_exec_attach(&backend, &identity, &resume), async {
                let mut peer = inbound.recv().await.unwrap();
                assert_eq!(
                    remote_exec_mux::read_frame(&mut peer).await.unwrap().0,
                    MessageKind::ExecOpen
                );
                peer.abort_handle().closed().await;
            })
        })
        .await
        .unwrap();
        assert!(matches!(result, Err(DaemonClientError::RequestTimeout(_))));
        backend.shutdown().await;
    }

    #[tokio::test]
    async fn cleanup_rpc_spends_one_deadline_on_stop_and_release() {
        use remote_exec_proto::generated::contract::MessageKind;
        use remote_exec_proto::generated::messages::message as msg;

        let (link, _peer, mut inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
        let info = link.cached_info();
        let identity = (info.daemon_id.clone(), info.daemon_instance_id.clone());
        let backend = crate::transcript_sink::tests::test_backend(link, 5000);
        let cancel = CancellationToken::new();
        let deadline = tokio::time::Instant::now() + Duration::from_millis(250);
        let request = ExecStop {
            daemon_session_id: "source".into(),
            cause: ExecCloseCause::CapacityEvicted,
        };
        let rpc = async {
            cleanup_rpc(&backend, &identity, deadline, &cancel, |link, timeout| {
                let request = &request;
                async move { link.exec_stop(request, timeout).await }
            })
            .await
            .unwrap();
            release_source(
                &backend,
                &identity,
                "source",
                ExecReleaseMode::Abandon(ExecCloseCause::CapacityEvicted),
                deadline,
                &cancel,
            )
            .await;
        };
        let peer = async {
            let mut stop = inbound.recv().await.unwrap();
            assert_eq!(
                remote_exec_mux::read_frame(&mut stop).await.unwrap().0,
                MessageKind::ExecStop
            );
            remote_exec_mux::write_message::<msg::ExecStopped>(
                &mut stop,
                &remote_exec_proto::wire_contract::ExecStopped {},
            )
            .await
            .unwrap();
            let mut release = inbound.recv().await.unwrap();
            assert_eq!(
                remote_exec_mux::read_frame(&mut release).await.unwrap().0,
                MessageKind::ExecRelease
            );
            release.abort_handle().closed().await;
        };
        tokio::time::timeout(Duration::from_secs(2), async {
            tokio::join!(rpc, peer);
        })
        .await
        .unwrap();
        backend.shutdown().await;
    }

    #[tokio::test]
    async fn archival_read_error_preserves_the_known_terminal_from_a_source_lost_seal() {
        use remote_exec_proto::generated::contract::MessageKind;
        use remote_exec_proto::generated::messages::message as msg;
        let (_root, transcripts, view, sessions) = context().await;
        let record = sessions.snapshot(&view.public_session_id).unwrap();
        let known = terminal(9);
        let (sink, manager, backend, mut inbound) =
            crate::transcript_sink::tests::test_sink_for(&view.public_session_id).await;
        let failed = DomainError::new(RpcErrorCode::FileReadFailed, "archive read failed");
        let responder = async {
            for _ in 0..2 {
                let mut peer = inbound.recv().await.unwrap();
                assert_eq!(
                    remote_exec_mux::read_frame(&mut peer).await.unwrap().0,
                    MessageKind::TranscriptOpen
                );
                remote_exec_mux::write_message::<msg::TranscriptOpenResult>(
                    &mut peer,
                    &TranscriptOpenResult {
                        path: "sealed.log".into(),
                        received_offset: 3,
                        total_bytes: 3,
                        earliest_offset: 0,
                        seal: Some(TranscriptSeal {
                            captured_through: 3,
                            completion: BrokerCompletion::SourceLost(ExecSourceLost {
                                reason: ExecLossReason::ReplayUnavailable,
                                error: None,
                                known_terminal: Some(known.clone()),
                            }),
                        }),
                        gaps: None,
                    },
                )
                .await
                .unwrap();
                assert_eq!(
                    remote_exec_mux::read_frame(&mut peer).await.unwrap().0,
                    MessageKind::TranscriptRead
                );
                remote_exec_mux::write_error(&mut peer, &failed)
                    .await
                    .unwrap();
                tokio::io::AsyncWriteExt::shutdown(&mut peer).await.unwrap();
            }
        };
        let (opened, ()) = tokio::time::timeout(Duration::from_secs(5), async {
            tokio::join!(
                transcripts.open_view(&record, sessions.clone(), ViewTranscript::Remote(sink)),
                responder
            )
        })
        .await
        .unwrap();
        let Err(error) = opened else {
            panic!("archive unexpectedly read");
        };
        let error = error.downcast::<ArchiveFailure>().unwrap();
        assert_eq!(error.error, failed);
        assert_eq!(error.known_terminal, Some(known));
        manager.await.unwrap();
        backend.shutdown().await;
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn remote_append_failure_preserves_the_durable_cursor_and_can_retry() {
        use remote_exec_proto::generated::{contract::MessageKind, messages::message as msg};
        let (_root, transcripts, mut view, sessions) = context().await;
        view.append(0, "abc").await.unwrap();
        let (sink, manager, backend, mut inbound) =
            crate::transcript_sink::tests::test_sink_for(&view.public_session_id).await;
        Arc::get_mut(&mut view).unwrap().transcript = ViewTranscript::Remote(sink);
        let failed = DomainError::new(
            RpcErrorCode::FileWriteFailed,
            "archive disk rejected the append",
        );
        for reject in [true, false] {
            let events = vec![
                ExecEvent::Output {
                    from_offset: 3,
                    text: bytes::Bytes::from_static(b"def"),
                },
                ExecEvent::interrupted(DaemonClientError::Transport(anyhow::anyhow!(
                    "end of test"
                ))),
            ];
            let cancel = CancellationToken::new();
            let responder =
                async {
                    let mut peer = inbound.recv().await.unwrap();
                    let (kind, body) = remote_exec_mux::read_frame(&mut peer).await.unwrap();
                    assert_eq!(kind, MessageKind::TranscriptOpen);
                    let opened = remote_exec_proto::message_codec::decode::<msg::TranscriptOpen>(
                        &body,
                        peer.protocol_minor(),
                    )
                    .unwrap();
                    assert_eq!(opened.from_offset, 3);
                    remote_exec_mux::write_message::<msg::TranscriptOpenResult>(
                        &mut peer,
                        &TranscriptOpenResult {
                            path: "archive.log".into(),
                            received_offset: 3,
                            total_bytes: 3,
                            earliest_offset: 0,
                            seal: None,
                            gaps: None,
                        },
                    )
                    .await
                    .unwrap();
                    let (kind, body) = remote_exec_mux::read_frame(&mut peer).await.unwrap();
                    assert_eq!(kind, MessageKind::TranscriptAppendHeader);
                    let append = remote_exec_proto::message_codec::decode::<
                        msg::TranscriptAppendHeader,
                    >(&body, peer.protocol_minor())
                    .unwrap();
                    assert_eq!((append.from_offset, append.length), (3, 3));
                    assert_eq!(
                        remote_exec_mux::read_frame(&mut peer).await.unwrap(),
                        (MessageKind::RawData, b"def".to_vec())
                    );
                    if reject {
                        remote_exec_mux::write_error(&mut peer, &failed)
                            .await
                            .unwrap();
                    } else {
                        remote_exec_mux::write_message::<msg::TranscriptAck>(
                            &mut peer,
                            &TranscriptAck {
                                through_offset: 6,
                                earliest_offset: 0,
                            },
                        )
                        .await
                        .unwrap();
                    }
                };
            let (outcome, ()) = tokio::time::timeout(Duration::from_secs(5), async {
                tokio::join!(
                    relay_stream(&view, event_stream(events), &cancel),
                    responder
                )
            })
            .await
            .unwrap();
            let error = outcome.unwrap_err();
            if reject {
                assert_eq!(error.downcast::<ArchiveFailure>().unwrap().error, failed);
                assert_eq!(view.received(), 3);
            } else {
                assert_eq!(view.received(), 6);
            }
            assert_eq!(
                sessions
                    .snapshot(&view.public_session_id)
                    .unwrap()
                    .captured_through,
                view.received()
            );
        }
        drop(view);
        manager.await.unwrap();
        backend.shutdown().await;
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn remote_output_without_a_gap_does_not_reach_the_archive() {
        let (_root, transcripts, mut view, sessions) = context().await;
        view.append(0, "abc").await.unwrap();
        let (sink, manager, backend, mut inbound) =
            crate::transcript_sink::tests::test_sink_for(&view.public_session_id).await;
        Arc::get_mut(&mut view).unwrap().transcript = ViewTranscript::Remote(sink);

        let event = event_stream(vec![ExecEvent::Output {
            from_offset: 4,
            text: bytes::Bytes::from_static(b"ef"),
        }]);
        let error = relay_stream(&view, event, &CancellationToken::new())
            .await
            .unwrap_err();
        assert!(error.to_string().contains("missing an explicit gap"));
        assert_eq!(view.received(), 3);
        assert!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion
                .is_none()
        );
        assert!(matches!(
            inbound.try_recv(),
            Err(tokio::sync::mpsc::error::TryRecvError::Empty)
        ));
        drop(view);
        manager.await.unwrap();
        backend.shutdown().await;
        transcripts.shutdown().await;
    }

    #[tokio::test]
    async fn expired_archive_preserves_restored_completion_without_recreating_history() {
        for delivered in [false, true] {
            let (root, transcripts, view, sessions) =
                context_with_ttl(Duration::from_millis(10)).await;
            view.append(0, "finished").await.unwrap();
            let completion = BrokerCompletion::Captured(terminal(8));
            view.commit_completion(completion.clone()).await.unwrap();
            if delivered {
                offer(&view).await.accept();
            }
            let path = transcripts.local_store().await.unwrap().entries().await[0]
                .path
                .clone();
            sessions.shutdown().await.unwrap();
            tokio::time::sleep(Duration::from_millis(25)).await;
            let store = transcripts.local_store().await.unwrap();
            let removed = store.maintain().await.unwrap();
            assert!(
                removed
                    .iter()
                    .any(|entry| entry.session_id == view.public_session_id && entry.removed)
            );
            assert!(!path.exists());
            assert!(!path.with_extension("tlv").exists());

            let restored_sessions =
                SessionStore::load(root.path().join("sessions.tlv"), "broker-test", 64)
                    .await
                    .unwrap();
            let record = restored_sessions.snapshot(&view.public_session_id).unwrap();
            assert_eq!(record.completion, Some(completion.clone()));
            let restored = transcripts
                .open_view(
                    &record,
                    restored_sessions.clone(),
                    ViewTranscript::Local(store),
                )
                .await
                .unwrap();
            let fetched = offer(&restored).await;
            assert_eq!(fetched.fetch().status, ExecViewStatus::Exited);
            assert!(!fetched.fetch().running);
            assert_eq!(fetched.fetch().exit_code, Some(7));
            assert!(fetched.fetch().error.is_none());
            assert!(fetched.fetch().text.is_empty());
            assert_eq!(fetched.fetch().to_offset, 8);
            assert_eq!(fetched.fetch().earliest_offset, 8);
            assert_eq!(fetched.fetch().gap, !delivered);
            assert!(fetched.fetch().output_path.is_none());
            fetched.accept();
            let next = offer(&restored).await;
            assert!(next.fetch().text.is_empty());
            assert!(!next.fetch().gap);
            assert_eq!(next.fetch().exit_code, Some(7));
            assert!(next.fetch().output_path.is_none());
            assert_eq!(
                restored_sessions
                    .snapshot(&record.session_id)
                    .unwrap()
                    .completion,
                Some(completion)
            );
            assert!(
                !path.exists(),
                "restoring a completed mapping must not create a replacement archive"
            );
            assert!(!path.with_extension("tlv").exists());
        }
    }

    #[tokio::test]
    async fn running_view_continues_at_the_prior_cursor_after_archive_expiration() {
        let (_root, transcripts, view, sessions) =
            context_with_ttl(Duration::from_millis(10)).await;
        view.append(0, "prefix").await.unwrap();
        let store = transcripts.local_store().await.unwrap();
        let path = store.entries().await[0].path.clone();
        assert_eq!(view.received(), 6);
        tokio::time::sleep(Duration::from_millis(25)).await;
        let removed = store.maintain().await.unwrap();
        assert!(
            removed
                .iter()
                .any(|entry| entry.session_id == view.public_session_id && entry.removed)
        );
        assert!(!path.exists());
        assert_eq!(
            view.received(),
            6,
            "retention cannot reset the capture cursor"
        );

        view.append(6, "tail").await.unwrap();
        assert_eq!(view.received(), 10);
        assert_eq!(
            store
                .open_session(&view.public_session_id)
                .await
                .unwrap()
                .path,
            path
        );
        assert_eq!(std::fs::read(&path).unwrap(), b"tail");
        let fetched = offer(&view).await;
        assert_eq!(fetched.fetch().status, ExecViewStatus::Running);
        assert_eq!(fetched.fetch().text, "tail");
        assert_eq!(
            (
                fetched.fetch().from_offset,
                fetched.fetch().to_offset,
                fetched.fetch().earliest_offset
            ),
            (6, 10, 6)
        );
        assert!(fetched.fetch().gap);
        assert_eq!(fetched.fetch().output_path.as_deref(), path.to_str());
        fetched.accept();
        let next = offer(&view).await;
        assert!(next.fetch().text.is_empty());
        assert!(!next.fetch().gap);
        assert_eq!(next.fetch().to_offset, 10);
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .captured_through,
            10
        );
    }

    #[tokio::test]
    async fn retention_adds_only_uncovered_ranges_around_an_existing_gap() {
        let (_root, _transcripts, view, _sessions) = context().await;
        view.append(0, "prefix").await.unwrap();
        view.record_gap(GapInfo {
            from_offset: 6,
            to_offset: 100,
            reason: GapReason::ReplayOverflow,
        })
        .await
        .unwrap();
        view.append(100, "tail").await.unwrap();

        // A reopened archive can have a retention base before its first known
        // gap. Model that state before the retained prefix advances.
        view.cache.lock().unwrap().earliest = 0;
        view.observe_retention(101);

        let fetched = offer(&view).await;
        assert_eq!(fetched.fetch().delta_token_count, 1);
        assert!(fetched.fetch().text.ends_with("ail"));
        let ranges: Vec<_> = view
            .cache
            .lock()
            .unwrap()
            .gaps
            .iter()
            .map(|gap| (gap.info.from_offset, gap.info.to_offset))
            .collect();
        assert_eq!(ranges, [(0, 6), (6, 100), (100, 101)]);
    }

    #[tokio::test]
    async fn cancelled_snapshot_does_not_consume_output_gap_or_terminal() {
        let (_root, _transcripts, view, sessions) = context().await;
        view.append(0, "pre").await.unwrap();
        view.record_gap(GapInfo {
            from_offset: 3,
            to_offset: 100,
            reason: GapReason::ReplayOverflow,
        })
        .await
        .unwrap();
        view.append(100, "END").await.unwrap();
        view.commit_completion(BrokerCompletion::Captured(terminal(103)))
            .await
            .unwrap();
        let first = offer(&view).await;
        assert!(first.fetch().gap);
        assert!(first.fetch().text.contains("output gap 3..100"));
        assert_eq!(first.fetch().to_offset, 103);
        assert_eq!(first.fetch().exit_code, Some(7));
        drop(first);
        assert_eq!(
            sessions.snapshot(&view.public_session_id).unwrap().delivery,
            SessionDelivery::Pending(0)
        );
        let second = offer(&view).await;
        assert!(second.fetch().text.contains("pre") && second.fetch().text.ends_with("END"));
        assert!(second.fetch().text.contains("output gap 3..100"));
        second.accept();
        assert_eq!(
            sessions.snapshot(&view.public_session_id).unwrap().delivery,
            SessionDelivery::TerminalDelivered(103)
        );
        let next = offer(&view).await;
        assert!(next.fetch().text.is_empty());
        assert!(!next.fetch().gap);
    }
    #[tokio::test]
    async fn zero_output_terminal_delivery_is_explicit() {
        let (_root, _transcripts, view, sessions) = context().await;
        view.commit_completion(BrokerCompletion::Captured(terminal(0)))
            .await
            .unwrap();
        let offered = offer(&view).await;
        assert!(!offered.fetch().running);
        assert!(offered.fetch().text.is_empty());
        assert_eq!(
            sessions.snapshot(&view.public_session_id).unwrap().delivery,
            SessionDelivery::Pending(0)
        );
        offered.accept();
        assert_eq!(
            sessions.snapshot(&view.public_session_id).unwrap().delivery,
            SessionDelivery::TerminalDelivered(0)
        );
    }
    #[tokio::test]
    async fn publishing_snapshot_keeps_later_output_and_gap() {
        let (_root, _transcripts, view, _sessions) = context().await;
        view.append(0, "first").await.unwrap();
        let first = offer(&view).await;
        view.append(5, " second").await.unwrap();
        view.record_gap(GapInfo {
            from_offset: 12,
            to_offset: 100,
            reason: GapReason::ReplayOverflow,
        })
        .await
        .unwrap();
        view.append(100, "tail").await.unwrap();
        first.accept();
        let next = offer(&view).await;
        assert!(next.fetch().text.contains(" second") && next.fetch().text.ends_with("tail"));
        assert!(next.fetch().gap);
        assert_eq!(next.fetch().to_offset, 104);
    }
    #[tokio::test]
    async fn consuming_callers_serialize_without_stopping_capture() {
        let (_root, _transcripts, view, _sessions) = context().await;
        view.append(0, "first").await.unwrap();
        let first = offer(&view).await;
        let second = offer(&view);
        tokio::pin!(second);
        assert!(second.as_mut().now_or_never().is_none());
        view.append(5, " second").await.unwrap();
        drop(first);
        assert_eq!(second.await.fetch().text, "first second");
    }
    #[tokio::test]
    async fn sealed_archive_recovers_the_same_completion_before_broker_commit() {
        let (_root, transcripts, view, sessions) = context().await;
        view.append(0, "pre").await.unwrap();
        view.record_gap(GapInfo {
            from_offset: 3,
            to_offset: 100,
            reason: GapReason::ReplayOverflow,
        })
        .await
        .unwrap();
        view.append(100, "END").await.unwrap();
        let completion = BrokerCompletion::Captured(terminal(103));
        transcripts
            .local_store()
            .await
            .unwrap()
            .seal(
                &view.public_session_id,
                &TranscriptSeal {
                    completion: completion.clone(),
                    captured_through: 103,
                },
            )
            .await
            .unwrap();
        assert!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion
                .is_none()
        );
        let record = sessions.snapshot(&view.public_session_id).unwrap();
        let resumed = transcripts
            .open_view(
                &record,
                sessions.clone(),
                ViewTranscript::Local(transcripts.local_store().await.unwrap()),
            )
            .await
            .unwrap();
        let runtime = ExecRuntimeStart {
            view: resumed.clone(),
            backend: None,
            daemon_identity: (record.daemon_id, record.daemon_instance_id),
            daemon_session_id: record.daemon_session_id,
            stream: None,
            startup_cancel: None,
            sessions: sessions.clone(),
        };
        let task = tokio::spawn(run_runtime(runtime));
        let mut changes = sessions.subscribe();
        while sessions
            .snapshot(&view.public_session_id)
            .unwrap()
            .completion
            .is_none()
        {
            changes.changed().await.unwrap();
        }
        let fetch = offer(&resumed).await;
        assert!(fetch.fetch().text.contains("pre") && fetch.fetch().text.ends_with("END"));
        assert_eq!(fetch.fetch().to_offset, 103);
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion,
            Some(completion)
        );
        fetch.accept();
        task.await.unwrap();
    }
    #[tokio::test]
    async fn removed_endpoint_abandons_recovery_without_claiming_daemon_restart() {
        let (_root, _transcripts, view, sessions) = context().await;
        view.append(0, "saved prefix").await.unwrap();
        let record = sessions.snapshot(&view.public_session_id).unwrap();
        let task = tokio::spawn(run_runtime(ExecRuntimeStart {
            view: view.clone(),
            backend: None,
            daemon_identity: (record.daemon_id, record.daemon_instance_id),
            daemon_session_id: record.daemon_session_id,
            stream: None,
            startup_cancel: None,
            sessions: sessions.clone(),
        }));
        let mut changes = sessions.subscribe();
        while sessions
            .snapshot(&view.public_session_id)
            .unwrap()
            .completion
            .is_none()
        {
            changes.changed().await.unwrap();
        }
        let record = sessions.snapshot(&view.public_session_id).unwrap();
        assert!(matches!(
            record.completion,
            Some(BrokerCompletion::SourceLost(ExecSourceLost {
                reason: ExecLossReason::EndpointRemoved,
                known_terminal: None,
                ..
            }))
        ));
        assert!(record.intent.is_none());
        let fetched = offer(&view).await;
        assert_eq!(fetched.fetch().text, "saved prefix");
        assert!(!fetched.fetch().running);
        assert!(fetched.fetch().error.is_some());
        fetched.accept();
        task.await.unwrap();
        assert!(sessions.snapshot(&view.public_session_id).is_none());
    }
    #[tokio::test]
    async fn caller_intent_never_changes_a_committed_result() {
        let (_root, _transcripts, view, sessions) = context().await;
        let completion = BrokerCompletion::Captured(terminal(0));
        view.commit_completion(completion.clone()).await.unwrap();
        sessions
            .set_intent(&view.public_session_id, ExecCloseCause::CapacityEvicted)
            .await
            .unwrap();
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion,
            Some(completion)
        );
        let fetched = offer(&view).await;
        assert_eq!(fetched.fetch().status, ExecViewStatus::Exited);
        assert!(fetched.fetch().error.is_none());
    }
    #[tokio::test]
    async fn failed_archive_read_has_owned_cleanup_and_preserves_an_existing_result() {
        for (completed, directory) in [(false, true), (true, true), (false, false), (true, false)] {
            let (_root, transcripts, view, sessions) = context().await;
            view.append(0, "prefix").await.unwrap();
            if completed {
                view.commit_completion(BrokerCompletion::Captured(terminal(6)))
                    .await
                    .unwrap();
            }
            let record = sessions.snapshot(&view.public_session_id).unwrap();
            let path = transcripts.local_store().await.unwrap().entries().await[0]
                .path
                .clone();
            transcripts
                .local_store()
                .await
                .unwrap()
                .read(&record.session_id, 0, 6)
                .await
                .unwrap();
            if directory {
                tokio::fs::remove_file(&path).await.unwrap();
                tokio::fs::create_dir(&path).await.unwrap();
            } else {
                // read_exact must observe a real archive truncation, rather
                // than treating its EOF as a broker-daemon transport failure.
                tokio::fs::write(&path, b"p").await.unwrap();
            }
            let restoring = transcripts.clone();
            let failure_sessions = sessions.clone();
            let id = record.session_id.clone();
            let error = match transcripts
                .get_or_start(&id, async move {
                    let opened = restoring
                        .open_view(
                            &record,
                            failure_sessions.clone(),
                            ViewTranscript::Local(restoring.local_store().await.unwrap()),
                        )
                        .await;
                    match opened {
                        Ok(_) => panic!("reading a damaged archive must fail"),
                        Err(error) => Err(ExecInitializationFailure::archive(
                            error,
                            record,
                            failure_sessions,
                            None,
                        )),
                    }
                })
                .await
            {
                Err(error) => error,
                Ok(_) => panic!("archive read error must reach the caller"),
            };
            assert_eq!(
                error.code.as_str(),
                RpcErrorCode::FileReadFailed.wire_value()
            );
            assert!(transcripts.wait_closed(&id, Duration::from_secs(2)).await);
            let record = sessions.snapshot(&id).unwrap();
            assert_eq!(record.delivery, SessionDelivery::Pending(0));
            if completed {
                assert_eq!(
                    record.completion,
                    Some(BrokerCompletion::Captured(terminal(6)))
                );
            } else {
                assert!(matches!(
                    &record.completion,
                    Some(BrokerCompletion::SourceLost(ExecSourceLost {
                        reason: ExecLossReason::ArchiveUnavailable,
                        ..
                    }))
                ));
            }
            if directory {
                tokio::fs::remove_dir(&path).await.unwrap();
            }
            tokio::fs::write(&path, b"prefix").await.unwrap();
            let restored = transcripts
                .open_view(
                    &record,
                    sessions.clone(),
                    ViewTranscript::Local(transcripts.local_store().await.unwrap()),
                )
                .await
                .unwrap();
            let offered = offer(&restored).await;
            assert_eq!(offered.fetch().text, "prefix");
            assert_eq!(record.delivery, SessionDelivery::Pending(0));
        }
    }
    #[tokio::test]
    async fn conflicting_terminal_is_rejected_and_prior_result_stays_authoritative() {
        let (_root, _transcripts, view, sessions) = context().await;
        let first = BrokerCompletion::Captured(terminal(0));
        view.commit_completion(first.clone()).await.unwrap();
        let conflict = BrokerCompletion::SourceLost(ExecSourceLost {
            reason: ExecLossReason::ReplayUnavailable,
            error: None,
            known_terminal: None,
        });
        assert!(view.commit_completion(conflict).await.is_err());
        assert_eq!(
            sessions
                .snapshot(&view.public_session_id)
                .unwrap()
                .completion,
            Some(first)
        );
    }
    #[tokio::test]
    async fn failed_runtime_initialization_is_retryable_and_cancelled_waiter_keeps_one_owner() {
        use std::sync::atomic::{AtomicUsize, Ordering};
        let (_root, transcripts, view, sessions) = context().await;
        let attempts = Arc::new(AtomicUsize::new(0));
        let start = CancellationToken::new();
        let release = CancellationToken::new();
        let first_transcripts = transcripts.clone();
        let id = view.public_session_id.clone();
        let first_attempts = attempts.clone();
        let first_start = start.clone();
        let first_release = release.clone();
        let waiter = tokio::spawn(async move {
            first_transcripts
                .get_or_start(&id, async move {
                    first_attempts.fetch_add(1, Ordering::SeqCst);
                    first_start.cancel();
                    first_release.cancelled().await;
                    Err(ExecInitializationFailure::retry(DomainError::new(
                        RpcErrorCode::DaemonUnavailable,
                        "test endpoint is reconnecting",
                    )))
                })
                .await
        });
        start.cancelled().await;
        waiter.abort();
        assert!(matches!(waiter.await, Err(error) if error.is_cancelled()));
        let second = transcripts.get_or_start(&view.public_session_id, async {
            panic!("cancelled waiter must not launch a duplicate initializer")
        });
        tokio::pin!(second);
        assert!(second.as_mut().now_or_never().is_none());
        release.cancel();
        assert_eq!(second.await.err().unwrap().wire_code(), "unavailable");
        view.commit_completion(BrokerCompletion::Captured(terminal(0)))
            .await
            .unwrap();
        let runtime = ExecRuntimeStart {
            view: view.clone(),
            backend: None,
            daemon_identity: ("daemon-a".into(), "instance".into()),
            daemon_session_id: "private".into(),
            stream: None,
            startup_cancel: None,
            sessions: sessions.clone(),
        };
        let recovered = transcripts
            .get_or_start(&view.public_session_id, async move { Ok(runtime) })
            .await
            .unwrap();
        assert_eq!(attempts.load(Ordering::SeqCst), 1);
        assert_eq!(recovered.status(), ExecViewStatus::Exited);
        offer(&recovered).await.accept();
    }
    #[tokio::test]
    async fn restored_view_is_consistent_before_a_runtime_or_fetch_can_observe_it() {
        for sealed in [false, true] {
            let (root, transcripts, view, sessions) = context().await;
            let session_id = view.public_session_id.clone();
            view.append(0, "first").await.unwrap();
            offer(&view).await.accept();
            sessions.shutdown().await.unwrap();
            drop(view);

            let archive = transcripts.local_store().await.unwrap();
            archive.append(&session_id, 5, b"restored").await.unwrap();
            if sealed {
                archive
                    .seal(
                        &session_id,
                        &TranscriptSeal {
                            completion: BrokerCompletion::Captured(terminal(13)),
                            captured_through: 13,
                        },
                    )
                    .await
                    .unwrap();
            }
            let sessions = SessionStore::load(root.path().join("sessions.tlv"), "broker-test", 64)
                .await
                .unwrap();
            let record = sessions.snapshot(&session_id).unwrap();
            assert_eq!(record.captured_through, 5);
            assert_eq!(record.delivery, SessionDelivery::Pending(5));
            let restored = transcripts
                .open_view(&record, sessions, ViewTranscript::Local(archive))
                .await
                .unwrap();
            // No output runtime has run. Opening alone must reconcile before
            // any consumer can render the restored bytes with an older cursor.
            let offered = offer(&restored).await;
            assert_eq!(offered.fetch().text, "restored");
            assert_eq!(offered.fetch().from_offset, 5);
            assert_eq!(offered.fetch().to_offset, 13);
            assert_eq!(offered.fetch().running, !sealed);
            offered.accept();
            let next = offer(&restored).await;
            assert!(next.fetch().text.is_empty());
            assert_eq!(next.fetch().from_offset, 13);
        }
    }
    #[test]
    fn bounded_preview_preserves_head_tail_and_absolute_offsets() {
        let mut delta = DeltaBuffer::new(10);
        delta.push(10, b"head");
        delta.push(14, &vec![b'x'; 3 * 1024 * 1024]);
        delta.push(14 + (3 * 1024 * 1024) as u64, b"tail");
        let rendered = delta.render(Some("archive"), Some(10), &[], 0);
        assert!(rendered.text.starts_with("head") && rendered.text.ends_with("tail"));
        assert_eq!(rendered.from_offset, 10);
        assert!(rendered.omitted > 0);
        delta.discard_through(delta.end_offset());
        assert_eq!(delta.start_offset(), delta.end_offset());
    }

    #[test]
    fn preview_keeps_gap_markers_complete_even_with_a_zero_output_budget() {
        let mut delta = DeltaBuffer::new(0);
        delta.push(0, b"pre");
        delta.advance_to(3);
        delta.break_at_gap(3);
        delta.advance_to(100);
        delta.push(100, b"tail");
        let gaps = [PendingGap {
            generation: 1,
            info: GapInfo {
                from_offset: 3,
                to_offset: 100,
                reason: GapReason::ReplayOverflow,
            },
        }];

        let empty_budget = delta.render(None, Some(0), &gaps, 0);
        assert!(empty_budget.text.contains("output gap 3..100"));
        assert!(empty_budget.text.contains("3 output bytes omitted"));
        assert!(empty_budget.text.contains("4 output bytes omitted"));
        assert!(!empty_budget.text.contains("97 output bytes omitted"));

        let visible_output = delta.render(None, Some(100), &gaps, 0);
        assert!(visible_output.text.starts_with("pre"));
        assert!(visible_output.text.contains("output gap 3..100"));
        assert!(visible_output.text.ends_with("tail"));
        assert_eq!(visible_output.omitted, 0);
    }

    #[test]
    fn output_byte_count_sweeps_sorted_gaps_across_adjacent_ranges() {
        let gaps = [
            PendingGap {
                generation: 1,
                info: GapInfo {
                    from_offset: 2,
                    to_offset: 3,
                    reason: GapReason::ReplayOverflow,
                },
            },
            PendingGap {
                generation: 2,
                info: GapInfo {
                    from_offset: 6,
                    to_offset: 8,
                    reason: GapReason::TranscriptTrim,
                },
            },
        ];
        let mut next_gap = 0;
        assert_eq!(
            output_bytes_between_pending_from(0, 5, &gaps, &mut next_gap),
            4
        );
        assert_eq!(next_gap, 1);
        assert_eq!(
            output_bytes_between_pending_from(5, 10, &gaps, &mut next_gap),
            3
        );
        assert_eq!(next_gap, 2);
    }
}
