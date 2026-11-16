//! Broker-side exec transcript relay and fetch views.
//!
//! The execution daemon owns the process and its replay window. The broker
//! relays pushed output into the local transcript store and keeps a bounded
//! head/tail delta so each fetch can render a compact preview.

use std::collections::{HashMap, VecDeque};
#[cfg(test)]
use std::future::Future;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};

use futures_util::FutureExt;
use remote_exec_host::exec::session::{ReplaySnapshot, SessionEvent, SessionExit};
use remote_exec_host::exec::transcript_store::{TranscriptConfig, TranscriptStore};
use remote_exec_proto::generated::contract::limits;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{ExecAttach, ExecExit, TerminalReason};
use tokio::sync::{Mutex, OwnedMutexGuard, watch};
use tokio_util::sync::CancellationToken;

use crate::daemon_client::DaemonClientError;
use crate::exec_stream::ExecStream;
use crate::session_store::SessionStore;
use crate::target::TargetBackend;
use crate::transcript_sink::RemoteTranscriptSink;

const BYTES_PER_TOKEN: u64 = 4;
const DEFAULT_MAX_OUTPUT_TOKENS: u64 = 10_000;
const RELAY_MIN_BACKOFF: Duration = Duration::from_millis(100);
const RELAY_MAX_BACKOFF: Duration = Duration::from_secs(5);

/// Where one session's transcript is materialized.
#[derive(Clone)]
struct TranscriptStart {
    path: String,
    received: u64,
    total: u64,
    earliest: u64,
    delta_start: u64,
    delta_head: Vec<u8>,
    delta_tail: Vec<u8>,
    gap: bool,
}

#[derive(Clone)]
pub(crate) enum ViewTranscript {
    /// The broker host is the local endpoint.
    Local(Arc<TranscriptStore>),
    /// The local endpoint is another target; relay over its transcript sink.
    Remote(RemoteTranscriptSink),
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

impl From<SessionExit> for ExecViewStatus {
    fn from(_exit: SessionExit) -> Self {
        Self::Exited
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct Progress {
    received: u64,
    finished: bool,
    ready: bool,
}

/// Result of one fetch from a session's delta window.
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
    pub(crate) error: Option<remote_exec_proto::error::Error>,
}

pub(crate) struct ExecView {
    pub(crate) public_session_id: String,
    pub(crate) target: String,
    pub(crate) session_command: String,
    transcript: ViewTranscript,
    transcript_path: String,
    started_at: Instant,
    received: AtomicU64,
    total: AtomicU64,
    earliest: AtomicU64,
    delivered: AtomicU64,
    wall_time_ms: AtomicU64,
    status: StdMutex<ExecViewStatus>,
    retired: AtomicBool,
    terminal_published: AtomicBool,
    exit_code: StdMutex<Option<i32>>,
    terminal_error: StdMutex<Option<remote_exec_proto::error::Error>>,
    delta: StdMutex<DeltaBuffer>,
    gap_generation: AtomicU64,
    reported_gap_generation: AtomicU64,
    seen_replay: AtomicBool,
    progress: watch::Sender<Progress>,
    cancel: CancellationToken,
    close_requested: CancellationToken,
    fetch_lock: Mutex<()>,
    fetch_gate: Arc<Mutex<()>>,
    forced_terminal_reason: StdMutex<Option<TerminalReason>>,
    acker: StdMutex<Option<crate::exec_stream::ExecAcker>>,
}

impl ExecView {
    fn new(
        public_session_id: String,
        target: String,
        session_command: String,
        transcript: ViewTranscript,
        start: TranscriptStart,
        initial_delivered: Option<u64>,
    ) -> Self {
        let (progress, _) = watch::channel(Progress {
            received: start.received,
            finished: false,
            ready: false,
        });
        let delivered = initial_delivered.unwrap_or(start.received);
        let effective_delivered = start.delta_start.max(delivered.min(start.received));
        let delta = DeltaBuffer::recovered(
            effective_delivered,
            start.received,
            start.delta_head,
            start.delta_tail,
        );
        Self {
            public_session_id,
            target,
            session_command,
            transcript,
            transcript_path: start.path,
            started_at: Instant::now(),
            received: AtomicU64::new(start.received),
            total: AtomicU64::new(start.total.max(start.received)),
            earliest: AtomicU64::new(start.earliest),
            delivered: AtomicU64::new(effective_delivered),
            wall_time_ms: AtomicU64::new(0),
            status: StdMutex::new(ExecViewStatus::Running),
            retired: AtomicBool::new(false),
            terminal_published: AtomicBool::new(false),
            exit_code: StdMutex::new(None),
            terminal_error: StdMutex::new(None),
            delta: StdMutex::new(delta),
            gap_generation: AtomicU64::new(u64::from(start.gap)),
            reported_gap_generation: AtomicU64::new(0),
            seen_replay: AtomicBool::new(false),
            progress,
            cancel: CancellationToken::new(),
            close_requested: CancellationToken::new(),
            fetch_lock: Mutex::new(()),
            fetch_gate: Arc::new(Mutex::new(())),
            forced_terminal_reason: StdMutex::new(None),
            acker: StdMutex::new(None),
        }
    }

    pub(crate) fn received(&self) -> u64 {
        self.received.load(Ordering::Acquire)
    }

    pub(crate) fn delivered(&self) -> u64 {
        self.delivered.load(Ordering::Acquire)
    }

    pub(crate) fn status(&self) -> ExecViewStatus {
        *self.status.lock().unwrap_or_else(|p| p.into_inner())
    }

    pub(crate) fn mark_retired(&self) {
        self.retired.store(true, Ordering::Release);
        self.notify();
    }

    pub(crate) fn cancel(&self) {
        self.cancel.cancel();
    }

    pub(crate) fn mark_capacity_evicted(&self) {
        *self
            .forced_terminal_reason
            .lock()
            .unwrap_or_else(|p| p.into_inner()) = Some(TerminalReason::CapacityEvicted);
        self.close_requested.cancel();
        self.notify();
    }

    pub(crate) fn is_closing(&self) -> bool {
        self.close_requested.is_cancelled()
    }

    pub(crate) fn set_acker(&self, acker: crate::exec_stream::ExecAcker) {
        *self.acker.lock().unwrap_or_else(|p| p.into_inner()) = Some(acker);
    }

    async fn observe_replay(&self, snapshot: &ReplaySnapshot) {
        let _guard = self.fetch_lock.lock().await;
        self.earliest
            .fetch_max(snapshot.earliest_offset, Ordering::AcqRel);
        self.total.fetch_max(snapshot.total_bytes, Ordering::AcqRel);
        if snapshot.earliest_offset > self.received() {
            self.gap_generation.fetch_add(1, Ordering::AcqRel);
        }
        self.notify();
    }

