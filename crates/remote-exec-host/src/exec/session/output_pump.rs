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

use futures_util::FutureExt;
use std::panic::AssertUnwindSafe;

use remote_exec_proto::error::Error as DomainError;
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

pub(crate) type CaptureResult = Result<String, DomainError>;
pub(super) type ExitResult = Result<SessionExit, DomainError>;

pub(crate) const CAPTURE_QUEUE_CHUNKS: usize = 16;
pub(super) const READ_CHUNK_BYTES: usize = 256 * 1024;
const CAPTURE_BATCH_BYTES: usize = 256 * 1024;

pub(crate) const STDIN_CLOSED_MESSAGE: &str =
    "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open";

/// Write side of a session. Shared by stdin writes and filter replies.
#[derive(Clone)]
pub(crate) enum WriterHandle {
    #[cfg(unix)]
    UnixPty(Arc<std::os::fd::OwnedFd>, Arc<Mutex<()>>),
    #[cfg(not(any(unix, windows)))]
    Pty(Arc<StdMutex<Box<dyn Write + Send>>>, Arc<Mutex<()>>),
    #[cfg(windows)]
    WindowsPty(Arc<super::reader::InputWriter>),
    Closed,
}

/// All clones share closure of the native input endpoint.
#[derive(Clone)]
pub(crate) enum SessionWriter {
    Native(Arc<StdMutex<WriterHandle>>),
    Closed,
}

impl SessionWriter {
    fn snapshot(&self) -> WriterHandle {
        match self {
            Self::Native(handle) => handle.lock().unwrap_or_else(|p| p.into_inner()).clone(),
            Self::Closed => WriterHandle::Closed,
        }
    }
    pub(super) fn close(&self) {
        if let Self::Native(handle) = self {
            *handle.lock().unwrap_or_else(|p| p.into_inner()) = WriterHandle::Closed;
        }
    }
    #[cfg(unix)]
    pub(super) fn unix_pty(fd: Arc<std::os::fd::OwnedFd>) -> Self {
        Self::Native(Arc::new(StdMutex::new(WriterHandle::UnixPty(
            fd,
            Arc::new(Mutex::new(())),
        ))))
    }
    #[cfg(windows)]
    pub(super) fn windows_pty(writer: super::reader::InputWriter) -> Self {
        Self::Native(Arc::new(StdMutex::new(WriterHandle::WindowsPty(Arc::new(
            writer,
        )))))
    }
    #[cfg(not(any(unix, windows)))]
    pub(super) fn pty(writer: Box<dyn Write + Send>) -> Self {
        Self::Native(Arc::new(StdMutex::new(WriterHandle::Pty(
            Arc::new(StdMutex::new(writer)),
            Arc::new(Mutex::new(())),
        ))))
    }

