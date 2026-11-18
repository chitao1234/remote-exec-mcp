//! Continuous session output capture.
//!
//! One pump task per session drains the child output into a bounded replay log
//! whether or not a consumer is attached. Readers tail the log by absolute
//! offset, so a slow or absent consumer never blocks the child.

#[cfg(not(any(unix, windows)))]
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    CaptureFailure, ProcessExit, SourceOutcome, SourceTerminal,
};
use tokio::sync::{Mutex, mpsc::Receiver, watch};
use tokio_util::sync::CancellationToken;

use crate::exec::canonical::TextSanitizer;
use crate::exec::replay_log::{ReplayLog, ReplayRead};

use super::pty_filter::TerminalOutputState;

pub(crate) const CAPTURE_QUEUE_CHUNKS: usize = 16;
pub(super) const READ_CHUNK_BYTES: usize = 256 * 1024;
const CAPTURE_BATCH_BYTES: usize = 256 * 1024;

pub(crate) const STDIN_CLOSED_MESSAGE: &str =
    "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open";

/// Write side of a session. Shared by stdin writes and filter replies.
#[derive(Clone)]
pub(crate) enum SessionWriter {
    #[cfg(unix)]
    UnixPty(
        Arc<tokio::io::unix::AsyncFd<std::os::fd::OwnedFd>>,
        Arc<Mutex<()>>,
    ),
    #[cfg(not(any(unix, windows)))]
    Pty(Arc<StdMutex<Box<dyn Write + Send>>>, Arc<Mutex<()>>),
    #[cfg(windows)]
    WindowsPty(Arc<super::reader::InputWriter>),
    Closed,
}