    pub(crate) async fn append(&self, text: &str) -> Result<(), String> {
        let _guard = self.fetch_lock.lock().await;
        let offset = self.received();
        let bytes = text.as_bytes();
        match &self.transcript {
            ViewTranscript::Local(store) => {
                store
                    .append(&self.public_session_id, offset, bytes)
                    .await
                    .map_err(|error| error.to_string())?;
            }
            ViewTranscript::Remote(sink) => {
                sink.append(offset, bytes)
                    .await
                    .map_err(|error| error.to_string())?;
            }
        }
        self.record_output(text);
        Ok(())
    }

    pub(crate) async fn close(&self, status: &str) {
        match &self.transcript {
            ViewTranscript::Local(store) => {
                let transcript_status = if self
                    .forced_terminal_reason
                    .lock()
                    .unwrap_or_else(|p| p.into_inner())
                    .is_some()
                {
                    "capacity_evicted"
                } else {
                    status
                };
                if let Err(error) = store
                    .close(&self.public_session_id, transcript_status)
                    .await
                {
                    tracing::debug!(%error, "failed to close local transcript");
                }
            }
            ViewTranscript::Remote(sink) => {
                let exit_code = *self.exit_code.lock().unwrap_or_else(|p| p.into_inner());
                let terminal_reason = self
                    .forced_terminal_reason
                    .lock()
                    .unwrap_or_else(|p| p.into_inner())
                    .unwrap_or_else(|| {
                        if status == "lost" {
                            TerminalReason::DaemonRestarted
                        } else {
                            TerminalReason::Exited
                        }
                    });
                sink.close(
                    ExecExit {
                        code: exit_code.unwrap_or(0),
                        signal: None,
                        wall_time_ms: self.wall_time_ms.load(Ordering::Acquire),
                    },
                    terminal_reason,
                )
                .await;
            }
        }
    }

    fn record_output(&self, text: &str) {
        let len = text.len() as u64;
        let received = self.received.fetch_add(len, Ordering::AcqRel) + len;
        self.total.fetch_max(received, Ordering::AcqRel);
        self.delta
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .push(text.as_bytes());
        self.notify();
    }

    async fn record_gap(&self, from_offset: u64, to_offset: u64) -> Result<(), String> {
        let _guard = self.fetch_lock.lock().await;
        if to_offset <= self.received() {
            return Ok(());
        }
        match &self.transcript {
            ViewTranscript::Local(store) => store
                .record_gap(
                    &self.public_session_id,
                    from_offset,
                    to_offset,
                    remote_exec_host::exec::transcript_store::TranscriptGapReason::ReplayOverflow,
                )
                .await
                .map_err(|error| error.to_string())?,
            ViewTranscript::Remote(sink) => {
                sink.record_gap(remote_exec_proto::wire_contract::GapInfo {
                    from_offset,
                    to_offset,
                    reason: remote_exec_proto::wire_contract::GapReason::ReplayOverflow,
                })
                .await
                .map_err(|error| error.to_string())?;
            }
        }
        self.received.store(to_offset, Ordering::Release);
        self.total.fetch_max(to_offset, Ordering::AcqRel);
        self.delta
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .advance_to(to_offset);
        self.gap_generation.fetch_add(1, Ordering::AcqRel);
        self.earliest.fetch_max(to_offset, Ordering::AcqRel);
        self.notify();
        Ok(())
    }

    pub(crate) async fn finish(&self, exit: SessionExit, wall_time_ms: u64) {
        let _guard = self.fetch_lock.lock().await;
        *self.status.lock().unwrap_or_else(|p| p.into_inner()) = ExecViewStatus::Exited;
        *self.exit_code.lock().unwrap_or_else(|p| p.into_inner()) = exit.code();
        self.wall_time_ms.store(wall_time_ms, Ordering::Release);
        self.notify();
    }

    pub(crate) async fn mark_capture_failed(&self, error: remote_exec_proto::error::Error) {
        let _guard = self.fetch_lock.lock().await;
        *self
            .terminal_error
            .lock()
            .unwrap_or_else(|p| p.into_inner()) = Some(error);
        *self.status.lock().unwrap_or_else(|p| p.into_inner()) = ExecViewStatus::Lost;
        self.close("lost").await;
        self.notify();
    }

    pub(crate) async fn mark_lost(&self) {
        let _guard = self.fetch_lock.lock().await;
        if self.status() == ExecViewStatus::Exited {
            return;
        }
        // Close the retained archive before exposing the terminal fetch. Losing
        // a process instance is final, rather than a transient sink outage.
        self.close("lost").await;
        *self.status.lock().unwrap_or_else(|p| p.into_inner()) = ExecViewStatus::Lost;
        self.notify();
    }

    fn notify(&self) {
        let _ = self.progress.send_replace(Progress {
            received: self.received(),
            finished: self.status() != ExecViewStatus::Running,
            ready: self.seen_replay.load(Ordering::Acquire),
        });
    }

    pub(crate) async fn wait_until_finished(&self, timeout: Duration) -> bool {
        let mut changes = self.progress.subscribe();
        if self.status() != ExecViewStatus::Running {
            return true;
        }
        tokio::time::timeout(timeout, async {
            loop {
                if changes.changed().await.is_err() || self.status() != ExecViewStatus::Running {
                    return self.status() != ExecViewStatus::Running;
                }
            }
        })
        .await
        .unwrap_or(false)
    }

    pub(crate) async fn wait_for_change(&self, after_received: u64, timeout: Duration) -> bool {
        let mut changes = self.progress.subscribe();
        let deadline = Instant::now() + timeout;
        loop {
            if self.received() > after_received || self.status() != ExecViewStatus::Running {
                return true;
            }
            let now = Instant::now();
            if now >= deadline {
                return false;
            }
            let remaining = deadline.saturating_duration_since(now);
            match tokio::time::timeout(remaining, changes.changed()).await {
                Ok(Ok(())) => continue,
                Ok(Err(_)) | Err(_) => return self.received() > after_received,
            }
        }
    }

    #[cfg(test)]
    async fn fetch(&self, max_output_tokens: Option<u32>) -> ExecFetch {
        let _guard = self.fetch_lock.lock().await;
        let fetch = self.fetch_snapshot(max_output_tokens);
        self.commit_fetch(fetch.to_offset, self.gap_generation.load(Ordering::Acquire));
        fetch
    }

    /// A snapshot is only consumed when the complete tool result is handed out.
    /// Holding this gate serializes consuming callers without blocking capture.
    pub(crate) async fn prepare_fetch(
        self: &Arc<Self>,
        max_output_tokens: Option<u32>,
        sessions: SessionStore,
    ) -> ExecFetchHandoff {
        let gate = self.fetch_gate.clone().lock_owned().await;
        let _capture = self.fetch_lock.lock().await;
        ExecFetchHandoff {
            fetch: self.fetch_snapshot(max_output_tokens),
            gap_generation: self.gap_generation.load(Ordering::Acquire),
            view: self.clone(),
            sessions,
            _gate: gate,
            creation: None,
        }
    }