    pub(crate) async fn acquire(
        &self,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<()>> {
        let serial = match self.snapshot() {
            #[cfg(unix)]
            WriterHandle::UnixPty(_, serial) => serial.clone(),
            #[cfg(windows)]
            WriterHandle::WindowsPty(writer) => writer.serial(),
            #[cfg(not(any(unix, windows)))]
            WriterHandle::Pty(_, serial) => serial.clone(),
            WriterHandle::Closed => {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::BrokenPipe,
                    STDIN_CLOSED_MESSAGE,
                ));
            }
        };
        tokio::select! {
            biased;
            _ = output.control_cancelled() => Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "session is stopping")),
            result = tokio::time::timeout_at(deadline, serial.lock_owned()) => {
                result.map_err(|_| std::io::Error::new(std::io::ErrorKind::TimedOut, "session stdin write timed out"))
            }
        }
    }

    pub(crate) async fn write(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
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
    ) -> std::io::Result<()> {
        #[cfg(unix)]
        {
            match self.snapshot() {
                WriterHandle::UnixPty(fd, _) => {
                    let mut bytes = chars.as_bytes();
                    while !bytes.is_empty() {
                        if output.control_is_closed() {
                            return Err(std::io::Error::new(
                                std::io::ErrorKind::Interrupted,
                                "session is stopping",
                            ));
                        }
                        if tokio::time::Instant::now() >= deadline {
                            return Err(std::io::Error::new(
                                std::io::ErrorKind::TimedOut,
                                "session stdin write timed out",
                            ));
                        }
                        match nix::unistd::write(fd.as_ref(), bytes) {
                            Ok(0) => {
                                return Err(std::io::Error::new(
                                    std::io::ErrorKind::BrokenPipe,
                                    "session stdin closed",
                                ));
                            }
                            Ok(count) => bytes = &bytes[count..],
                            Err(nix::errno::Errno::EINTR) => continue,
                            Err(nix::errno::Errno::EAGAIN) => {
                                super::reader::wait_writable(
                                    fd.clone(),
                                    &output.inner.control_cancel,
                                    deadline,
                                )
                                .await?;
                            }
                            Err(error) => return Err(std::io::Error::from(error)),
                        }
                    }
                    Ok(())
                }
                WriterHandle::Closed => Err(std::io::Error::new(
                    std::io::ErrorKind::BrokenPipe,
                    STDIN_CLOSED_MESSAGE,
                )),
            }
        }
        #[cfg(windows)]
        {
            match self.snapshot() {
                WriterHandle::WindowsPty(writer) => {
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
                        if let Err(error) = output.stop_process().await {
                            tracing::error!(error = %format!("{error:#}"), "failed to stop exec after interrupted stdin write");
                        }
                    }
                    result
                }
                WriterHandle::Closed => Err(std::io::Error::new(
                    std::io::ErrorKind::BrokenPipe,
                    STDIN_CLOSED_MESSAGE,
                )),
            }
        }
        #[cfg(not(any(unix, windows)))]
        {
            if matches!(self.snapshot(), WriterHandle::Closed) {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::BrokenPipe,
                    STDIN_CLOSED_MESSAGE,
                ));
            }
            let writer = self.snapshot();
            let text = chars.to_string();
            let (done, result) = tokio::sync::oneshot::channel();
            let worker = spawn_capture_worker("remote-exec-stdin", move || {
                let result = match writer {
                    WriterHandle::Pty(writer, _) => writer
                        .lock()
                        .map_err(|_| std::io::Error::other("session stdin mutex poisoned"))
                        .and_then(|mut writer| {
                            writer.write_all(text.as_bytes())?;
                            writer.flush()?;
                            Ok(())
                        }),
                    WriterHandle::Closed => unreachable!(),
                };
                let _ = done.send(result);
            })?;
            output.inner.workers.lock().await.push(worker);
            tokio::pin!(result);
            let interrupted = tokio::select! {
                biased;
                _ = output.control_cancelled() => std::io::Error::new(std::io::ErrorKind::Interrupted, "session is stopping"),
                _ = tokio::time::sleep_until(deadline) => std::io::Error::new(std::io::ErrorKind::TimedOut, "session stdin write timed out"),
                result = &mut result => return result.map_err(|_| std::io::Error::other("stdin worker ended without result"))?,
            };
            // A synchronous Windows write is interrupted by terminating its own
            // process/pipe, then its actual worker is joined before returning.
            if let Err(error) = output.stop_process().await {
                tracing::error!(error = %format!("{error:#}"), "failed to stop exec after interrupted stdin write");
            }
            if let Ok(Err(error)) = result.await {
                tracing::debug!(%error, "interrupted stdin worker completed with a secondary error");
            }
            Err(interrupted)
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
    exit: watch::Sender<Option<ExitResult>>,
    replay: Mutex<ReplayLog>,
    replay_path: Option<PathBuf>,
    started_at: Instant,
    attachments: AtomicUsize,
    creation_interests: AtomicUsize,
    discard_requested: AtomicBool,
    cancel: CancellationToken,
    control_cancel: CancellationToken,
    reader_cancel: StdMutex<Option<Box<dyn Fn() + Send + Sync>>>,
    process: Option<Arc<super::process::SessionProcess>>,
    writer: SessionWriter,
    stop_job: Mutex<Option<StopJob>>,
    pump: Mutex<Option<tokio::task::JoinHandle<()>>>,
    workers: Mutex<Vec<CaptureWorker>>,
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
    ) -> Self {
        let initial = OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            terminal: None,
        };
        let replay_path = replay.path().map(Path::to_path_buf);
        let (state, _) = watch::channel(initial);
        let (exit, _) = watch::channel(None);
        let workers = process
            .as_ref()
            .map(|process| vec![process.observe(exit.clone())])
            .unwrap_or_default();
        Self {
            inner: Arc::new(Inner {
                state,
                exit,
                replay: Mutex::new(replay),
                replay_path,
                started_at: Instant::now(),
                attachments: AtomicUsize::new(0),
                creation_interests: AtomicUsize::new(0),
                discard_requested: AtomicBool::new(false),
                cancel: CancellationToken::new(),
                control_cancel: CancellationToken::new(),
                reader_cancel: StdMutex::new(None),
                process,
                writer,
                stop_job: Mutex::new(None),
                pump: Mutex::new(None),
                workers: Mutex::new(workers),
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

    pub async fn stop_process(&self) -> anyhow::Result<()> {
        self.request_stop();
        let mut job = self.inner.stop_job.lock().await;
        if job.is_none() {
            let Some(process) = self.inner.process.clone() else {
                return Ok(());
            };
            let (outcome, result) = watch::channel(None);
            let worker = spawn_capture_task(async move {
                outcome.send_replace(Some(
                    process.stop().await.map_err(|error| format!("{error:#}")),
                ));
            });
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
            if current.outcome.changed().await.is_err() {
                let cause = match current.worker.as_mut() {
                    Some(worker) => worker.join().await.err(),
                    None => None,
                };
                job.take();
                return Err(cause.unwrap_or_else(|| {
                    anyhow::anyhow!("session stop worker ended without a result")
                }));
            }
        };
        if let Some(worker) = current.worker.as_mut() {
            if let Err(error) = worker.join().await {
                tracing::error!(error = %format!("{error:#}"), "exec stop worker cleanup failed after its result");
            }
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

    fn finish_reader(&self) {
        if let Some(wake) = self
            .inner
            .reader_cancel
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_ref()
        {
            wake();
        }
    }

    pub(super) async fn close_process(&self) {
        if let Some(process) = &self.inner.process {
            process.close().await;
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
            self.finish_reader();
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
                .with_operation("exec_capture"),
            )
            .await;
        } else {
            tracing::error!(error = %format!("{error:#}"), "joining exec capture cleanup failed");
        }
    }

    async fn join_workers(&self) -> anyhow::Result<()> {
        let mut workers = self.inner.workers.lock().await;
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

    async fn fail_capture(&self, error: DomainError) {
        let error = if error.operation.is_none() {
            error.with_operation("exec_capture")
        } else {
            error
        };
        self.request_stop();
        if let Err(stop_error) = self.stop_process().await {
            tracing::error!(error = %format!("{stop_error:#}"), "failed to stop process after capture failure");
        }
        self.finish_reader();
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
        if self
            .inner
            .process
            .as_ref()
            .is_some_and(|process| process.has_pending_stop())
        {
            // A failed native stop owns its pinned targets even after the
            // root exited. Retirement retries before removing this owner.
            self.stop_process().await.map_err(std::io::Error::other)?;
        }

        self.inner.discard_requested.store(true, Ordering::SeqCst);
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
) -> SessionOutput {
    let has_process = process.is_some();
    let output = SessionOutput::open(replay, process, writer.clone());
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
            .with_operation("exec_capture");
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
                    Ok(false) => output.finish_reader(),
                    Err(error) => {
                        finish_failure = Some(DomainError::internal(
                            RpcErrorCode::Internal,
                            format!("failed to finish native output: {error:#}"),
                        ));
                        output.finish_reader();
                    }
                }
            }
            changed = exit_rx.changed() => {
                if changed.is_err() { break; }
            }
            chunk = receiver.recv() => match chunk {
                Some(Err(error)) => { output.fail_capture(error).await; return; },
                Some(Ok(chunk)) => {
                    // Drain only data already available. Interactive output never
                    // waits for a timer or for the batch to fill. One last reader
                    // chunk can cross the target; the queue itself stays bounded.
                    let (chunk, failure) = ready_capture_batch(chunk, &mut receiver, &mut ready_chunks);
                    let text = filter_chunk(&mut terminal, &mut sanitizer, &writer, &output, chunk).await;
                    if !output.capture_text(text).await { return; }
                    if let Some(error) = failure { output.fail_capture(error).await; return; }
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
    output.finish_reader();
    if let Err(error) = output.join_workers().await {
        output
            .fail_capture(
                DomainError::internal(
                    RpcErrorCode::Internal,
                    format!("required exec capture worker failed: {error:#}"),
                )
                .with_operation("exec_capture"),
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
    receiver: &mut Receiver<CaptureResult>,
    ready: &mut Vec<String>,
) -> (String, Option<DomainError>) {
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
        );
        output.report_exit(super::SessionExit::Exited(17));
        sender.send(Ok("accepted prefix".into())).await.unwrap();
        sender
            .send(Err(remote_exec_proto::error::Error::internal(
                remote_exec_proto::rpc::RpcErrorCode::FileReadFailed,
                "ReadFile failed: device error 1234",
            )
            .with_operation("exec_capture")))
            .await
            .unwrap();
        drop(sender);
        output.join_capture().await;
        assert_eq!(output.read(0, 1024).await.unwrap().text, "accepted prefix");
        let terminal = output.state().terminal.unwrap();
        let super::SourceOutcome::CaptureFailed(failure) = terminal.outcome else {
            panic!("reader failure was lost");
        };
        assert_eq!(failure.error.code, "file_read_failed");
        assert!(failure.error.message.contains("device error 1234"));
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
                assert!(failure.message.contains("required-reader panic"));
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
        assert!(failure.message.contains("cancelled"));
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
            .remove_file()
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
        );
        sender.send(Ok("hello".to_string())).await.unwrap();
        drop(sender);
        wait_finished(&output).await;

        let attachment = output.attach().expect("attach before cleanup");
        let dir = output.replay_path().unwrap().to_path_buf();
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