impl SessionWriter {
    pub(crate) async fn acquire(
        &self,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> anyhow::Result<tokio::sync::OwnedMutexGuard<()>> {
        let serial = match self {
            #[cfg(unix)]
            Self::UnixPty(_, serial) => serial.clone(),
            #[cfg(windows)]
            Self::WindowsPty(writer) => writer.serial(),
            #[cfg(not(any(unix, windows)))]
            Self::Pty(_, serial) => serial.clone(),
            Self::Closed => anyhow::bail!(STDIN_CLOSED_MESSAGE),
        };
        tokio::select! {
            biased;
            _ = output.control_cancelled() => anyhow::bail!("session is stopping"),
            result = tokio::time::timeout_at(deadline, serial.lock_owned()) => {
                result.map_err(|_| anyhow::anyhow!("session stdin write timed out"))
            }
        }
    }

    pub(crate) async fn write(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> anyhow::Result<()> {
        if chars.is_empty() {
            return Ok(());
        }
        let _serial = self.acquire(deadline, output).await?;
        self.write_unserialized(chars, deadline, output).await
    }

    /// The finite input owner holds acquire() across all of its data blocks.
    pub(crate) async fn write_unserialized(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> anyhow::Result<()> {
        #[cfg(unix)]
        {
            use std::os::fd::AsRawFd;
            match self {
                Self::UnixPty(fd, _) => {
                    let work = async {
                        let mut bytes = chars.as_bytes();
                        while !bytes.is_empty() {
                            let mut ready = fd.writable().await?;
                            match ready.try_io(|fd| {
                                let written = unsafe {
                                    nix::libc::write(
                                        fd.get_ref().as_raw_fd(),
                                        bytes.as_ptr().cast(),
                                        bytes.len(),
                                    )
                                };
                                match written.cmp(&0) {
                                    std::cmp::Ordering::Less => {
                                        Err(std::io::Error::last_os_error())
                                    }
                                    std::cmp::Ordering::Equal => Err(std::io::Error::new(
                                        std::io::ErrorKind::WriteZero,
                                        "session stdin closed",
                                    )),
                                    std::cmp::Ordering::Greater => Ok(written as usize),
                                }
                            }) {
                                Ok(result) => bytes = &bytes[result?..],
                                Err(_) => continue,
                            }
                        }
                        anyhow::Ok(())
                    };
                    tokio::select! {
                        biased;
                        _ = output.control_cancelled() => anyhow::bail!("session is stopping"),
                        result = tokio::time::timeout_at(deadline, work) => match result {
                            Ok(result) => result,
                            Err(_) => anyhow::bail!("session stdin write timed out"),
                        }
                    }
                }
                Self::Closed => anyhow::bail!(STDIN_CLOSED_MESSAGE),
            }
        }
        #[cfg(windows)]
        {
            match self {
                Self::WindowsPty(writer) => {
                    let result = writer
                        .write_unserialized(
                            chars.as_bytes(),
                            &output.inner.control_cancel,
                            deadline,
                        )
                        .await;
                    if result.as_ref().is_err_and(|error| {
                        matches!(
                            error.kind(),
                            std::io::ErrorKind::Interrupted | std::io::ErrorKind::TimedOut
                        )
                    }) {
                        output.stop_process().await?;
                    }
                    result.map_err(Into::into)
                }
                Self::Closed => anyhow::bail!(STDIN_CLOSED_MESSAGE),
            }
        }
        #[cfg(not(any(unix, windows)))]
        {
            if matches!(self, Self::Closed) {
                anyhow::bail!(STDIN_CLOSED_MESSAGE);
            }
            let writer = self.clone();
            let text = chars.to_string();
            let (done, result) = tokio::sync::oneshot::channel();
            let worker = spawn_capture_worker("remote-exec-stdin", move || {
                let result = match writer {
                    Self::Pty(writer, _) => writer
                        .lock()
                        .map_err(|_| anyhow::anyhow!("session stdin mutex poisoned"))
                        .and_then(|mut writer| {
                            writer.write_all(text.as_bytes())?;
                            writer.flush()?;
                            Ok(())
                        }),
                    Self::Closed => unreachable!(),
                };
                let _ = done.send(result);
            })?;
            output.inner.workers.lock().await.push(worker);
            tokio::pin!(result);
            let interrupted = tokio::select! {
                biased;
                _ = output.control_cancelled() => "session is stopping",
                _ = tokio::time::sleep_until(deadline) => "session stdin write timed out",
                result = &mut result => return result.map_err(|_| anyhow::anyhow!("stdin worker ended without result"))?,
            };
            // A synchronous Windows write is interrupted by terminating its own
            // process/pipe, then its actual worker is joined before returning.
            output.stop_process().await?;
            let _ = result.await;
            anyhow::bail!(interrupted)
        }
    }
}

/// How the child process ended.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionExit {
    /// The process exited with this code.
    Exited(i32),
    /// The process was terminated by this signal.
    Signaled(i32),
    /// The exit status could not be determined.
    Unknown,
}

impl SessionExit {
    pub fn code(self) -> Option<i32> {
        match self {
            Self::Exited(code) => Some(code),
            Self::Signaled(_) | Self::Unknown => None,
        }
    }
}

fn process_exit(exit: SessionExit) -> Option<ProcessExit> {
    match exit {
        SessionExit::Exited(code) => Some(ProcessExit::Code(code)),
        SessionExit::Signaled(signal) => Some(ProcessExit::Signal(signal)),
        SessionExit::Unknown => None,
    }
}

/// Point-in-time capture state. Cheap to clone so callers never hold the log
/// lock just to inspect offsets.
#[derive(Debug, Clone, PartialEq)]
pub struct OutputState {
    pub total_bytes: u64,
    pub earliest_offset: u64,
    /// `None` while the session is still running.
    pub terminal: Option<SourceTerminal>,
}

impl OutputState {
    pub fn finished(&self) -> bool {
        self.terminal.is_some()
    }

    pub fn exit_code(&self) -> Option<i32> {
        match &self.terminal.as_ref()?.outcome {
            SourceOutcome::Exited(ProcessExit::Code(code)) => Some(*code),
            _ => None,
        }
    }
}

/// Replay window state for an attaching consumer.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReplaySnapshot {
    pub earliest_offset: u64,
    pub total_bytes: u64,
}

/// Session output capture shared by the pump, sessions, and consumers.
#[derive(Clone)]
pub struct SessionOutput {
    inner: Arc<Inner>,
}

struct Inner {
    state: watch::Sender<OutputState>,
    exit: watch::Sender<Option<SessionExit>>,
    replay: Mutex<ReplayLog>,
    session_dir: PathBuf,
    started_at: Instant,
    attachments: AtomicUsize,
    creation_interests: AtomicUsize,
    discard_requested: AtomicBool,
    cancel: CancellationToken,
    control_cancel: CancellationToken,
    reader_cancel: StdMutex<Option<Box<dyn Fn() + Send + Sync>>>,
    stopper: StdMutex<Option<super::child::SessionStopper>>,
    stop_job: Mutex<Option<StopJob>>,
    pump: Mutex<Option<tokio::task::JoinHandle<()>>>,
    workers: Mutex<Vec<CaptureWorker>>,
    capture_failure: tokio::sync::mpsc::Sender<DomainError>,
}

/// Keeps a session's replay log alive while a consumer tails it.
pub struct SessionAttachment {
    inner: Arc<Inner>,
}

/// The Start owner holds this resource until takeover ACK0 or real cleanup.
/// Capacity admission cannot select a session still owned by its creator.
pub struct SessionCreationInterest {
    inner: Arc<Inner>,
}

impl Drop for SessionCreationInterest {
    fn drop(&mut self) {
        self.inner.creation_interests.fetch_sub(1, Ordering::AcqRel);
        self.inner.state.send_modify(|_| {});
    }
}

struct StopJob {
    worker: Option<CaptureWorker>,
    outcome: watch::Receiver<Option<Result<(), String>>>,
}

/// Physical work stays with the source until its actual completion. A cancelled
/// cleanup waiter leaves its join handle in this owner rather than detaching it.
pub(crate) enum CaptureWorker {
    #[cfg(any(unix, windows))]
    Task(tokio::task::JoinHandle<()>),
    #[cfg(not(unix))]
    Thread {
        thread: Option<std::thread::JoinHandle<()>>,
        done: CancellationToken,
    },
}

impl CaptureWorker {
    pub(super) async fn join(&mut self) {
        match self {
            #[cfg(any(unix, windows))]
            Self::Task(task) => {
                let _ = task.await;
            }
            #[cfg(not(unix))]
            Self::Thread { thread, done } => {
                done.cancelled().await;
                if let Some(thread) = thread.take() {
                    let _ = thread.join();
                }
            }
        }
    }
}

#[cfg(any(unix, windows))]
pub(crate) fn spawn_capture_task(
    work: impl std::future::Future<Output = ()> + Send + 'static,
) -> CaptureWorker {
    CaptureWorker::Task(tokio::spawn(work))
}

#[cfg(not(unix))]
pub(crate) fn spawn_capture_worker(
    name: &str,
    work: impl FnOnce() + Send + 'static,
) -> std::io::Result<CaptureWorker> {
    let done = CancellationToken::new();
    let complete = done.clone().drop_guard();
    let thread = std::thread::Builder::new()
        .name(name.to_string())
        .spawn(move || {
            let _complete = complete;
            work();
        })?;
    Ok(CaptureWorker::Thread {
        thread: Some(thread),
        done,
    })
}

impl SessionOutput {
    fn open(
        replay: ReplayLog,
        pid: Option<u32>,
        capture_failure: tokio::sync::mpsc::Sender<DomainError>,
    ) -> Self {
        let initial = OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            terminal: None,
        };
        let session_dir = replay.session_dir().to_path_buf();
        let (state, _) = watch::channel(initial);
        let (exit, _) = watch::channel(None);
        let mut workers = Vec::new();
        #[cfg(unix)]
        if let Some(pid) = pid {
            if let Some(worker) = spawn_exit_waiter(pid, exit.clone()) {
                workers.push(worker);
            }
        }
        #[cfg(windows)]
        if let Some(pid) = pid {
            if let Some(worker) = spawn_windows_exit_waiter(pid, exit.clone()) {
                workers.push(worker);
            }
        }
        #[cfg(not(any(unix, windows)))]
        let _ = pid;
        Self {
            inner: Arc::new(Inner {
                state,
                exit,
                replay: Mutex::new(replay),
                session_dir,
                started_at: Instant::now(),
                attachments: AtomicUsize::new(0),
                creation_interests: AtomicUsize::new(0),
                discard_requested: AtomicBool::new(false),
                cancel: CancellationToken::new(),
                control_cancel: CancellationToken::new(),
                reader_cancel: StdMutex::new(None),
                stopper: std::sync::Mutex::new(None),
                stop_job: Mutex::new(None),
                pump: Mutex::new(None),
                workers: Mutex::new(workers),
                capture_failure,
            }),
        }
    }

