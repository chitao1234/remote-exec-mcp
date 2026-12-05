//! Continuous session output capture.
//!
//! One pump task per session drains the child output into a bounded replay log
//! whether or not a consumer is attached. Readers tail the log by absolute
//! offset, so a slow or absent consumer never blocks the child.

use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use futures_util::FutureExt;
use std::panic::AssertUnwindSafe;

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::ExecFailurePhase;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    CaptureFailure, ProcessExit, SourceOutcome, SourceTerminal,
};
use remote_exec_util::panic_message;
use tokio::sync::{Mutex, mpsc::Receiver, watch};
use tokio_util::sync::CancellationToken;

use crate::exec::canonical::TextSanitizer;
use crate::exec::replay_log::{ReplayLog, ReplayRead};

use super::pty_filter::TerminalOutputState;
use super::reader::ReadInterest;

mod writer;
pub(crate) use writer::SessionWriter;

// A reader error ends capture. Move its details out of the queue slots used
// for normal text chunks.
pub(crate) type CaptureResult = Result<String, Box<DomainError>>;
pub(super) type ExitResult = Result<SessionExit, DomainError>;

pub(crate) const CAPTURE_QUEUE_CHUNKS: usize = 64;
pub(super) const READ_CHUNK_BYTES: usize = 256 * 1024;
const CAPTURE_BATCH_BYTES: usize = 256 * 1024;

pub(crate) const STDIN_CLOSED_MESSAGE: &str =
    "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open";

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
    exit: watch::Sender<Option<ExitResult>>,
    replay: Mutex<ReplayLog>,
    replay_path: Option<PathBuf>,
    started_at: Instant,
    attachments: AtomicUsize,
    creation_pending: AtomicBool,
    cleanup: AtomicU8,
    cancel: CancellationToken,
    control_cancel: CancellationToken,
    reader_control: Option<Box<dyn Fn(ReadInterest) + Send + Sync>>,
    process: Option<Arc<super::process::SessionProcess>>,
    writer: SessionWriter,
    stop: watch::Sender<StopState>,
    pump: Mutex<Option<tokio::task::JoinHandle<()>>>,
    io_workers: Mutex<Vec<CaptureWorker>>,
    exit_worker: Mutex<Option<CaptureWorker>>,
}

#[repr(u8)]
enum CleanupStage {
    Open,
    // Close attachment admission as part of capture cancellation.
    Discarding,
    // The cleanup caller owns replay removal and LiveSession::drop can defer to it.
    Cleaning,
}

// Installed before any pump task can join workers or publish a source result.
pub(super) struct CaptureSource {
    worker: CaptureWorker,
    control: Box<dyn Fn(ReadInterest) + Send + Sync>,
}

impl CaptureSource {
    pub(super) fn new(
        worker: CaptureWorker,
        control: impl Fn(ReadInterest) + Send + Sync + 'static,
    ) -> Self {
        Self {
            worker,
            control: Box::new(control),
        }
    }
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
        self.inner.creation_pending.store(false, Ordering::Release);
        self.inner.state.send_modify(|_| {});
    }
}

enum StopState {
    Idle,
    Running,
    Finished(Result<(), String>),
}

/// Physical work stays with the source until its actual completion. A cancelled
/// cleanup waiter leaves its join handle in this owner rather than detaching it.
pub(crate) enum CaptureWorker {
    #[cfg(any(unix, windows))]
    Task(tokio::task::JoinHandle<()>),
    #[cfg(not(windows))]
    Thread {
        thread: Option<std::thread::JoinHandle<()>>,
        done: CancellationToken,
    },
}