    #[cfg(test)]
    pub(crate) async fn fetch_and_persist<F, Fut>(
        &self,
        max_output_tokens: Option<u32>,
        persist: F,
    ) -> anyhow::Result<ExecFetch>
    where
        F: FnOnce(u64) -> Fut,
        Fut: Future<Output = anyhow::Result<()>>,
    {
        let _guard = self.fetch_lock.lock().await;
        let fetch = self.fetch_snapshot(max_output_tokens);
        persist(fetch.to_offset).await?;
        self.commit_fetch(fetch.to_offset, self.gap_generation.load(Ordering::Acquire));
        let acker = self.acker.lock().unwrap_or_else(|p| p.into_inner()).clone();
        if let Some(acker) = acker {
            let _ = acker.acknowledge_fetch(fetch.to_offset).await;
        }
        Ok(fetch)
    }

    fn fetch_snapshot(&self, max_output_tokens: Option<u32>) -> ExecFetch {
        let (rendered, to_offset, delta_bytes) = {
            let delta = self.delta.lock().unwrap_or_else(|p| p.into_inner());
            let to_offset = delta.end_offset();
            let rendered = delta.render(&self.transcript_path, max_output_tokens);
            let delta_bytes = to_offset.saturating_sub(delta.start_offset());
            (rendered, to_offset, delta_bytes)
        };
        let status = self.status();
        let exit_code = *self.exit_code.lock().unwrap_or_else(|p| p.into_inner());
        ExecFetch {
            text: rendered.text,
            from_offset: rendered.from_offset,
            to_offset,
            total_bytes: self.total.load(Ordering::Acquire).max(to_offset),
            earliest_offset: self.earliest.load(Ordering::Acquire),
            delta_token_count: delta_bytes.div_ceil(BYTES_PER_TOKEN),
            truncated: rendered.omitted > 0,
            gap: self.gap_generation.load(Ordering::Acquire)
                > self.reported_gap_generation.load(Ordering::Acquire),
            output_path: Some(self.transcript_path.clone()),
            status,
            exit_code,
            wall_time_seconds: if status == ExecViewStatus::Running {
                self.started_at.elapsed().as_secs_f64()
            } else {
                self.wall_time_ms.load(Ordering::Acquire) as f64 / 1000.0
            },
            running: status == ExecViewStatus::Running,
            error: self
                .terminal_error
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .clone(),
        }
    }

    fn commit_fetch(&self, to_offset: u64, gap_generation: u64) {
        self.delta
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .discard_through(to_offset);
        self.delivered.fetch_max(to_offset, Ordering::AcqRel);
        self.reported_gap_generation
            .fetch_max(gap_generation, Ordering::AcqRel);
    }
}

/// Unaccepted results release only the consuming-caller gate. Capture, gaps and
/// delivered cursors are unchanged, including when a ready future is dropped.
pub(crate) struct ExecFetchHandoff {
    fetch: ExecFetch,
    gap_generation: u64,
    view: Arc<ExecView>,
    sessions: SessionStore,
    _gate: OwnedMutexGuard<()>,
    creation: Option<ExecCreationInterest>,
}

impl ExecFetchHandoff {
    pub(crate) fn fetch(&self) -> &ExecFetch {
        &self.fetch
    }

    pub(crate) fn with_creation(mut self, creation: ExecCreationInterest) -> Self {
        self.creation = Some(creation);
        self
    }