    pub(super) fn set_stopper(&self, stopper: super::child::SessionStopper) {
        *self.inner.stopper.lock().unwrap_or_else(|p| p.into_inner()) = Some(stopper);
    }

    pub fn request_stop(&self) {
        self.inner.control_cancel.cancel();
    }
    pub async fn control_cancelled(&self) {
        self.inner.control_cancel.cancelled().await;
    }
    pub(crate) fn control_is_closed(&self) -> bool {
        self.inner.control_cancel.is_cancelled()
    }

    pub async fn stop_process(&self) -> anyhow::Result<()> {
        self.request_stop();
        let mut job = self.inner.stop_job.lock().await;
        if job.is_none() {
            if self.state().finished()
                && self
                    .exit_status()
                    .is_some_and(|exit| exit != SessionExit::Unknown)
            {
                return Ok(());
            }
            let stopper = self
                .inner
                .stopper
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .clone();
            let Some(stopper) = stopper else {
                return Ok(());
            };
            let (outcome, result) = watch::channel(None);
            #[cfg(unix)]
            let worker = spawn_capture_task(async move {
                outcome.send_replace(Some(
                    stopper.stop().await.map_err(|error| error.to_string()),
                ));
            });
            #[cfg(not(unix))]
            let worker = spawn_capture_worker("remote-exec-stop", move || {
                outcome.send_replace(Some(stopper.stop().map_err(|error| error.to_string())));
            })?;
            *job = Some(StopJob {
                worker: Some(worker),
                outcome: result,
            });
        }
        let current = job.as_mut().expect("accepted stop job");
        let outcome = loop {
            if let Some(outcome) = current.outcome.borrow().clone() {
                break outcome;
            }
            current
                .outcome
                .changed()
                .await
                .map_err(|_| anyhow::anyhow!("session stop worker ended without a result"))?;
        };
        if let Some(worker) = current.worker.as_mut() {
            worker.join().await;
        }
        current.worker = None;
        match outcome {
            Ok(()) => Ok(()),
            Err(error) => {
                job.take();
                Err(anyhow::anyhow!(error))
            }
        }
    }

    pub(crate) fn add_worker(&self, worker: CaptureWorker) {
        // Installed immediately after spawn, before the session is published.
        self.inner
            .workers
            .try_lock()
            .expect("unpublished capture workers")
            .push(worker);
    }

    pub(crate) fn set_reader_cancel(&self, cancel: impl Fn() + Send + Sync + 'static) {
        let mut wake = self
            .inner
            .reader_cancel
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        assert!(
            wake.is_none(),
            "one physical output reader per source session"
        );
        if self.inner.cancel.is_cancelled() {
            cancel();
        }
        *wake = Some(Box::new(cancel));
    }

    pub fn cancel_capture(&self) {
        self.request_stop();
        self.inner.discard_requested.store(true, Ordering::SeqCst);
        self.inner.cancel.cancel();
        if let Some(wake) = self
            .inner
            .reader_cancel
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_ref()
        {
            wake();
        }
        self.inner.state.send_modify(|_| {});
    }