impl CaptureWorker {
    pub(super) async fn join(&mut self) -> anyhow::Result<()> {
        match self {
            #[cfg(any(unix, windows))]
            Self::Task(task) => task.await.map_err(anyhow::Error::new),
            #[cfg(not(windows))]
            Self::Thread { thread, done } => {
                done.cancelled().await;
                match thread.take() {
                    Some(thread) => thread.join().map_err(|panic| {
                        anyhow::anyhow!("exec worker panicked: {}", panic_message(panic.as_ref()))
                    }),
                    None => Ok(()),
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

#[cfg(not(windows))]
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
        process: Option<Arc<super::process::SessionProcess>>,
        writer: SessionWriter,
        source: Option<CaptureSource>,
    ) -> Self {
        let initial = OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            terminal: None,
        };
        let replay_path = replay.path().map(Path::to_path_buf);
        let (state, _) = watch::channel(initial);
        let (exit, _) = watch::channel(None);
        let (workers, reader_control) = match source {
            Some(source) => (vec![source.worker], Some(source.control)),
            None => (Vec::new(), None),
        };
        let exit_worker = process
            .as_ref()
            .map(|process| process.observe(exit.clone()));
        Self {
            inner: Arc::new(Inner {
                state,
                exit,
                replay: Mutex::new(replay),
                replay_path,
                started_at: Instant::now(),
                attachments: AtomicUsize::new(0),
                creation_pending: AtomicBool::new(false),
                cleanup: AtomicU8::new(CleanupStage::Open as u8),
                cancel: CancellationToken::new(),
                control_cancel: CancellationToken::new(),
                reader_control,
                process,
                writer,
                stop: watch::Sender::new(StopState::Idle),
                pump: Mutex::new(None),
                io_workers: Mutex::new(workers),
                exit_worker: Mutex::new(exit_worker),
            }),
        }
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

    pub(crate) fn has_pty(&self) -> bool {
        matches!(self.inner.writer, SessionWriter::Native(_))
    }

    pub(crate) fn input_writer(&self) -> SessionWriter {
        self.inner.writer.clone()
    }

    pub(crate) fn resize_pty(
        &self,
        size: remote_exec_proto::rpc::ExecPtySize,
    ) -> anyhow::Result<()> {
        self.inner
            .process
            .as_ref()
            .ok_or_else(|| anyhow::anyhow!("exec resources are closed"))?
            .resize(size)
    }

    pub(crate) fn interrupt_process(&self) {
        if !self.control_is_closed() {
            self.start_stop_job(true);
        }
    }

    fn start_stop_job(&self, interrupt: bool) {
        let Some(process) = self.inner.process.clone() else {
            return;
        };
        let outcome = self.inner.stop.clone();
        if !outcome.send_if_modified(|state| {
            if matches!(state, StopState::Idle) {
                *state = StopState::Running;
                true
            } else {
                false
            }
        }) {
            return;
        }

        // The stop task owns the process reference and publishes completion
        // after the native stop returns, even if every request waiter has left.
        let control = self.inner.control_cancel.clone();
        tokio::spawn(async move {
            let work = async move {
                if interrupt {
                    process.interrupt(&control).await
                } else {
                    process.stop().await
                }
            };
            let result = match AssertUnwindSafe(work).catch_unwind().await {
                Ok(result) => result.map_err(|error| format!("{error:#}")),
                Err(panic) => Err(format!(
                    "exec stop task panicked: {}",
                    panic_message(panic.as_ref())
                )),
            };
            if let (true, Err(error)) = (interrupt, &result) {
                tracing::error!(%error, "interrupting exec process failed");
            }
            outcome.send_replace(StopState::Finished(result));
        });
    }

    pub async fn stop_process(&self) -> anyhow::Result<()> {
        self.request_stop();
        if self.inner.process.is_none() {
            return Ok(());
        }
        self.start_stop_job(false);
        let mut stop = self.inner.stop.subscribe();
        let state = stop
            .wait_for(|state| matches!(state, StopState::Finished(_)))
            .await?;
        match &*state {
            StopState::Finished(Ok(())) => Ok(()),
            StopState::Finished(Err(error)) => Err(anyhow::anyhow!("{error}")),
            _ => unreachable!("wait_for observes a finished stop"),
        }
    }

    fn request_reader(&self, interest: ReadInterest) {
        if let Some(control) = &self.inner.reader_control {
            control(interest);
        }
    }

    async fn close_process(&self) {
        if let Some(process) = &self.inner.process {
            process.close().await;
        }
    }

    #[cfg(test)]
    pub(crate) fn add_worker(&self, worker: CaptureWorker) {
        // Tests may inject a failed worker while keeping the source open.
        self.inner
            .io_workers
            .try_lock()
            .expect("unpublished capture workers")
            .push(worker);
    }

    pub(super) fn cleanup_started(&self) -> bool {
        self.inner.cleanup.load(Ordering::Acquire) == CleanupStage::Cleaning as u8
    }

    pub fn cancel_capture(&self) {
        self.request_stop();
        self.inner
            .cleanup
            .fetch_max(CleanupStage::Discarding as u8, Ordering::SeqCst);
        self.inner.cancel.cancel();
        self.request_reader(ReadInterest::Abandon);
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
        let failure = match pump.as_mut() {
            Some(task) => task.await.err().map(anyhow::Error::new),
            None => None,
        };
        pump.take();
        drop(pump);
        // A failed pump can no longer consume the reader or publish a result.
        // Stop its source before joining workers that may still await native
        // process exit or output readiness.
        if let Some(error) = failure {
            self.capture_join_failure(error).await;
            self.request_reader(ReadInterest::Abandon);
        }
        let worker_failure = self.join_workers().await.err();
        if let Some(error) = worker_failure {
            self.capture_join_failure(error).await;
        }
        self.inner.writer.close();
        self.close_process().await;
    }

    async fn capture_join_failure(&self, error: anyhow::Error) {
        if self.state().terminal.is_none() && !self.inner.cancel.is_cancelled() {
            self.fail_capture(
                DomainError::internal(
                    RpcErrorCode::Internal,
                    format!("exec capture work ended without a result: {error:#}"),
                )
                .with_operation("exec_capture")
                .with_extension(
                    "phase",
                    ExtensionValue::string(ExecFailurePhase::WorkerJoin.wire_value()),
                ),
            )
            .await;
        } else {
            tracing::error!(error = %format!("{error:#}"), "joining exec capture cleanup failed");
        }
    }

    async fn join_workers(&self) -> anyhow::Result<()> {
        let mut workers = self.inner.io_workers.lock().await;
        let mut failure = None;
        for worker in workers.iter_mut() {
            if let Err(error) = worker.join().await {
                if failure.is_none() {
                    failure = Some(error);
                } else {
                    tracing::error!(error = %format!("{error:#}"), "secondary exec worker join failure");
                }
            }
        }
        workers.clear();
        drop(workers);
        let mut exit_worker = self.inner.exit_worker.lock().await;
        if let Some(worker) = exit_worker.as_mut() {
            let mut stop = self.inner.stop.subscribe();
            // Observe the result even if the task failed before anyone
            // called stop_process or the stop waiter has been cancelled.
            let joined = tokio::select! {
                biased;
                _ = stop.wait_for(|state| matches!(state, StopState::Finished(Err(_)))) => None,
                result = worker.join() => Some(result),
            };
            match joined {
                Some(Err(error)) if failure.is_none() => failure = Some(error),
                // The Unix observer still owns waitpid for a surviving child.
                // Windows can unregister its process wait and close the handle.
                #[cfg(windows)]
                None => {
                    let CaptureWorker::Task(task) = worker;
                    task.abort();
                    let _ = task.await;
                }
                _ => {}
            }
        }
        exit_worker.take();
        failure.map_or(Ok(()), Err)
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
        assert!(
            !self.inner.creation_pending.swap(true, Ordering::AcqRel),
            "one exec creator owns takeover"
        );
        SessionCreationInterest {
            inner: self.inner.clone(),
        }
    }

    pub(crate) fn has_creation_interest(&self) -> bool {
        self.inner.creation_pending.load(Ordering::Acquire)
    }

    pub fn capture_error(&self) -> Option<DomainError> {
        match self.state().terminal?.outcome {
            SourceOutcome::CaptureFailed(failure) => Some(DomainError::from_wire(&failure.error)),
            _ => None,
        }
    }

    async fn fail_capture(&self, error: DomainError) {
        let error = if error.operation.is_none() {
            error.with_operation("exec_capture")
        } else {
            error
        };
        tracing::error!(%error, operation = ?error.operation, "exec capture failed");
        self.request_stop();
        if let Err(stop_error) = self.stop_process().await {
            tracing::error!(error = %format!("{stop_error:#}"), "failed to stop process after capture failure");
        }
        self.request_reader(ReadInterest::Abandon);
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
        self.exit_result().and_then(Result::ok)
    }

    pub(super) fn exit_result(&self) -> Option<ExitResult> {
        self.inner.exit.borrow().clone()
    }

    fn subscribe_exit(&self) -> watch::Receiver<Option<ExitResult>> {
        self.inner.exit.subscribe()
    }

    pub fn wall_time_ms(&self) -> u64 {
        self.inner.started_at.elapsed().as_millis() as u64
    }

    pub fn replay_path(&self) -> Option<&Path> {
        self.inner.replay_path.as_deref()
    }

    /// Keep the replay log alive until the returned guard is dropped.
    ///
    /// Returns `None` once capture cleanup has started, because the log may
    /// already be gone.
    pub fn attach(&self) -> Option<SessionAttachment> {
        self.inner.attachments.fetch_add(1, Ordering::SeqCst);
        if self.inner.cleanup.load(Ordering::SeqCst) != CleanupStage::Open as u8 {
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
    #[cfg(test)]
    pub(crate) fn report_exit(&self, exit: SessionExit) {
        let _ = self.inner.exit.send_replace(Some(Ok(exit)));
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

    async fn append(&self, text: String) -> std::io::Result<()> {
        if self.capture_error().is_some() {
            return Err(std::io::Error::other("session capture has failed"));
        }
        if text.is_empty() {
            return Ok(());
        }
        let mut replay = self.inner.replay.lock().await;
        replay.append_owned(text).await?;
        let current = self.state();
        let _ = self.inner.state.send_replace(OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            ..current
        });
        Ok(())
    }

    async fn capture_text(&self, text: String) -> bool {
        match self.append(text).await {
            Ok(()) => true,
            Err(error) => {
                self.fail_capture(remote_exec_proto::system_error::with_io(
                    DomainError::internal(RpcErrorCode::FileWriteFailed, "")
                        .with_operation("exec_capture")
                        .with_extension(
                            "phase",
                            ExtensionValue::string(ExecFailurePhase::ReplayAppend.wire_value()),
                        ),
                    None,
                    &error,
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
    /// The caller owns cleanup until all consumers detach and deletion is attempted.
    pub async fn cleanup(&self) -> std::io::Result<()> {
        self.inner
            .cleanup
            .store(CleanupStage::Cleaning as u8, Ordering::SeqCst);
        self.wait_detached().await;
        self.inner.replay.lock().await.remove_file().await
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
    receiver: Receiver<CaptureResult>,
    writer: SessionWriter,
    terminal: Option<TerminalOutputState>,
    sanitizer: Option<TextSanitizer>,
    replay: ReplayLog,
    process: Option<Arc<super::process::SessionProcess>>,
    source: Option<CaptureSource>,
) -> SessionOutput {
    let has_process = process.is_some();
    let output = SessionOutput::open(replay, process, writer.clone(), source);
    let owner = output.clone();
    let task = tokio::spawn(async move {
        if let Err(panic) = AssertUnwindSafe(run_pump(
            receiver,
            writer,
            terminal,
            sanitizer,
            owner.clone(),
            has_process,
        ))
        .catch_unwind()
        .await
        {
            let error = DomainError::internal(
                RpcErrorCode::Internal,
                format!(
                    "exec output pump panicked: {}",
                    panic_message(panic.as_ref())
                ),
            )
            .with_operation("exec_capture")
            .with_extension(
                "phase",
                ExtensionValue::string(ExecFailurePhase::OutputPump.wire_value()),
            );
            if owner.state().terminal.is_none() && !owner.inner.cancel.is_cancelled() {
                owner.fail_capture(error).await;
            } else {
                tracing::error!(error = %error.message, "exec output pump cleanup failed");
            }
        }
    });
    *output.inner.pump.try_lock().expect("new output pump") = Some(task);
    output
}

async fn run_pump(
    mut receiver: Receiver<CaptureResult>,
    writer: SessionWriter,
    mut terminal: Option<TerminalOutputState>,
    mut sanitizer: Option<TextSanitizer>,
    output: SessionOutput,
    has_process: bool,
) {
    let mut exit_rx = output.subscribe_exit();
    let mut ready_chunks = Vec::new();
    let mut drain_deadline = None;
    let mut finishing_reader = false;
    let mut finish_failure = None;
    loop {
        if has_process
            && exit_rx.borrow().is_some()
            && drain_deadline.is_none()
            && !finishing_reader
        {
            drain_deadline = Some(tokio::time::Instant::now() + Duration::from_secs(3));
        }
        let drain = async {
            match drain_deadline {
                Some(deadline) => tokio::time::sleep_until(deadline).await,
                None => std::future::pending().await,
            }
        };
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
            _ = drain => {
                drain_deadline = None;
                finishing_reader = true;
                output.request_stop();
                let finish = match &output.inner.process {
                    Some(process) => process.finish_output().await,
                    None => Ok(false),
                };
                match finish {
                    Ok(true) => {}, // winpty's final scrape ends in its real EOF.
                    Ok(false) => output.request_reader(ReadInterest::Finish),
                    Err(error) => {
                        finish_failure = Some(DomainError::internal(
                            RpcErrorCode::Internal,
                            format!("failed to finish native output: {error:#}"),
                        )
                        .with_operation("exec_capture")
                        .with_extension(
                            "phase",
                            ExtensionValue::string(
                                ExecFailurePhase::OutputFinish.wire_value(),
                            ),
                        ));
                        output.request_reader(ReadInterest::Abandon);
                    }
                }
            }
            changed = exit_rx.changed() => {
                if changed.is_err() { break; }
            }
            chunk = receiver.recv() => match chunk {
                Some(Err(error)) => { output.fail_capture(*error).await; return; },
                Some(Ok(chunk)) => {
                    // Drain only data already available. Interactive output never
                    // waits for a timer or for the batch to fill. One last reader
                    // chunk can cross the target; the queue itself stays bounded.
                    let (chunk, failure) = ready_capture_batch(chunk, &mut receiver, &mut ready_chunks);
                    let text = filter_chunk(&mut terminal, &mut sanitizer, &writer, &output, chunk).await;
                    if !output.capture_text(text).await { return; }
                    if let Some(error) = failure { output.fail_capture(*error).await; return; }
                }
                None => break,
            },
            _ = flush => {
                if let Some(terminal) = terminal.as_mut() {
                    let text = terminal.flush_due();
                    if !output.capture_text(text).await { return; }
                }
            }
        }
    }

    if let Some(terminal) = terminal.as_mut() {
        let text = terminal.drain_pending();
        if !output.capture_text(text).await {
            return;
        }
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        let text = sanitizer.finish();
        if !output.capture_text(text).await {
            return;
        }
    }
    // EOF is a capture fact. A real process may keep running after closing its
    // output handles; wait for its OS exit instead of inventing a terminal code.
    while has_process && exit_rx.borrow().is_none() {
        tokio::select! {
            _ = output.inner.cancel.cancelled() => return,
            changed = exit_rx.changed() => if changed.is_err() { return; },
        }
    }
    let observed_exit = exit_rx.borrow_and_update().clone();
    let exit = match observed_exit {
        Some(Ok(exit)) => exit,
        Some(Err(error)) => {
            output.fail_capture(error).await;
            return;
        }
        None => SessionExit::Unknown,
    };
    if let Some(error) = finish_failure {
        output.fail_capture(error).await;
        return;
    }
    output.request_stop();
    output.request_reader(ReadInterest::Abandon);
    if let Err(error) = output.join_workers().await {
        output
            .fail_capture(
                DomainError::internal(
                    RpcErrorCode::Internal,
                    format!("required exec capture worker failed: {error:#}"),
                )
                .with_operation("exec_capture")
                .with_extension(
                    "phase",
                    ExtensionValue::string(ExecFailurePhase::WorkerJoin.wire_value()),
                ),
            )
            .await;
        return;
    }
    writer.close();
    output.close_process().await;
    match output.finish(exit).await {
        Ok(terminal) => {
            output.publish_terminal(terminal);
        }
        Err(error) => {
            output
                .fail_capture(
                    remote_exec_proto::system_error::with_io(
                        DomainError::internal(RpcErrorCode::FileWriteFailed, ""),
                        None,
                        &error,
                    )
                    .with_operation("exec_capture")
                    .with_extension(
                        "phase",
                        ExtensionValue::string(ExecFailurePhase::ReplayFinalize.wire_value()),
                    ),
                )
                .await
        }
    }
}

fn ready_capture_batch(
    mut first: String,
    receiver: &mut Receiver<CaptureResult>,
    ready: &mut Vec<String>,
) -> (String, Option<Box<DomainError>>) {
    let mut size = first.len();
    let mut failure = None;
    while size < CAPTURE_BATCH_BYTES {
        match receiver.try_recv() {
            Ok(Ok(next)) => {
                size += next.len();
                ready.push(next);
            }
            Ok(Err(error)) => {
                failure = Some(error);
                break;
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
    (first, failure)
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
            if let Err(stop_error) = output.stop_process().await {
                tracing::error!(error = %format!("{stop_error:#}"), "failed to stop exec after terminal filter reply failure");
            }
        }
        return result.output;
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        return sanitizer.push_owned(chunk);
    }
    chunk
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::mpsc::channel;

    use crate::exec::canonical::TextSanitizer;
    use crate::exec::replay_log::ReplayLog;
    use crate::exec::session::SessionEvent;

    use super::{SessionWriter, start_output_pump};

    #[test]
    fn reader_queue_slots_remain_compact() {
        assert!(std::mem::size_of::<super::CaptureResult>() <= 64);
    }

    #[tokio::test]
    async fn stop_failure_unblocks_an_exit_join_without_a_stop_waiter() {
        use futures_util::FutureExt;

        let root = tempfile::tempdir().unwrap();
        let output = super::SessionOutput::open(
            replay(root.path(), 1024),
            None,
            SessionWriter::Closed,
            None,
        );
        let release = tokio_util::sync::CancellationToken::new();
        let wait = release.clone();
        let (exited, completion) = tokio::sync::oneshot::channel();
        let mut worker_done = Box::pin(completion);
        *output.inner.exit_worker.lock().await = Some(super::spawn_capture_task(async move {
            wait.cancelled().await;
            let _ = exited.send(());
        }));
        output.inner.stop.send_replace(super::StopState::Running);

        let mut join = Box::pin(output.join_workers());
        assert!(join.as_mut().now_or_never().is_none());
        output
            .inner
            .stop
            .send_replace(super::StopState::Finished(Err("native stop failed".into())));
        tokio::time::timeout(Duration::from_secs(2), join)
            .await
            .unwrap()
            .unwrap();
        assert!(output.inner.exit_worker.lock().await.is_none());

        #[cfg(unix)]
        {
            assert!(worker_done.as_mut().now_or_never().is_none());
            release.cancel();
            tokio::time::timeout(Duration::from_secs(2), worker_done)
                .await
                .unwrap()
                .unwrap();
        }
        #[cfg(windows)]
        assert!(worker_done.as_mut().now_or_never().unwrap().is_err());
    }

    #[tokio::test]
    async fn an_immediate_eof_cannot_publish_terminal_before_its_installed_reader_joins() {
        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(1);
        let (release, gate) = tokio::sync::oneshot::channel();
        let worker = super::spawn_capture_task(async move {
            let _ = gate.await;
        });
        let (called, mut requests) = tokio::sync::mpsc::unbounded_channel();
        let source = super::CaptureSource::new(worker, move |interest| {
            let _ = called.send(interest);
        });
        drop(sender);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
            Some(source),
        );
        output.report_exit(super::SessionExit::Exited(17));
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), requests.recv())
                .await
                .unwrap()
                .unwrap(),
            super::ReadInterest::Abandon,
        );
        assert!(!output.state().finished());
        release.send(()).unwrap();
        output.join_capture().await;
        assert!(output.state().finished());
        assert_eq!(output.exit_status(), Some(super::SessionExit::Exited(17)));
        output.cleanup().await.unwrap();
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn post_exit_finish_preserves_a_gated_reader_tail_through_replay_backpressure() {
        use std::io::{Read, Write};
        use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
        use std::sync::Arc;
        use std::sync::atomic::{AtomicUsize, Ordering};

        use super::super::child::SessionChild;
        use super::super::reader::{OutputReader, ReadInterest};

        let root = tempfile::tempdir().unwrap();
        let (pipe, mut writer) = os_pipe::pipe().unwrap();
        let fd = unsafe { OwnedFd::from_raw_fd(pipe.into_raw_fd()) };
        let (mut reader, wake) = OutputReader::from_fd(fd).unwrap();
        let tail = "already-written-tail:".repeat(150);
        writer.write_all(tail.as_bytes()).unwrap();
        let child = std::process::Command::new("/bin/sh")
            .args(["-c", "exit 17"])
            .spawn()
            .unwrap();
        let process =
            super::super::process::SessionProcess::new(SessionChild::Pipe(Box::new(child)))
                .unwrap();
        let (sender, receiver) = channel(1);
        let (finished, mut finish_requests) = tokio::sync::mpsc::unbounded_channel();
        let (release, gate) = std::sync::mpsc::channel();
        let sent = Arc::new(AtomicUsize::new(0));
        let progress = sent.clone();
        let worker = super::spawn_capture_worker("gated-output-reader", move || {
            if gate.recv().is_err() {
                return;
            }
            let mut buffer = [0; 127];
            loop {
                let count = reader.read(&mut buffer).unwrap();
                if count == 0 {
                    return;
                }
                let text = std::str::from_utf8(&buffer[..count]).unwrap().to_owned();
                if sender.blocking_send(Ok(text)).is_err() {
                    return;
                }
                progress.fetch_add(1, Ordering::Release);
            }
        })
        .unwrap();
        let source = super::CaptureSource::new(worker, move |interest| match interest {
            ReadInterest::Capture => {}
            ReadInterest::Finish => {
                wake.finish();
                let _ = finished.send(());
            }
            ReadInterest::Abandon => wake.cancel(),
        });
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 8192),
            Some(process),
            Some(source),
        );
        // This is the actual production grace. No native read is allowed to
        // run before it expires, and the inherited writer remains open.
        tokio::time::timeout(Duration::from_secs(5), finish_requests.recv())
            .await
            .unwrap()
            .unwrap();
        assert_eq!(output.exit_status(), Some(super::SessionExit::Exited(17)));
        assert!(!output.state().finished());
        let storage = output.inner.replay.lock().await;
        release.send(()).unwrap();
        tokio::time::timeout(Duration::from_secs(2), async {
            while sent.load(Ordering::Acquire) < 2 {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        assert!(
            !output.state().finished(),
            "backpressured tail cannot publish terminal"
        );
        drop(storage);
        assert!(output.wait_finished(Duration::from_secs(3)).await);
        output.join_capture().await;
        let state = output.state();
        assert_eq!(state.total_bytes, tail.len() as u64);
        assert_eq!(state.terminal.unwrap().final_offset, tail.len() as u64);
        assert!(output.capture_error().is_none());
        assert_eq!(output.read(0, 8192).await.unwrap().text, tail);
        drop(writer);
        output.cleanup().await.unwrap();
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
            None,
        );
        sender.send(Ok("abcdefgh".into())).await.unwrap();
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
    async fn capture_channel_failure_keeps_its_prefix_cause_and_real_exit() {
        let root = tempfile::tempdir().unwrap();
        let (sender, receiver) = channel(4);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            None,
            replay(root.path(), 1024),
            None,
            None,
        );
        output.report_exit(super::SessionExit::Exited(17));
        sender.send(Ok("accepted prefix".into())).await.unwrap();
        let read_error = remote_exec_proto::error::Error::internal(
            remote_exec_proto::rpc::RpcErrorCode::FileReadFailed,
            "ReadFile failed: device error 1234",
        )
        .with_operation("exec_capture");
        sender.send(Err(Box::new(read_error))).await.unwrap();
        drop(sender);
        output.join_capture().await;
        assert_eq!(output.read(0, 1024).await.unwrap().text, "accepted prefix");
        let terminal = output.state().terminal.unwrap();
        let super::SourceOutcome::CaptureFailed(failure) = terminal.outcome else {
            panic!("reader failure was lost");
        };
        assert_eq!(failure.error.code, "file_read_failed");
        assert_eq!(failure.error.operation.as_deref(), Some("exec_capture"));
        assert_eq!(failure.error.message, "ReadFile failed: device error 1234");
        assert_eq!(failure.process_exit, Some(super::ProcessExit::Code(17)));
    }

    #[tokio::test]
    async fn required_worker_panic_fails_missing_result_but_late_cleanup_cannot_change_terminal() {
        for after_terminal in [false, true] {
            let root = tempfile::tempdir().unwrap();
            let (sender, receiver) = channel(1);
            let output = start_output_pump(
                receiver,
                SessionWriter::Closed,
                None,
                None,
                replay(root.path(), 1024),
                None,
                None,
            );
            if after_terminal {
                output.report_exit(super::SessionExit::Exited(0));
                drop(sender);
                output.join_capture().await;
                let committed = output.state().terminal.clone();
                output.add_worker(super::spawn_capture_task(async {
                    panic!("cleanup-only panic");
                }));
                output.join_capture().await;
                assert_eq!(output.state().terminal, committed);
            } else {
                output.add_worker(super::spawn_capture_task(async {
                    panic!("required-reader panic");
                }));
                output.report_exit(super::SessionExit::Exited(0));
                drop(sender);
                output.join_capture().await;
                let failure = output
                    .capture_error()
                    .expect("missing worker result must fail");
                assert_eq!(failure.code.as_str(), "internal_error");
                assert_eq!(failure.operation.as_deref(), Some("exec_capture"));
                assert_eq!(
                    failure
                        .details
                        .get("phase")
                        .and_then(|value| value.as_str()),
                    Some("worker_join")
                );
            }
        }
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn failed_pump_stops_native_work_before_joining_its_exit_and_reader() {
        let session = crate::exec::session::spawn_test_session(
            &["/bin/sh".into(), "-c".into(), "sleep 30".into()],
            &std::env::current_dir().unwrap(),
            false,
            &crate::config::ProcessEnvironment::capture_current(),
        )
        .unwrap();
        let output = session.output_handle();
        output.inner.pump.lock().await.as_ref().unwrap().abort();
        tokio::time::timeout(Duration::from_secs(3), output.join_capture())
            .await
            .expect("failed pump must not await a running native process forever");
        let failure = output
            .capture_error()
            .expect("missing pump result must fail");
        assert_eq!(failure.code.as_str(), "internal_error");
        assert_eq!(failure.operation.as_deref(), Some("exec_capture"));
        assert!(output.exit_status().is_some());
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
            None,
        );
        // Closing the actual log deterministically rejects the consumed chunk.
        output
            .inner
            .replay
            .lock()
            .await
            .remove_file()
            .await
            .unwrap();
        sender
            .send(Ok("must not disappear into exit zero".into()))
            .await
            .unwrap();
        output.join_capture().await;
        assert_eq!(output.state().total_bytes, 0);
        let error = output.capture_error().expect("capture failure");
        assert_eq!(error.code.as_str(), "file_write_failed");
        assert_eq!(error.operation.as_deref(), Some("exec_capture"));
        assert_eq!(
            error.details.get("phase").and_then(|value| value.as_str()),
            Some("replay_append")
        );
        assert_eq!(output.state().exit_code(), None);
        let mut tail = output.tail(output.attach().unwrap(), 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));
        let Some(SessionEvent::Terminal(terminal)) = tail.recv().await else {
            panic!("expected a terminal event");
        };
        let super::SourceOutcome::CaptureFailed(failure) =
            super::SourceTerminal::from(terminal).outcome
        else {
            panic!("expected a capture failure");
        };
        assert_eq!(failure.error.code, error.code.as_str());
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
            None,
        );
        output
            .inner
            .replay
            .lock()
            .await
            .remove_file()
            .await
            .unwrap();
        output.report_exit(super::SessionExit::Exited(0));
        drop(sender);
        output.join_capture().await;
        let error = output.capture_error().expect("failed final capture flush");
        assert_eq!(error.code.as_str(), "file_write_failed");
        assert_eq!(error.operation.as_deref(), Some("exec_capture"));
        assert_eq!(
            error.details.get("phase").and_then(|value| value.as_str()),
            Some("replay_finalize")
        );
        assert_eq!(output.state().exit_code(), None);
        output.cleanup().await.unwrap();
    }
    fn replay(root: &std::path::Path, window_bytes: u64) -> ReplayLog {
        ReplayLog::create_blocking(&root.join("00000000.bin"), window_bytes).unwrap()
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
            None,
        );
        sender
            .send(Ok("\u{1b}[31mred\u{1b}[0m\n".to_string()))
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
            std::fs::read(output.replay_path().unwrap()).unwrap()[..4],
            *b"red\n"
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
            None,
        );
        sender.send(Ok("abcdefgh".to_string())).await.unwrap();
        sender.send(Ok("ijklmnop".to_string())).await.unwrap();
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
            None,
        );
        sender.send(Ok("hello".to_string())).await.unwrap();
        drop(sender);
        wait_finished(&output).await;

        let attachment = output.attach().expect("attach before cleanup");
        let dir = output.replay_path().unwrap().to_path_buf();
        let cleanup_output = output.clone();
        let cleanup = tokio::spawn(async move { cleanup_output.cleanup().await });
        while !output.cleanup_started() {
            tokio::task::yield_now().await;
        }
        assert!(dir.exists(), "attached capture must survive cleanup");

        output.cancel_capture();
        assert!(output.cleanup_started());
        assert!(output.attach().is_none());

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
            None,
        );
        sender.send(Ok("hello world".to_string())).await.unwrap();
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
            None,
        );
        let storage = output.inner.replay.lock().await;
        sender.send(Ok("first".into())).await.unwrap();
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
            sender.try_send(Ok("bounded".into())).unwrap();
        }
        assert!(matches!(
            sender.try_send(Ok("overflow".into())),
            Err(tokio::sync::mpsc::error::TrySendError::Full(_))
        ));
        let blocked = tokio::spawn(async move { sender.send(Ok("waiting".into())).await });
        output.cancel_capture();
        drop(storage);
        output.join_capture().await;
        assert!(blocked.await.unwrap().is_err());
        output.cleanup().await.unwrap();
    }
}