    pub(crate) fn accept(mut self) {
        if let Some(creation) = self.creation.take() {
            creation.accept();
        }
        self.view
            .commit_fetch(self.fetch.to_offset, self.gap_generation);
        self.sessions
            .publish_delivered(&self.view.public_session_id, self.fetch.to_offset);
        if !self.fetch.running {
            self.view.terminal_published.store(true, Ordering::Release);
            self.view.notify();
        }
        if let Some(acker) = self
            .view
            .acker
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_ref()
        {
            acker.notify_fetch(self.fetch.to_offset);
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
    end_offset: u64,
}

impl DeltaBuffer {
    #[cfg(test)]
    fn new(offset: u64) -> Self {
        Self {
            start_offset: offset,
            end_offset: offset,
            ..Self::default()
        }
    }

    fn recovered(start_offset: u64, end_offset: u64, head: Vec<u8>, tail: Vec<u8>) -> Self {
        Self {
            head,
            tail: tail.into_iter().collect(),
            start_offset,
            end_offset,
        }
    }

    fn start_offset(&self) -> u64 {
        self.start_offset
    }

    fn end_offset(&self) -> u64 {
        self.end_offset
    }

    fn advance_to(&mut self, offset: u64) {
        self.end_offset = self.end_offset.max(offset);
    }

    fn push(&mut self, bytes: &[u8]) {
        let head_limit = max_head_bytes();
        let mut remaining = bytes;
        if self.head.len() < head_limit
            && self.start_offset + self.head.len() as u64 == self.end_offset
        {
            let take = (head_limit - self.head.len()).min(remaining.len());
            self.head.extend_from_slice(&remaining[..take]);
            remaining = &remaining[take..];
        }
        let tail_limit = max_tail_bytes();
        if tail_limit == 0 {
            self.tail.clear();
        } else if !remaining.is_empty() {
            if remaining.len() >= tail_limit {
                self.tail = remaining[remaining.len() - tail_limit..]
                    .iter()
                    .copied()
                    .collect();
            } else {
                let overflow = self
                    .tail
                    .len()
                    .saturating_add(remaining.len())
                    .saturating_sub(tail_limit);
                self.tail.drain(..overflow);
                self.tail.extend(remaining.iter().copied());
            }
        }
        self.end_offset += bytes.len() as u64;
    }

    fn discard_through(&mut self, offset: u64) {
        let offset = offset.clamp(self.start_offset, self.end_offset);
        let head_end = self.start_offset + self.head.len() as u64;
        let head_remove = offset
            .saturating_sub(self.start_offset)
            .min(self.head.len() as u64);
        self.head.drain(..head_remove as usize);
        let tail_start = self.end_offset - self.tail.len() as u64;
        let tail_remove = offset
            .saturating_sub(tail_start)
            .min(self.tail.len() as u64);
        self.tail.drain(..tail_remove as usize);
        self.start_offset = offset;
        if offset >= head_end && offset >= tail_start {
            let take = self.tail.len().min(max_head_bytes());
            self.head.extend(self.tail.drain(..take));
        }
    }

    fn render(&self, path: &str, max_output_tokens: Option<u32>) -> Rendered {
        let limit_tokens = u64::from(max_output_tokens.unwrap_or(DEFAULT_MAX_OUTPUT_TOKENS as u32))
            .min(limits::MAX_PREVIEW_TOKENS);
        let budget = (limit_tokens * BYTES_PER_TOKEN) as usize;
        if budget == 0 {
            return Rendered {
                text: String::new(),
                from_offset: self.start_offset,
                omitted: self.end_offset.saturating_sub(self.start_offset),
            };
        }
        let head_len = self.head.len().min(budget / 2);
        let tail_len = self.tail.len().min(budget - head_len);
        let total = (self.end_offset - self.start_offset) as usize;
        let retained = head_len + tail_len;
        let omitted = total.saturating_sub(retained);
        if omitted == 0 {
            let mut bytes = self.head.clone();
            bytes.extend(self.tail.iter().copied());
            return Rendered {
                text: String::from_utf8_lossy(&bytes).into_owned(),
                from_offset: self.start_offset,
                omitted: 0,
            };
        }
        let hole_from = self.start_offset + head_len as u64;
        let hole_to = self.end_offset - tail_len as u64;
        let mut text = String::from_utf8_lossy(&self.head[..head_len]).into_owned();
        text.push_str(&format!(
            "\n[... {omitted} bytes omitted (offsets {hole_from}..{hole_to}); full output: {} ...]\n",
            path
        ));
        let tail: Vec<u8> = self
            .tail
            .iter()
            .copied()
            .skip(self.tail.len() - tail_len)
            .collect();
        text.push_str(&String::from_utf8_lossy(&tail));
        Rendered {
            text,
            from_offset: self.start_offset,
            omitted: omitted as u64,
        }
    }
}

async fn recover_preview<F, Fut, E>(
    earliest_offset: u64,
    received_offset: u64,
    initial_delivered: Option<u64>,
    mut read: F,
) -> anyhow::Result<(u64, Vec<u8>, Vec<u8>, bool)>
where
    F: FnMut(u64, u64) -> Fut,
    Fut: std::future::Future<Output = Result<(u64, Vec<u8>), E>>,
    E: Into<anyhow::Error>,
{
    let Some(delivered) = initial_delivered else {
        return Ok((received_offset, Vec::new(), Vec::new(), false));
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
        return Ok((start, Vec::new(), Vec::new(), gap));
    }

    let head_limit = max_head_bytes() as u64;
    let tail_limit = max_tail_bytes() as u64;
    let mut cursor = start;
    let mut head = Vec::new();
    let mut found_gap = gap;
    let budget = if received_offset - start <= head_limit + tail_limit {
        head_limit + tail_limit
    } else {
        head_limit
    };
    while cursor < received_offset && (head.len() as u64) < budget {
        let (actual, bytes) = read(
            cursor,
            (budget - head.len() as u64).min(received_offset - cursor),
        )
        .await
        .map_err(Into::into)?;
        if actual < cursor {
            anyhow::bail!("transcript read returned bytes before its requested logical cursor");
        }
        found_gap |= actual > cursor;
        if head.is_empty() {
            start = actual;
        }
        let next = actual.saturating_add(bytes.len() as u64);
        if next <= cursor {
            break;
        }
        cursor = next;
        head.extend(bytes);
    }
    if cursor >= received_offset {
        return Ok((start, head, Vec::new(), found_gap));
    }
    let tail_start = received_offset.saturating_sub(tail_limit).max(cursor);
    let mut cursor = tail_start;
    let mut tail = Vec::new();
    while cursor < received_offset && (tail.len() as u64) < tail_limit {
        let (actual, bytes) = read(
            cursor,
            (tail_limit - tail.len() as u64).min(received_offset - cursor),
        )
        .await
        .map_err(Into::into)?;
        if actual < cursor {
            anyhow::bail!("transcript read returned bytes before the requested tail");
        }
        found_gap |= actual > cursor;
        let next = actual.saturating_add(bytes.len() as u64);
        if next <= cursor {
            break;
        }
        cursor = next;
        tail.extend(bytes);
    }
    Ok((start, head, tail, found_gap))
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
    store: Arc<TranscriptStore>,
    views: Mutex<HashMap<String, ExecRuntimeEntry>>,
}

struct ExecRuntimeEntry {
    ready: watch::Receiver<Option<Arc<ExecView>>>,
    task: tokio::task::JoinHandle<()>,
}

impl Drop for Inner {
    fn drop(&mut self) {
        for (_, entry) in self.views.get_mut().drain() {
            if let Some(view) = entry.ready.borrow().as_ref() {
                view.cancel();
            }
            entry.task.abort();
        }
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

impl ExecTranscripts {
    pub(crate) async fn open(config: TranscriptConfig) -> std::io::Result<Self> {
        let store = Arc::new(TranscriptStore::open(config).await?);
        Ok(Self {
            inner: Arc::new(Inner {
                store,
                views: Mutex::new(HashMap::new()),
            }),
        })
    }

    pub(crate) fn local_store(&self) -> Arc<TranscriptStore> {
        self.inner.store.clone()
    }

    pub(crate) async fn open_view(
        &self,
        public_session_id: &str,
        target: &str,
        session_command: &str,
        transcript: ViewTranscript,
        initial_delivered: Option<u64>,
    ) -> anyhow::Result<Arc<ExecView>> {
        let start = match &transcript {
            ViewTranscript::Local(store) => {
                let opened = store.open_session(public_session_id, "running").await?;
                let (delta_start, delta_head, delta_tail, gap) = recover_preview(
                    opened.earliest_offset,
                    opened.received_offset,
                    initial_delivered,
                    |offset, max_bytes| async move {
                        store
                            .read_chunk(public_session_id, offset, max_bytes as usize)
                            .await
                            .map(|chunk| (chunk.from_offset, chunk.bytes))
                    },
                )
                .await?;
                TranscriptStart {
                    path: opened.path.display().to_string(),
                    received: opened.received_offset,
                    total: opened.total_bytes,
                    earliest: opened.earliest_offset,
                    delta_start,
                    delta_head,
                    delta_tail,
                    gap,
                }
            }
            ViewTranscript::Remote(sink) => {
                let location = sink.open().await?;
                let (delta_start, delta_head, delta_tail, gap) = recover_preview(
                    location.earliest_offset,
                    location.received_offset,
                    initial_delivered,
                    |offset, max_bytes| async move {
                        sink.read(offset, max_bytes)
                            .await
                            .map(|(actual_offset, _, bytes)| (actual_offset, bytes))
                    },
                )
                .await?;
                TranscriptStart {
                    path: location.path,
                    received: location.received_offset,
                    total: location.total_bytes,
                    earliest: location.earliest_offset,
                    delta_start,
                    delta_head,
                    delta_tail,
                    gap,
                }
            }
        };
        let view = Arc::new(ExecView::new(
            public_session_id.to_string(),
            target.to_string(),
            session_command.to_string(),
            transcript,
            start,
            initial_delivered,
        ));
        Ok(view)
    }

    pub(crate) async fn view(&self, public_session_id: &str) -> Option<Arc<ExecView>> {
        let ready = self
            .inner
            .views
            .lock()
            .await
            .get(public_session_id)
            .map(|entry| entry.ready.clone())?;
        wait_for_runtime(ready).await
    }

    pub(crate) async fn wait_closed(&self, public_session_id: &str, timeout: Duration) -> bool {
        let Some(mut ready) = self
            .inner
            .views
            .lock()
            .await
            .get(public_session_id)
            .map(|entry| entry.ready.clone())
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
    ) -> Option<Arc<ExecView>>
    where
        F: std::future::Future<Output = Option<ExecRuntimeStart>> + Send + 'static,
    {
        let mut entries = self.inner.views.lock().await;
        let ready = if let Some(entry) = entries.get(public_session_id) {
            entry.ready.clone()
        } else {
            let (publish, ready) = watch::channel(None);
            let identity = ready.clone();
            let inner = Arc::downgrade(&self.inner);
            let session_id = public_session_id.to_string();
            let task = tokio::spawn(async move {
                let initialized = std::panic::AssertUnwindSafe(initialize)
                    .catch_unwind()
                    .await;
                if let Ok(Some(mut runtime)) = initialized {
                    publish.send_replace(Some(runtime.view.clone()));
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
                        if std::panic::AssertUnwindSafe(run_owned_runtime(runtime))
                            .catch_unwind()
                            .await
                            .is_ok()
                        {
                            break;
                        }
                        tracing::error!(
                            session_id,
                            "exec runtime panicked; restoring its owned session"
                        );
                        tokio::time::sleep(RELAY_MIN_BACKOFF).await;
                        runtime = recovery;
                    }
                } else if initialized.is_err() {
                    tracing::error!(
                        session_id,
                        "exec runtime initialization panicked; removing failed entry"
                    );
                }
                if let Some(inner) = inner.upgrade() {
                    let mut entries = inner.views.lock().await;
                    if entries
                        .get(&session_id)
                        .is_some_and(|entry| entry.ready.same_channel(&identity))
                    {
                        entries.remove(&session_id);
                    }
                }
            });
            entries.insert(
                public_session_id.to_string(),
                ExecRuntimeEntry {
                    ready: ready.clone(),
                    task,
                },
            );
            ready
        };
        drop(entries);
        wait_for_runtime(ready).await
    }

    #[cfg(test)]
    pub(crate) async fn remove(&self, public_session_id: &str) {
        if let Some(entry) = self.inner.views.lock().await.remove(public_session_id) {
            if let Some(view) = entry.ready.borrow().as_ref() {
                view.cancel();
            }
            entry.task.abort();
        }
    }
}

async fn wait_for_runtime(
    mut ready: watch::Receiver<Option<Arc<ExecView>>>,
) -> Option<Arc<ExecView>> {
    loop {
        if let Some(view) = ready.borrow().clone() {
            return Some(view);
        }
        if ready.changed().await.is_err() {
            return None;
        }
    }
}

async fn run_owned_runtime(runtime: ExecRuntimeStart) {
    let ExecRuntimeStart {
        view,
        backend,
        daemon_identity,
        daemon_session_id,
        stream,
        startup_cancel,
        sessions,
    } = runtime;
    let run = run_runtime(
        backend.clone(),
        view.clone(),
        daemon_identity.clone(),
        daemon_session_id.clone(),
        stream,
        sessions.clone(),
    );
    if let Some(cancel) = startup_cancel {
        tokio::select! {
            biased;
            _ = cancel.cancelled() => {
                *view.forced_terminal_reason.lock().unwrap_or_else(|p| p.into_inner()) = Some(TerminalReason::Abandoned);
                if let Err(error) = sessions.set_evicting(&view.public_session_id, true).await {
                    tracing::warn!(%error, session_id = %view.public_session_id, "failed to persist abandoned exec cleanup intent");
                }
                if let Some(backend) = backend {
                    retire_abandoned_session(&backend, &daemon_identity, &daemon_session_id).await;
                }
                loop {
                    match sessions.remove(&view.public_session_id).await {
                        Ok(()) => break,
                        Err(error) => {
                            tracing::warn!(%error, session_id = %view.public_session_id, "failed to remove abandoned exec mapping; retrying");
                            tokio::time::sleep(RELAY_MIN_BACKOFF).await;
                        }
                    }
                }
                view.close("abandoned").await;
            }
            _ = run => {}
        }
    } else {
        run.await;
    }
}

async fn run_runtime(
    backend: Option<TargetBackend>,
    view: Arc<ExecView>,
    daemon_identity: (String, String),
    daemon_session_id: String,
    stream: Option<ExecStream>,
    sessions: SessionStore,
) {
    if let Some(backend) = backend {
        if view
            .terminal_error
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .is_some()
        {
            retire_abandoned_session(&backend, &daemon_identity, &daemon_session_id).await;
            view.mark_retired();
        } else {
            let relay = relay_loop(
                backend.clone(),
                view.clone(),
                daemon_identity.clone(),
                daemon_session_id.clone(),
                stream,
                sessions.clone(),
            );
            tokio::pin!(relay);
            let close = async {
                view.close_requested.cancelled().await;
                loop {
                    if let Err(error) = sessions.set_evicting(&view.public_session_id, true).await {
                        tracing::warn!(%error, session_id = %view.public_session_id, "failed to persist exec retirement; retrying");
                        tokio::time::sleep(RELAY_MIN_BACKOFF).await;
                        continue;
                    }
                    let request = remote_exec_proto::wire_contract::ExecTerminateRequest {
                        daemon_session_id: daemon_session_id.to_string(),
                    };
                    let terminated = match bound_exec_link(&backend, &daemon_identity) {
                        Ok(link) => {
                            link.exec_terminate(&request, exec_request_timeout(&backend))
                                .await
                        }
                        Err(error) => Err(error),
                    };
                    match terminated {
                        Ok(_) => break,
                        Err(error) if is_unknown_session(&error) => break,
                        Err(error) => {
                            tracing::debug!(%error, session_id = %view.public_session_id, "exec retirement terminate failed; retrying");
                            tokio::time::sleep(RELAY_MIN_BACKOFF).await;
                        }
                    }
                }
            };
            let lost = async {
                let mut changes = view.progress.subscribe();
                while view.status() != ExecViewStatus::Lost
                    || view
                        .terminal_error
                        .lock()
                        .unwrap_or_else(|p| p.into_inner())
                        .is_some()
                {
                    if changes.changed().await.is_err() {
                        return;
                    }
                }
            };
            tokio::select! {
                _ = &mut relay => {},
                _ = close => relay.await,
                _ = lost => {
                    view.mark_retired();
                },
            }
        }
    } else {
        view.mark_retired();
    }
    if !view.retired.load(Ordering::Acquire) {
        return;
    }
    let mut changes = view.progress.subscribe();
    loop {
        if view.terminal_published.load(Ordering::Acquire) || view.is_closing() {
            if let Err(error) = sessions.remove(&view.public_session_id).await {
                tracing::warn!(%error, session_id = %view.public_session_id, "failed to remove retired exec mapping; retrying");
                tokio::time::sleep(RELAY_MIN_BACKOFF).await;
                continue;
            }
            return;
        }
        tokio::select! {
            _ = view.cancel.cancelled() => return,
            changed = changes.changed() => if changed.is_err() { return },
        }
    }
}

/// Select one verified transport and keep that exact connection for the RPC.
/// A replacement instance cannot inherit an old daemon-local session ID.
pub(crate) fn bound_exec_link(
    backend: &TargetBackend,
    identity: &(String, String),
) -> Result<Arc<crate::daemon_link::DaemonLink>, DaemonClientError> {
    let link = backend.daemon_link().ok_or_else(|| {
        DaemonClientError::Transport(anyhow::anyhow!("execution endpoint is reconnecting"))
    })?;
    let info = link.cached_info().ok_or_else(|| {
        DaemonClientError::Transport(anyhow::anyhow!(
            "execution endpoint identity is unavailable"
        ))
    })?;
    if info.daemon_id != identity.0 || info.daemon_instance_id != identity.1 {
        return Err(DaemonClientError::Rpc {
            error: remote_exec_proto::error::Error::new(
                RpcErrorCode::UnknownSession,
                "execution daemon instance changed",
            ),
        });
    }
    Ok(link)
}

async fn bound_exec_attach(
    backend: &TargetBackend,
    identity: &(String, String),
    attach: &ExecAttach,
) -> Result<Option<ExecStream>, DaemonClientError> {
    let link = bound_exec_link(backend, identity)?;
    if !link.supports_exec_stream() {
        return Ok(None);
    }
    tokio::time::timeout(exec_request_timeout(backend), link.attach_exec(attach))
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "exec attach initialization timed out"
            ))
        })?
        .map(Some)
}

pub(crate) fn exec_request_timeout(backend: &TargetBackend) -> Duration {
    backend.remote_client().map_or_else(
        || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
        crate::daemon_client::DaemonClient::request_timeout,
    )
}

/// Abandoning an unpublished creation explicitly discards its output. Cleanup
/// must work even when the transcript that caused setup to fail is unavailable.
pub(crate) async fn retire_abandoned_session(
    backend: &TargetBackend,
    identity: &(String, String),
    daemon_session_id: &str,
) {
    let mut backoff = RELAY_MIN_BACKOFF;
    loop {
        let request = remote_exec_proto::wire_contract::ExecTerminateRequest {
            daemon_session_id: daemon_session_id.to_string(),
        };
        let terminated = match bound_exec_link(backend, identity) {
            Ok(link) => {
                link.exec_terminate(&request, exec_request_timeout(backend))
                    .await
            }
            Err(error) => Err(error),
        };
        match terminated {
            Err(error) if is_unknown_session(&error) => return,
            Ok(_) => {
                let attach = ExecAttach {
                    daemon_session_id: daemon_session_id.to_string(),
                    from_offset: 0,
                };
                let attached = bound_exec_attach(backend, identity, &attach).await;
                match attached {
                    Err(error) if is_unknown_session(&error) => return,
                    Ok(Some(mut stream)) => {
                        let mut offset = 0;
                        while let Some(event) = stream.recv().await {
                            match event {
                                SessionEvent::Error(_) => break,
                                SessionEvent::ReplayInfo(_) => {}
                                SessionEvent::Output { text, .. } => offset += text.len() as u64,
                                SessionEvent::Gap { to_offset, .. } => {
                                    offset = offset.max(to_offset)
                                }
                                SessionEvent::Exit { .. } => {
                                    if stream.acknowledge_terminal(offset).await {
                                        return;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                    Ok(None) => return,
                    Err(error) => {
                        tracing::debug!(%error, daemon_session_id, "abandoned exec attach failed; retrying")
                    }
                }
            }
            Err(error) => {
                tracing::debug!(%error, daemon_session_id, "abandoned exec terminate failed; retrying")
            }
        }
        tokio::time::sleep(backoff).await;
        backoff = (backoff * 2).min(RELAY_MAX_BACKOFF);
    }
}

async fn relay_loop(
    backend: TargetBackend,
    view: Arc<ExecView>,
    daemon_identity: (String, String),
    daemon_session_id: String,
    mut stream: Option<ExecStream>,
    sessions: SessionStore,
) {
    loop {
        if let Some(attached) = stream.take() {
            view.set_acker(attached.acker());
            match relay_stream(&view, attached, &sessions).await {
                StreamEnd::Exit => return,
                StreamEnd::CaptureFailed => {
                    retire_abandoned_session(&backend, &daemon_identity, &daemon_session_id).await;
                    view.mark_retired();
                    return;
                }
                StreamEnd::Closed => {
                    tracing::debug!(
                        session_id = %view.public_session_id,
                        "exec relay stream closed; reattaching"
                    );
                }
            }
        }
        if view.cancel.is_cancelled() && view.status() != ExecViewStatus::Exited {
            return;
        }
        let mut backoff = RELAY_MIN_BACKOFF;
        loop {
            let attach = ExecAttach {
                daemon_session_id: daemon_session_id.clone(),
                from_offset: view.received(),
            };
            let attached = bound_exec_attach(&backend, &daemon_identity, &attach).await;
            match attached {
                Ok(Some(next)) => {
                    tracing::debug!(
                        session_id = %view.public_session_id,
                        from_offset = attach.from_offset,
                        "exec relay reattached"
                    );
                    stream = Some(next);
                    break;
                }
                Ok(None) => {
                    tracing::debug!(
                        session_id = %view.public_session_id,
                        "exec relay attach unsupported"
                    );
                    view.mark_lost().await;
                    let _ = sessions.mark_finished(&view.public_session_id).await;
                    view.mark_retired();
                    view.close("lost").await;
                    return;
                }
                Err(error) if is_unknown_session(&error) => {
                    tracing::debug!(
                        %error,
                        session_id = %view.public_session_id,
                        "exec relay session is gone"
                    );
                    // An interrupted terminal handshake may have retired the
                    // daemon slot before its confirmation reached the broker.
                    if view.status() != ExecViewStatus::Exited {
                        view.mark_lost().await;
                        view.close("lost").await;
                        let _ = sessions.mark_finished(&view.public_session_id).await;
                    }
                    view.mark_retired();
                    return;
                }
                Err(error) => {
                    tracing::debug!(
                        %error,
                        target = %view.target,
                        session_id = %view.public_session_id,
                        "exec relay reattach failed"
                    );
                    if view.status() == ExecViewStatus::Exited {
                        // Fetching terminal output may remove its public
                        // mapping before the daemon receives terminal ACK.
                        tokio::time::sleep(backoff).await;
                    } else {
                        tokio::select! {
                            _ = view.cancel.cancelled() => return,
                            _ = tokio::time::sleep(backoff) => {}
                        }
                    }
                    backoff = (backoff * 2).min(RELAY_MAX_BACKOFF);
                }
            }
        }
    }
}

fn is_unknown_session(error: &DaemonClientError) -> bool {
    error.is_rpc_error_code(RpcErrorCode::UnknownSession)
}

enum StreamEnd {
    Exit,
    CaptureFailed,
    Closed,
}

async fn relay_stream(
    view: &ExecView,
    mut stream: ExecStream,
    sessions: &SessionStore,
) -> StreamEnd {
    loop {
        match stream.recv().await {
            Some(SessionEvent::Error(error)) => {
                if let Err(persist) = sessions
                    .mark_capture_failed(&view.public_session_id, error.clone())
                    .await
                {
                    tracing::error!(%persist, session_id = %view.public_session_id, "failed to preserve exec capture failure");
                    return StreamEnd::Closed;
                }
                view.mark_capture_failed(error).await;
                return StreamEnd::CaptureFailed;
            }
            Some(SessionEvent::ReplayInfo(snapshot)) => view.observe_replay(&snapshot).await,
            Some(SessionEvent::Output { text, .. }) => {
                if let Err(error) = view.append(&text).await {
                    tracing::error!(
                        %error,
                        session_id = %view.public_session_id,
                        "failed to append exec transcript output"
                    );
                    return StreamEnd::Closed;
                }
                stream.acknowledge(view.received()).await;
            }
            Some(SessionEvent::Gap {
                from_offset,
                to_offset,
            }) => {
                if let Err(error) = view.record_gap(from_offset, to_offset).await {
                    tracing::error!(%error, session_id = %view.public_session_id, "failed to preserve exec transcript gap");
                    return StreamEnd::Closed;
                }
                stream.acknowledge(view.received()).await;
            }
            Some(SessionEvent::Exit { exit, wall_time_ms }) => {
                let terminal = ExecExit {
                    code: exit.code().unwrap_or(0),
                    signal: match exit {
                        SessionExit::Signaled(signal) => Some(signal),
                        SessionExit::Exited(_) | SessionExit::Unknown => None,
                    },
                    wall_time_ms,
                };
                if let Err(error) = sessions
                    .mark_exited(&view.public_session_id, terminal)
                    .await
                {
                    tracing::warn!(%error, session_id = %view.public_session_id, "failed to persist exec completion");
                    return StreamEnd::Closed;
                }
                // Publishing completion can wake a caller that removes the
                // mapping, so save its terminal event before making it visible.
                view.finish(exit, wall_time_ms).await;
                view.close("exited").await;
                if stream.acknowledge_terminal(view.received()).await {
                    view.mark_retired();
                    return StreamEnd::Exit;
                }
                return StreamEnd::Closed;
            }
            None => return StreamEnd::Closed,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{
        DeltaBuffer, ExecFetch, ExecTranscripts, ExecView, ExecViewStatus, ViewTranscript,
    };
    use remote_exec_host::exec::session::SessionExit;
    use remote_exec_host::exec::transcript_store::TranscriptConfig;
    use std::time::Duration;

    fn config(root: &std::path::Path) -> TranscriptConfig {
        TranscriptConfig {
            dir: root.to_path_buf(),
            per_session_bytes: 4096,
            max_entries: 4,
            total_bytes: 16384,
            ttl: Duration::from_secs(3600),
        }
    }

    async fn view(root: &std::path::Path) -> (ExecTranscripts, ArcView) {
        let transcripts = ExecTranscripts::open(config(root)).await.unwrap();
        let view = transcripts
            .open_view(
                "sess_1",
                "builder-a",
                "echo hi",
                ViewTranscript::Local(transcripts.local_store()),
                None,
            )
            .await
            .unwrap();
        (transcripts, view)
    }

    type ArcView = std::sync::Arc<ExecView>;

    #[test]
    fn delta_buffer_renders_head_and_tail_with_offsets() {
        let mut buffer = DeltaBuffer::new(10);
        buffer.push(b"0123456789");
        buffer.push(&vec![b'x'; 3 * 1024 * 1024]);
        buffer.push(b"abcdefghij");
        let rendered = buffer.render("/tmp/out.log", Some(10));
        assert!(rendered.text.contains("bytes omitted (offsets"));
        assert!(rendered.text.contains("full output: /tmp/out.log"));
        assert!(rendered.text.starts_with("0123456789"));
        assert!(rendered.text.ends_with("abcdefghij"));
        assert!(rendered.omitted > 0);
        assert_eq!(rendered.from_offset, 10);
    }

    #[test]
    fn delta_buffer_renders_the_whole_delta_when_it_fits() {
        let mut buffer = DeltaBuffer::new(4);
        buffer.push(b"hello");
        let rendered = buffer.render("/tmp/out.log", Some(10));
        assert_eq!(rendered.text, "hello");
        assert_eq!(rendered.omitted, 0);
        assert_eq!(rendered.from_offset, 4);
    }

    #[tokio::test]
    async fn fetch_advances_delivery_and_resets_the_delta() {
        let root = tempfile::tempdir().unwrap();
        let (transcripts, view) = view(root.path()).await;
        view.record_output("hello ");
        view.record_output("world");
        let fetch: ExecFetch = view.fetch(Some(100)).await;
        assert_eq!(fetch.text, "hello world");
        assert_eq!(fetch.from_offset, 0);
        assert_eq!(fetch.to_offset, 11);
        assert_eq!(fetch.delta_token_count, 3);
        assert!(fetch.running);

        let second = view.fetch(Some(100)).await;
        assert!(second.text.is_empty());
        assert_eq!(second.from_offset, 11);
        assert_eq!(second.to_offset, 11);

        assert_eq!(view.received(), 11);
        let _ = transcripts;
    }

    #[tokio::test]
    async fn failed_cursor_persist_keeps_the_delta_available() {
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.record_output("retry me");

        let failed = view
            .fetch_and_persist(Some(100), |_| async {
                Err(anyhow::anyhow!("store unavailable"))
            })
            .await;
        assert!(failed.is_err());

        let fetch = view.fetch(Some(100)).await;
        assert_eq!(fetch.text, "retry me");
        assert_eq!(fetch.to_offset, 8);
    }

    #[tokio::test]
    async fn abandoned_tool_result_does_not_consume_output_or_gap() {
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.append("retry me").await.unwrap();
        view.record_gap(8, 9).await.unwrap();

        let offered = view
            .prepare_fetch(Some(100), crate::session_store::SessionStore::default())
            .await;
        assert!(offered.fetch().text.starts_with("retry me"));
        assert!(offered.fetch().gap);
        drop(offered);
        assert_eq!(view.delivered(), 0);

        let retry = view
            .prepare_fetch(Some(100), crate::session_store::SessionStore::default())
            .await;
        assert!(retry.fetch().text.starts_with("retry me"));
        assert!(retry.fetch().gap);
        retry.accept();
        assert_eq!(view.delivered(), 9);
    }

    #[tokio::test]
    async fn published_snapshot_preserves_output_and_gaps_arriving_during_handoff() {
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.append("first").await.unwrap();
        view.record_gap(5, 6).await.unwrap();
        let offered = view
            .prepare_fetch(Some(100), crate::session_store::SessionStore::default())
            .await;
        assert_eq!(offered.fetch().to_offset, 6);

        view.append(" second").await.unwrap();
        view.record_gap(13, 14).await.unwrap();
        offered.accept();
        assert_eq!(view.delivered(), 6);

        let next = view
            .prepare_fetch(Some(100), crate::session_store::SessionStore::default())
            .await;
        assert!(next.fetch().text.contains(" second"));
        assert_eq!(next.fetch().from_offset, 6);
        assert_eq!(next.fetch().to_offset, 14);
        assert!(next.fetch().gap);
        next.accept();
    }

    #[tokio::test]
    async fn consuming_fetches_serialize_without_blocking_capture() {
        use futures_util::FutureExt;
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.append("first").await.unwrap();
        let sessions = crate::session_store::SessionStore::default();
        let first = view.prepare_fetch(Some(100), sessions.clone()).await;
        let second = view.prepare_fetch(Some(100), sessions);
        tokio::pin!(second);
        assert!(second.as_mut().now_or_never().is_none());
        view.append(" second").await.unwrap();
        drop(first);
        let second = second.await;
        assert_eq!(second.fetch().text, "first second");
    }

    #[tokio::test]
    async fn cancelled_resume_waiter_keeps_one_runtime_initialization_owner() {
        use super::ExecRuntimeStart;
        use std::sync::Arc;
        use std::sync::atomic::{AtomicUsize, Ordering};

        let root = tempfile::tempdir().unwrap();
        let (transcripts, view) = view(root.path()).await;
        view.finish(SessionExit::Exited(0), 1).await;
        let sessions = crate::session_store::SessionStore::default();
        let initialized = Arc::new(AtomicUsize::new(0));
        let (began, started) = tokio::sync::oneshot::channel();
        let (release, released) = tokio::sync::oneshot::channel();
        let first = tokio::spawn({
            let transcripts = transcripts.clone();
            let view = view.clone();
            let initialized = initialized.clone();
            async move {
                transcripts
                    .get_or_start("sess_owned", async move {
                        initialized.fetch_add(1, Ordering::AcqRel);
                        let _ = began.send(());
                        let _ = released.await;
                        Some(ExecRuntimeStart {
                            view,
                            backend: None,
                            daemon_identity: (String::new(), String::new()),
                            daemon_session_id: "unused".to_string(),
                            stream: None,
                            startup_cancel: None,
                            sessions,
                        })
                    })
                    .await
            }
        });
        started.await.unwrap();
        first.abort();
        assert!(matches!(first.await, Err(error) if error.is_cancelled()));
        let second = tokio::spawn({
            let transcripts = transcripts.clone();
            async move {
                transcripts
                    .get_or_start("sess_owned", async { panic!("duplicate initialization") })
                    .await
            }
        });
        release.send(()).unwrap();
        let restored = second.await.unwrap().unwrap();
        assert!(Arc::ptr_eq(&restored, &view));
        assert_eq!(initialized.load(Ordering::Acquire), 1);
        transcripts.remove("sess_owned").await;
    }

    #[tokio::test]
    async fn recovered_transcript_delta_uses_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let transcripts = ExecTranscripts::open(config(root.path())).await.unwrap();
        let store = transcripts.local_store();
        store.open_session("sess_recover", "running").await.unwrap();
        store
            .append("sess_recover", 0, b"first second")
            .await
            .unwrap();

        let view = transcripts
            .open_view(
                "sess_recover",
                "builder-a",
                "echo hi",
                ViewTranscript::Local(store),
                Some(5),
            )
            .await
            .unwrap();
        let fetch = view.fetch(Some(100)).await;
        assert_eq!(fetch.text, " second");
        assert_eq!(fetch.from_offset, 5);
        assert_eq!(fetch.to_offset, 12);
    }

    #[tokio::test]
    async fn gap_capture_advances_absolute_cursor_and_does_not_duplicate_tail() {
        let root = tempfile::tempdir().unwrap();
        let (transcripts, view) = view(root.path()).await;
        view.append("pre").await.unwrap();
        view.record_gap(3, 100).await.unwrap();
        assert_eq!(view.received(), 100);
        view.append("END").await.unwrap();
        assert_eq!(view.received(), 103);
        let fetch = view.fetch(Some(100)).await;
        assert_eq!((fetch.to_offset, fetch.total_bytes), (103, 103));
        assert!(fetch.gap);
        assert!(fetch.text.starts_with("pre") && fetch.text.ends_with("END"));
        assert_eq!(
            tokio::fs::read(transcripts.local_store().entries().await[0].path.clone())
                .await
                .unwrap(),
            b"preEND"
        );
        view.close("exited").await;
        let resumed = transcripts
            .open_view(
                &view.public_session_id,
                "builder-a",
                "echo hi",
                ViewTranscript::Local(transcripts.local_store()),
                Some(0),
            )
            .await
            .unwrap();
        let recovered = resumed.fetch(Some(100)).await;
        assert!(
            recovered.text.contains("pre") && recovered.text.contains("END"),
            "{}",
            recovered.text
        );
        assert_eq!(recovered.to_offset, 103);
        assert_eq!(
            transcripts
                .local_store()
                .read_chunk(&view.public_session_id, 3, 100)
                .await
                .unwrap()
                .bytes,
            b"END"
        );
    }

    #[tokio::test]
    async fn fetch_reports_a_gap_once() {
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.record_gap(0, 4).await.unwrap();
        let fetch = view.fetch(Some(100)).await;
        assert!(fetch.gap);
        assert_eq!(fetch.earliest_offset, 4);
        let next = view.fetch(Some(100)).await;
        assert!(!next.gap);
    }

    #[tokio::test]
    async fn replay_info_ahead_of_received_bytes_is_a_gap() {
        let root = tempfile::tempdir().unwrap();
        let (_transcripts, view) = view(root.path()).await;
        view.observe_replay(&remote_exec_host::exec::session::ReplaySnapshot {
            earliest_offset: 10,
            total_bytes: 10,
            gaps: Vec::new(),
        })
        .await;
        let fetch = view.fetch(Some(100)).await;
        assert!(fetch.gap);
        assert_eq!(fetch.earliest_offset, 10);
        assert_eq!(fetch.total_bytes, 10);
    }

    #[tokio::test]
    async fn exit_status_is_reported_by_fetches() {
        let root = tempfile::tempdir().unwrap();
        let (transcripts, view) = view(root.path()).await;
        view.record_output("done");
        view.finish(SessionExit::Exited(7), 1200).await;
        let fetch = view.fetch(Some(100)).await;
        assert_eq!(fetch.status, ExecViewStatus::Exited);
        assert_eq!(fetch.exit_code, Some(7));
        assert!(!fetch.running);
        assert_eq!(fetch.wall_time_seconds, 1.2);
        let _ = transcripts;
    }
}