    pub async fn cancelled(&self) {
        self.inner.cancel.cancelled().await;
    }

    pub(super) fn cancellation(&self) -> CancellationToken {
        self.inner.cancel.clone()
    }

    /// Preserve join handles in the session while waiting, so cancelling a
    /// cleanup waiter never detaches the physical reader or exit waiter.
    pub async fn join_capture(&self) {
        let mut pump = self.inner.pump.lock().await;
        if let Some(task) = pump.as_mut() {
            let _ = task.await;
        }
        pump.take();
        drop(pump);
        self.join_workers().await;
    }

    async fn join_workers(&self) {
        let mut workers = self.inner.workers.lock().await;
        for worker in workers.iter_mut() {
            worker.join().await;
        }
        workers.clear();
    }

    pub async fn wait_detached(&self) {
        let mut changes = self.subscribe();
        while self.attachment_count() != 0 {
            if changes.changed().await.is_err() {
                break;
            }
        }
    }

    pub(crate) fn same_capture(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.inner, &other.inner)
    }

    pub fn state(&self) -> OutputState {
        self.inner.state.borrow().clone()
    }

    pub(crate) fn creation_interest(&self) -> SessionCreationInterest {
        self.inner.creation_interests.fetch_add(1, Ordering::AcqRel);
        SessionCreationInterest {
            inner: self.inner.clone(),
        }
    }

    pub(crate) fn has_creation_interest(&self) -> bool {
        self.inner.creation_interests.load(Ordering::Acquire) != 0
    }

    pub fn capture_error(&self) -> Option<DomainError> {
        match self.state().terminal?.outcome {
            SourceOutcome::CaptureFailed(failure) => Some(DomainError::from_wire(&failure.error)),
            _ => None,
        }
    }

    pub(super) async fn report_capture_failure(
        &self,
        code: RpcErrorCode,
        message: impl Into<String>,
    ) -> DomainError {
        let error = DomainError::internal(code, message).with_operation("exec_capture");
        if self.state().terminal.is_none() {
            let _ = self.inner.capture_failure.try_send(error.clone());
        }
        error
    }

    async fn fail_capture(&self, error: DomainError) {
        let error = error.with_operation("exec_capture");
        self.request_stop();
        if let Err(stop_error) = self.stop_process().await {
            tracing::error!(%stop_error, "failed to stop process after capture failure");
        }
        let process_exit = self.exit_status().and_then(process_exit);
        let terminal = SourceTerminal {
            final_offset: self.state().total_bytes,
            outcome: SourceOutcome::CaptureFailed(CaptureFailure {
                error: error.into(),
                process_exit,
            }),
            wall_time_ms: self.wall_time_ms(),
        };
        self.publish_terminal(terminal);
    }

    fn publish_terminal(&self, terminal: SourceTerminal) {
        self.inner.state.send_modify(|state| {
            if state.terminal.is_none() {
                state.terminal = Some(terminal);
            }
        });
    }

    pub fn attachment_count(&self) -> usize {
        self.inner.attachments.load(Ordering::Acquire)
    }

    pub async fn wait_finished(&self, timeout: Duration) -> bool {
        let mut changes = self.inner.state.subscribe();
        if self.state().finished() {
            return true;
        }
        tokio::time::timeout(timeout, async {
            loop {
                if changes.changed().await.is_err() || self.state().finished() {
                    return self.state().finished();
                }
            }
        })
        .await
        .unwrap_or(false)
    }

    pub fn subscribe(&self) -> watch::Receiver<OutputState> {
        self.inner.state.subscribe()
    }

    pub fn exit_status(&self) -> Option<SessionExit> {
        *self.inner.exit.borrow()
    }

    fn subscribe_exit(&self) -> watch::Receiver<Option<SessionExit>> {
        self.inner.exit.subscribe()
    }

    pub fn wall_time_ms(&self) -> u64 {
        self.inner.started_at.elapsed().as_millis() as u64
    }

    pub fn session_dir(&self) -> &Path {
        &self.inner.session_dir
    }

    /// Keep the replay log alive until the returned guard is dropped.
    ///
    /// Returns `None` once capture cleanup has started, because the log may
    /// already be gone.
    pub fn attach(&self) -> Option<SessionAttachment> {
        self.inner.attachments.fetch_add(1, Ordering::SeqCst);
        if self.inner.discard_requested.load(Ordering::SeqCst) {
            if self.inner.attachments.fetch_sub(1, Ordering::SeqCst) == 1 {
                self.inner.state.send_modify(|_| {});
            }
            return None;
        }
        Some(SessionAttachment {
            inner: self.inner.clone(),
        })
    }

    /// Report an exit status observed by the session owner.
    #[cfg_attr(unix, allow(dead_code))]
    pub fn report_exit(&self, exit: SessionExit) {
        let _ = self.inner.exit.send_replace(Some(exit));
    }

    pub async fn read(&self, from_offset: u64, max_bytes: usize) -> std::io::Result<ReplayRead> {
        self.inner
            .replay
            .lock()
            .await
            .read(from_offset, max_bytes)
            .await
    }

    pub async fn replay_snapshot(&self) -> ReplaySnapshot {
        let replay = self.inner.replay.lock().await;
        ReplaySnapshot {
            earliest_offset: replay.earliest_offset(),
            total_bytes: replay.total_bytes(),
        }
    }

    /// Trim the replay log through an acknowledged offset.
    pub async fn acknowledge(&self, through_offset: u64) {
        let mut replay = self.inner.replay.lock().await;
        if let Err(error) = replay.trim_to_offset(through_offset).await {
            tracing::warn!(%error, "failed to trim acknowledged exec replay output");
            return;
        }
        let current = self.state();
        let _ = self.inner.state.send_replace(OutputState {
            earliest_offset: replay.earliest_offset(),
            ..current
        });
    }

    async fn append(&self, text: &str) -> std::io::Result<()> {
        if self.capture_error().is_some() {
            return Err(std::io::Error::other("session capture has failed"));
        }
        if text.is_empty() {
            return Ok(());
        }
        let mut replay = self.inner.replay.lock().await;
        replay.append(text).await?;
        let current = self.state();
        let _ = self.inner.state.send_replace(OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            ..current
        });
        Ok(())
    }

    async fn capture_text(&self, text: &str) -> bool {
        match self.append(text).await {
            Ok(()) => true,
            Err(error) => {
                self.fail_capture(DomainError::internal(
                    RpcErrorCode::FileWriteFailed,
                    format!("failed to capture exec output: {error}"),
                ))
                .await;
                false
            }
        }
    }

    async fn finish(&self, exit: SessionExit) -> std::io::Result<SourceTerminal> {
        let mut replay = self.inner.replay.lock().await;
        let Some(exit) = process_exit(exit) else {
            return Err(std::io::Error::other(
                "the host could not determine the process exit status",
            ));
        };
        let terminal = SourceTerminal {
            final_offset: self.state().total_bytes,
            outcome: SourceOutcome::Exited(exit),
            wall_time_ms: self.wall_time_ms(),
        };
        replay.finish_capture().await?;
        Ok(terminal)
    }

    /// Stop capturing and remove the session's replay directory.
    ///
    /// The caller owns cleanup until all consumers detach and deletion succeeds.
    pub async fn cleanup(&self) -> std::io::Result<()> {
        self.inner.discard_requested.store(true, Ordering::SeqCst);
        self.wait_detached().await;
        self.inner.replay.lock().await.remove_session_dir().await
    }
}

impl Drop for SessionAttachment {
    fn drop(&mut self) {
        let remaining = self.inner.attachments.fetch_sub(1, Ordering::SeqCst);
        if remaining == 1 {
            // Capacity retirement can be waiting for the final consumer to
            // detach after the process exited. Wake it without polling.
            self.inner.state.send_modify(|_| {});
        }
    }
}

pub(super) fn start_output_pump(
    receiver: Receiver<String>,
    writer: SessionWriter,
    terminal: Option<TerminalOutputState>,
    sanitizer: Option<TextSanitizer>,
    replay: ReplayLog,
    pid: Option<u32>,
) -> SessionOutput {
    let (failure, failures) = tokio::sync::mpsc::channel(1);
    let output = SessionOutput::open(replay, pid, failure);
    let task = tokio::spawn(run_pump(
        receiver,
        writer,
        terminal,
        sanitizer,
        output.clone(),
        pid.is_some(),
        failures,
    ));
    *output.inner.pump.try_lock().expect("new output pump") = Some(task);
    output
}

async fn run_pump(
    mut receiver: Receiver<String>,
    writer: SessionWriter,
    mut terminal: Option<TerminalOutputState>,
    mut sanitizer: Option<TextSanitizer>,
    output: SessionOutput,
    has_process: bool,
    mut failures: tokio::sync::mpsc::Receiver<DomainError>,
) {
    let mut exit_rx = output.subscribe_exit();
    let mut ready_chunks = Vec::new();
    loop {
        let flush_delay = terminal
            .as_ref()
            .and_then(TerminalOutputState::next_flush_delay);
        let flush = async {
            match flush_delay {
                Some(delay) => tokio::time::sleep(delay).await,
                None => std::future::pending::<()>().await,
            }
        };
        tokio::select! {
            biased;
            _ = output.inner.cancel.cancelled() => return,
            Some(error) = failures.recv() => { output.fail_capture(error).await; return; },
            chunk = receiver.recv() => match chunk {
                Some(chunk) => {
                    // Drain only data already available. Interactive output never
                    // waits for a timer or for the batch to fill. One last reader
                    // chunk can cross the target; the queue itself stays bounded.
                    let chunk = ready_capture_batch(chunk, &mut receiver, &mut ready_chunks);
                    let text = filter_chunk(&mut terminal, &mut sanitizer, &writer, &output, chunk).await;
                    if !output.capture_text(&text).await { return; }
                }
                None => break,
            },
            changed = exit_rx.changed() => {
                if changed.is_err() {
                    break;
                }
            }
            _ = flush => {
                if let Some(terminal) = terminal.as_mut() {
                    let text = terminal.flush_due();
                    if !output.capture_text(&text).await { return; }
                }
            }
        }
    }

    if let Some(terminal) = terminal.as_mut() {
        let text = terminal.drain_pending();
        if !output.capture_text(&text).await {
            return;
        }
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        let text = sanitizer.finish();
        if !output.capture_text(&text).await {
            return;
        }
    }
    // EOF is a capture fact. A real process may keep running after closing its
    // output handles; wait for its OS exit instead of inventing a terminal code.
    while has_process && exit_rx.borrow().is_none() {
        tokio::select! {
            _ = output.inner.cancel.cancelled() => return,
            Some(error) = failures.recv() => { output.fail_capture(error).await; return; },
            changed = exit_rx.changed() => if changed.is_err() { return; },
        }
    }
    let exit = (*exit_rx.borrow_and_update()).unwrap_or(SessionExit::Unknown);
    if let Ok(error) = failures.try_recv() {
        output.fail_capture(error).await;
        return;
    }
    // The leader's real exit remains the result. Finish the process group this
    // POSIX session owns even when descendants closed their output already.
    // Windows pipe sessions do not own a Job; do not invent tree ownership or
    // taskkill an already-exited PID during normal finalization.
    #[cfg(unix)]
    if let Err(error) = output.stop_process().await {
        output
            .fail_capture(DomainError::internal(
                RpcErrorCode::Internal,
                format!("failed to clean up exec process group: {error}"),
            ))
            .await;
        return;
    }
    output.join_workers().await;
    match output.finish(exit).await {
        Ok(terminal) => {
            if let Ok(error) = failures.try_recv() {
                output.fail_capture(error).await;
            } else {
                output.publish_terminal(terminal);
            }
        }
        Err(error) => {
            output
                .fail_capture(DomainError::internal(
                    RpcErrorCode::FileWriteFailed,
                    format!("failed to record exec capture completion: {error}"),
                ))
                .await
        }
    }
}

fn ready_capture_batch(
    mut first: String,
    receiver: &mut Receiver<String>,
    ready: &mut Vec<String>,
) -> String {
    let mut size = first.len();
    while size < CAPTURE_BATCH_BYTES {
        match receiver.try_recv() {
            Ok(next) => {
                size += next.len();
                ready.push(next);
            }
            Err(_) => break,
        }
    }
    if !ready.is_empty() {
        first.reserve(size - first.len());
        for next in ready.drain(..) {
            first.push_str(&next);
        }
    }
    first
}

async fn filter_chunk(
    terminal: &mut Option<TerminalOutputState>,
    sanitizer: &mut Option<TextSanitizer>,
    writer: &SessionWriter,
    output: &SessionOutput,
    chunk: String,
) -> String {
    if let Some(terminal) = terminal.as_mut() {
        let result = terminal.filter_chunk(&chunk);
        if let Err(error) = writer
            .write(
                &result.response,
                tokio::time::Instant::now() + Duration::from_secs(5),
                output,
            )
            .await
        {
            tracing::debug!(%error, "failed to write terminal filter reply");
            let _ = output.stop_process().await;
        }
        return result.output;
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        return sanitizer.push_owned(chunk);
    }
    chunk
}

#[cfg(unix)]
fn spawn_exit_waiter(pid: u32, exit: watch::Sender<Option<SessionExit>>) -> Option<CaptureWorker> {
    // Tokio owns the shared native SIGCHLD registration. Subscribe before the
    // initial nonblocking check so an exit during registration cannot be lost.
    let mut changes = match tokio::signal::unix::signal(tokio::signal::unix::SignalKind::child()) {
        Ok(changes) => changes,
        Err(error) => {
            tracing::error!(%error, pid, "failed to register exec process exit notification");
            exit.send_replace(Some(SessionExit::Unknown));
            return None;
        }
    };
    Some(spawn_capture_task(async move {
        use nix::sys::wait::{WaitPidFlag, WaitStatus, waitpid};
        use nix::unistd::Pid;

        let status = loop {
            // Never reap unrelated std::process/Tokio children with waitpid(-1).
            match waitpid(Pid::from_raw(pid as i32), Some(WaitPidFlag::WNOHANG)) {
                Ok(WaitStatus::Exited(_, code)) => break SessionExit::Exited(code),
                Ok(WaitStatus::Signaled(_, signal, _)) => {
                    break SessionExit::Signaled(signal as i32);
                }
                Ok(WaitStatus::StillAlive) => {}
                Ok(_) => break SessionExit::Unknown,
                Err(nix::errno::Errno::EINTR) => continue,
                Err(_) => break SessionExit::Unknown,
            }
            if changes.recv().await.is_none() {
                break SessionExit::Unknown;
            }
        };
        let _ = exit.send_replace(Some(status));
    }))
}

#[cfg(windows)]
fn spawn_windows_exit_waiter(
    pid: u32,
    exit: watch::Sender<Option<SessionExit>>,
) -> Option<CaptureWorker> {
    use std::os::windows::io::FromRawHandle;
    use windows_sys::Win32::System::Threading::{
        GetExitCodeProcess, OpenProcess, PROCESS_QUERY_INFORMATION, PROCESS_SYNCHRONIZE,
    };

    let process = unsafe { OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_SYNCHRONIZE, 0, pid) };
    let waiter = if process.is_null() {
        Err(std::io::Error::last_os_error())
    } else {
        super::reader::native_wait::NativeWait::new(unsafe {
            std::os::windows::io::OwnedHandle::from_raw_handle(process)
        })
    };
    let mut waiter = match waiter {
        Ok(waiter) => waiter,
        Err(error) => {
            tracing::error!(%error, pid, "failed to register exec process exit notification");
            exit.send_replace(Some(SessionExit::Unknown));
            return None;
        }
    };
    Some(spawn_capture_task(async move {
        (&mut waiter).await;
        let mut code = 0;
        let status = if unsafe { GetExitCodeProcess(waiter.raw_handle(), &mut code) } != 0 {
            SessionExit::Exited(code as i32)
        } else {
            tracing::error!(pid, "failed to read exec process exit status");
            SessionExit::Unknown
        };
        // Join the one-shot callback before publishing completion or releasing
        // the process handle; the registration is not a per-session thread.
        drop(waiter);
        exit.send_replace(Some(status));
    }))
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::mpsc::channel;

    use crate::exec::canonical::TextSanitizer;
    use crate::exec::replay_log::ReplayLog;
    use crate::exec::session::SessionEvent;

    #[cfg(windows)]
    use super::SessionExit;
    use super::{SessionWriter, start_output_pump};

    #[cfg(unix)]
    #[tokio::test]
    async fn exit_notification_handles_already_exited_children_without_reaping_other_pids() {
        let mut child = std::process::Command::new("/bin/sh")
            .args(["-c", "exit 7"])
            .spawn()
            .unwrap();
        // Observe exit without consuming it, before the notification is installed.
        let mut status: nix::libc::siginfo_t = unsafe { std::mem::zeroed() };
        assert_eq!(
            unsafe {
                nix::libc::waitid(
                    nix::libc::P_PID,
                    child.id(),
                    &mut status,
                    nix::libc::WEXITED | nix::libc::WNOWAIT,
                )
            },
            0
        );
        let mut unrelated = std::process::Command::new("/bin/sh")
            .args(["-c", "exit 9"])
            .spawn()
            .unwrap();
        let (exit, observed) = tokio::sync::watch::channel(None);
        let mut worker = super::spawn_exit_waiter(child.id(), exit).unwrap();
        tokio::time::timeout(Duration::from_secs(2), worker.join())
            .await
            .unwrap();
        assert_eq!(*observed.borrow(), Some(super::SessionExit::Exited(7)));
        assert_eq!(
            child.wait().unwrap_err().raw_os_error(),
            Some(nix::libc::ECHILD)
        );
        assert_eq!(unrelated.wait().unwrap().code(), Some(9));
    }

    #[tokio::test]
    async fn a_reader_waiting_for_replay_uses_the_actual_trimmed_offset() {
        use std::future::Future;
        use std::task::Poll;

        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
        );
        sender.send("abcdefgh".into()).await.unwrap();
        output.report_exit(crate::exec::session::SessionExit::Exited(0));
        drop(sender);
        output.join_capture().await;

        let mut replay = output.inner.replay.lock().await;
        let mut waiting = Box::pin(output.read(0, 64));
        std::future::poll_fn(|cx| {
            assert!(waiting.as_mut().poll(cx).is_pending());
            Poll::Ready(())
        })
        .await;
        // Trimming can win after a tail observes state and queues this read.
        replay.trim_to_offset(4).await.unwrap();
        drop(replay);
        let read = waiting.await.unwrap();
        assert_eq!(read.from_offset, 4);
        assert_eq!(read.text, "efgh");
        output.cleanup().await.unwrap();
    }

    #[tokio::test]
    async fn append_failure_becomes_a_terminal_capture_error() {
        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
        );
        // Closing the actual log deterministically rejects the consumed chunk.
        output
            .inner
            .replay
            .lock()
            .await
            .remove_session_dir()
            .await
            .unwrap();
        sender
            .send("must not disappear into exit zero".into())
            .await
            .unwrap();
        output.join_capture().await;
        assert_eq!(output.state().total_bytes, 0);
        let error = output.capture_error().expect("capture failure");
        assert_eq!(error.code.as_str(), "file_write_failed");
        assert_eq!(error.operation.as_deref(), Some("exec_capture"));
        assert_eq!(output.state().exit_code(), None);
        let mut tail = output.tail(output.attach().unwrap(), 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));
        assert!(
            matches!(tail.recv().await, Some(SessionEvent::Terminal(terminal)) if matches!(terminal.outcome, super::SourceOutcome::CaptureFailed(ref failure) if failure.error.code == error.code.as_str()))
        );
        assert!(tail.recv().await.is_none());
    }

    #[tokio::test]
    async fn failed_capture_flush_cannot_publish_a_successful_exit() {
        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
        );
        output
            .inner
            .replay
            .lock()
            .await
            .remove_session_dir()
            .await
            .unwrap();
        output.report_exit(super::SessionExit::Exited(0));
        drop(sender);
        output.join_capture().await;
        let error = output.capture_error().expect("failed final capture flush");
        assert_eq!(error.code.as_str(), "file_write_failed");
        assert!(error.message.contains("completion"));
        assert_eq!(output.state().exit_code(), None);
        output.cleanup().await.unwrap();
    }
    fn replay(root: &std::path::Path, window_bytes: u64) -> ReplayLog {
        ReplayLog::open_blocking(root, "daemon", "instance", "session", window_bytes).unwrap()
    }

    async fn wait_finished(output: &super::SessionOutput) {
        tokio::time::timeout(Duration::from_secs(5), async {
            while !output.state().finished() {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await
        .expect("pump should finish");
    }

    #[tokio::test]
    async fn captures_output_without_a_reader_and_flushes_before_terminal() {
        let root = tempfile::tempdir().unwrap();
        let log = replay(root.path(), 1024);
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender
            .send("\u{1b}[31mred\u{1b}[0m\n".to_string())
            .await
            .unwrap();
        output.report_exit(super::SessionExit::Exited(0));
        drop(sender);
        wait_finished(&output).await;

        let state = output.state();
        assert_eq!(state.total_bytes, 4);
        assert_eq!(output.read(0, 64).await.unwrap().text.as_bytes(), b"red\n");
        assert_eq!(state.exit_code(), Some(0));
        assert_eq!(
            std::fs::read(root.path().join("daemon/instance/session/output.log")).unwrap()[..4],
            *b"red\n"
        );
    }

    #[cfg(windows)]
    #[tokio::test]
    async fn windows_exit_waiter_reports_process_exit_without_exec_polling() {
        let root = tempfile::tempdir().unwrap();
        let child = std::process::Command::new("cmd.exe")
            .args(["/C", "exit", "23"])
            .spawn()
            .unwrap();
        let pid = child.id();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            replay(root.path(), 1024),
            Some(pid),
        );
        let mut exit = output.subscribe_exit();

        let status = tokio::task::spawn_blocking(move || {
            let mut child = child;
            child.wait().unwrap()
        })
        .await
        .unwrap();
        assert_eq!(status.code(), Some(23));
        tokio::time::timeout(Duration::from_secs(5), async {
            while exit.borrow().is_none() {
                exit.changed().await.unwrap();
            }
        })
        .await
        .expect("the independent exit waiter should report the process status");
        assert_eq!(*exit.borrow(), Some(SessionExit::Exited(23)));

        drop(sender);
        assert!(output.wait_finished(Duration::from_secs(5)).await);
        assert_eq!(
            output.state().terminal.unwrap().outcome,
            super::SourceOutcome::Exited(super::ProcessExit::Code(23))
        );
    }

    #[tokio::test]
    async fn replay_window_trims_and_reports_the_earliest_offset() {
        let root = tempfile::tempdir().unwrap();
        let log = replay(root.path(), 8);
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("abcdefgh".to_string()).await.unwrap();
        sender.send("ijklmnop".to_string()).await.unwrap();
        drop(sender);
        wait_finished(&output).await;

        let state = output.state();
        assert_eq!(state.total_bytes, 16);
        assert_eq!(state.earliest_offset, 8);
        assert_eq!(
            output.read(0, 64).await.unwrap().text.as_bytes(),
            b"ijklmnop"
        );
    }

    #[tokio::test]
    async fn attach_defers_capture_cleanup_until_detach() {
        let root = tempfile::tempdir().unwrap();
        let log = replay(root.path(), 1024);
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("hello".to_string()).await.unwrap();
        drop(sender);
        wait_finished(&output).await;

        let attachment = output.attach().expect("attach before cleanup");
        let dir = output.session_dir().to_path_buf();
        let cleanup_output = output.clone();
        let cleanup = tokio::spawn(async move { cleanup_output.cleanup().await });
        while !output
            .inner
            .discard_requested
            .load(std::sync::atomic::Ordering::SeqCst)
        {
            tokio::task::yield_now().await;
        }
        assert!(dir.exists(), "attached capture must survive cleanup");

        drop(attachment);
        tokio::time::timeout(Duration::from_secs(5), cleanup)
            .await
            .expect("detach should remove the capture")
            .unwrap()
            .unwrap();
        assert!(!dir.exists());

        assert!(output.attach().is_none(), "cleanup is terminal");
    }

    #[tokio::test]
    async fn acknowledge_advances_the_earliest_offset() {
        let root = tempfile::tempdir().unwrap();
        let log = replay(root.path(), 1024);
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("hello world".to_string()).await.unwrap();
        drop(sender);
        wait_finished(&output).await;

        output.acknowledge(6).await;
        let state = output.state();
        assert_eq!(state.earliest_offset, 6);
        assert_eq!(output.read(0, 64).await.unwrap().text.as_bytes(), b"world");
    }

    #[tokio::test]
    async fn slow_capture_backpressures_and_cancellation_releases_a_blocked_sender() {
        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(super::CAPTURE_QUEUE_CHUNKS);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
        );
        let storage = output.inner.replay.lock().await;
        sender.send("first".into()).await.unwrap();
        // Wait until the pump has accepted the first chunk and is waiting for
        // storage; all later data must stay within the fixed handoff capacity.
        tokio::time::timeout(Duration::from_secs(1), async {
            while sender.capacity() != super::CAPTURE_QUEUE_CHUNKS {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        for _ in 0..super::CAPTURE_QUEUE_CHUNKS {
            sender.try_send("bounded".into()).unwrap();
        }
        assert!(matches!(
            sender.try_send("overflow".into()),
            Err(tokio::sync::mpsc::error::TrySendError::Full(_))
        ));
        let blocked = tokio::spawn(async move { sender.send("waiting".into()).await });
        output.cancel_capture();
        drop(storage);
        output.join_capture().await;
        assert!(blocked.await.unwrap().is_err());
        output.cleanup().await.unwrap();
    }
}
