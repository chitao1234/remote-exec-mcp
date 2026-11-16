//! Continuous session output capture.
//!
//! One pump task per session drains the child output into a bounded replay log
//! whether or not a consumer is attached. Readers tail the log by absolute
//! offset, so a slow or absent consumer never blocks the child.

use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};

use serde::Serialize;
use tokio::sync::{Mutex, mpsc::Receiver, watch};
use tokio_util::sync::CancellationToken;

use crate::exec::canonical::TextSanitizer;
use crate::exec::replay_log::{ReplayGap, ReplayLog};

use super::pty_filter::TerminalOutputState;

const FLUSH_INTERVAL: Duration = Duration::from_millis(50);
pub(crate) const CAPTURE_QUEUE_CHUNKS: usize = 64;
pub(super) const READ_CHUNK_BYTES: usize = 256 * 1024;

pub(crate) const STDIN_CLOSED_MESSAGE: &str =
    "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open";

/// Write side of a session. Shared by stdin writes and filter replies.
#[derive(Clone)]
pub(crate) enum SessionWriter {
    Pty(Arc<StdMutex<Box<dyn Write + Send>>>),
    #[cfg(all(windows, feature = "winpty"))]
    Winpty(Arc<super::super::winpty::WinptySession>),
    Closed,
}

impl SessionWriter {
    pub(crate) fn write(&self, chars: &str) -> anyhow::Result<()> {
        if chars.is_empty() {
            return Ok(());
        }
        match self {
            Self::Pty(writer) => {
                let mut writer = writer
                    .lock()
                    .map_err(|_| anyhow::anyhow!("session stdin mutex poisoned"))?;
                writer.write_all(chars.as_bytes())?;
                writer.flush()?;
                Ok(())
            }
            #[cfg(all(windows, feature = "winpty"))]
            Self::Winpty(pty) => pty.write(chars),
            Self::Closed => anyhow::bail!(STDIN_CLOSED_MESSAGE),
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

/// Point-in-time capture state. Cheap to copy so callers never hold the log
/// lock just to inspect offsets.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct OutputState {
    pub total_bytes: u64,
    pub earliest_offset: u64,
    /// `None` while the session is still running.
    pub exit: Option<SessionExit>,
}

impl OutputState {
    pub fn finished(&self) -> bool {
        self.exit.is_some()
    }

    pub fn exit_code(&self) -> Option<i32> {
        self.exit.and_then(SessionExit::code)
    }
}

/// Replay window state for an attaching consumer.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReplaySnapshot {
    pub earliest_offset: u64,
    pub total_bytes: u64,
    pub gaps: Vec<ReplayGap>,
}

#[derive(Serialize)]
struct ReplayExit {
    exit_code: Option<i32>,
    signal: Option<i32>,
    wall_time_ms: u64,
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
    discard_requested: AtomicBool,
    cancel: CancellationToken,
    pump: Mutex<Option<tokio::task::JoinHandle<()>>>,
    workers: Mutex<Vec<CaptureWorker>>,
}

/// Keeps a session's replay log alive while a consumer tails it.
pub struct SessionAttachment {
    inner: Arc<Inner>,
}

/// A process reader/exit waiter stays with the session until its actual thread
/// ends. The completion signal makes cleanup event driven and cancel safe.
pub(crate) struct CaptureWorker {
    thread: Option<std::thread::JoinHandle<()>>,
    done: CancellationToken,
}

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
    Ok(CaptureWorker {
        thread: Some(thread),
        done,
    })
}

impl SessionOutput {
    fn open(replay: ReplayLog, pid: Option<u32>) -> Self {
        let initial = OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            exit: None,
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
                discard_requested: AtomicBool::new(false),
                cancel: CancellationToken::new(),
                pump: Mutex::new(None),
                workers: Mutex::new(workers),
            }),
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

    pub fn cancel_capture(&self) {
        self.inner.discard_requested.store(true, Ordering::SeqCst);
        self.inner.cancel.cancel();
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
        let mut workers = self.inner.workers.lock().await;
        for worker in workers.iter_mut() {
            worker.done.cancelled().await;
            if let Some(thread) = worker.thread.take() {
                let _ = thread.join();
            }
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
        *self.inner.state.borrow()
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
            self.inner.attachments.fetch_sub(1, Ordering::SeqCst);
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

    pub async fn read(&self, from_offset: u64, max_bytes: usize) -> std::io::Result<Vec<u8>> {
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
            gaps: replay.gaps().to_vec(),
        }
    }

    /// Trim the replay log through an acknowledged offset.
    pub async fn acknowledge(&self, through_offset: u64) {
        let mut replay = self.inner.replay.lock().await;
        if let Err(error) = replay.trim_to_offset(through_offset, None).await {
            tracing::warn!(%error, "failed to trim acknowledged exec replay output");
            return;
        }
        let current = *self.inner.state.borrow();
        let _ = self.inner.state.send_replace(OutputState {
            earliest_offset: replay.earliest_offset(),
            ..current
        });
    }

    async fn append(&self, text: &str) {
        if text.is_empty() {
            return;
        }
        let mut replay = self.inner.replay.lock().await;
        if let Err(error) = replay.append(text).await {
            tracing::error!(%error, "failed to append exec replay output");
            return;
        }
        let current = *self.inner.state.borrow();
        let _ = self.inner.state.send_replace(OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            ..current
        });
    }

    async fn finish(&self, exit: SessionExit) {
        let replay = self.inner.replay.lock().await;
        let record = ReplayExit {
            exit_code: exit.code(),
            signal: match exit {
                SessionExit::Signaled(signal) => Some(signal),
                SessionExit::Exited(_) | SessionExit::Unknown => None,
            },
            wall_time_ms: self.wall_time_ms(),
        };
        if let Ok(bytes) = serde_json::to_vec(&record) {
            if let Err(error) = replay.write_exit(&bytes).await {
                tracing::warn!(%error, "failed to write exec replay exit record");
            }
        }
        let current = *self.inner.state.borrow();
        let _ = self.inner.state.send_replace(OutputState {
            exit: Some(exit),
            ..current
        });
    }

    /// Stop capturing and remove the session's replay directory.
    ///
    /// Removal is deferred while a consumer is attached so an in-flight tail
    /// cannot lose the log mid-stream.
    pub async fn cleanup(&self) {
        self.inner.discard_requested.store(true, Ordering::SeqCst);
        if self.inner.attachments.load(Ordering::SeqCst) == 0 {
            remove_capture(&self.inner).await;
        }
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
        if remaining == 1 && self.inner.discard_requested.load(Ordering::SeqCst) {
            if let Ok(handle) = tokio::runtime::Handle::try_current() {
                let inner = self.inner.clone();
                handle.spawn(async move {
                    remove_capture(&inner).await;
                });
            }
        }
    }
}

async fn remove_capture(inner: &Inner) {
    let mut replay = inner.replay.lock().await;
    if let Err(error) = replay.remove_session_dir().await {
        tracing::debug!(%error, "failed to remove exec replay session directory");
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
    let output = SessionOutput::open(replay, pid);
    let task = tokio::spawn(run_pump(
        receiver,
        writer,
        terminal,
        sanitizer,
        output.clone(),
        pid.is_some(),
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
) {
    let mut exit_rx = output.subscribe_exit();
    let mut ticker = tokio::time::interval(FLUSH_INTERVAL);
    ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);

    loop {
        tokio::select! {
            biased;
            _ = output.inner.cancel.cancelled() => return,
            chunk = receiver.recv() => match chunk {
                Some(chunk) => {
                    let text = filter_chunk(&mut terminal, &mut sanitizer, &writer, &chunk);
                    output.append(&text).await;
                }
                None => break,
            },
            changed = exit_rx.changed() => {
                if changed.is_err() {
                    break;
                }
            }
            _ = ticker.tick() => {
                if let Some(terminal) = terminal.as_mut() {
                    let text = terminal.flush_due();
                    output.append(&text).await;
                }
            }
        }
    }

    if let Some(terminal) = terminal.as_mut() {
        let text = terminal.drain_pending();
        output.append(&text).await;
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        let text = sanitizer.finish();
        output.append(&text).await;
    }
    // EOF is a capture fact. A real process may keep running after closing its
    // output handles; wait for its OS exit instead of inventing a terminal code.
    while has_process && exit_rx.borrow().is_none() {
        tokio::select! {
            _ = output.inner.cancel.cancelled() => return,
            changed = exit_rx.changed() => if changed.is_err() { return; },
        }
    }
    let exit = (*exit_rx.borrow_and_update()).unwrap_or(SessionExit::Unknown);
    output.finish(exit).await;
}

fn filter_chunk(
    terminal: &mut Option<TerminalOutputState>,
    sanitizer: &mut Option<TextSanitizer>,
    writer: &SessionWriter,
    chunk: &str,
) -> String {
    if let Some(terminal) = terminal.as_mut() {
        let result = terminal.filter_chunk(chunk);
        if let Err(error) = writer.write(&result.response) {
            tracing::debug!(%error, "failed to write terminal filter reply");
        }
        return result.output;
    }
    if let Some(sanitizer) = sanitizer.as_mut() {
        return sanitizer.push(chunk);
    }
    chunk.to_string()
}

#[cfg(unix)]
fn spawn_exit_waiter(pid: u32, exit: watch::Sender<Option<SessionExit>>) -> Option<CaptureWorker> {
    let failed_exit = exit.clone();
    let spawned = spawn_capture_worker("remote-exec-exit-waiter", move || {
        use nix::sys::wait::{WaitStatus, waitpid};
        use nix::unistd::Pid;

        let status = loop {
            match waitpid(Pid::from_raw(pid as i32), None) {
                Ok(WaitStatus::Exited(_, code)) => break SessionExit::Exited(code),
                Ok(WaitStatus::Signaled(_, signal, _)) => {
                    break SessionExit::Signaled(signal as i32);
                }
                Ok(_) => break SessionExit::Unknown,
                Err(nix::errno::Errno::EINTR) => continue,
                Err(_) => break SessionExit::Unknown,
            }
        };
        let _ = exit.send_replace(Some(status));
    });
    match spawned {
        Ok(worker) => Some(worker),
        Err(error) => {
            tracing::error!(%error, pid, "failed to start exec exit waiter thread");
            failed_exit.send_replace(Some(SessionExit::Unknown));
            None
        }
    }
}

#[cfg(windows)]
fn spawn_windows_exit_waiter(
    pid: u32,
    exit: watch::Sender<Option<SessionExit>>,
) -> Option<CaptureWorker> {
    use windows_sys::Win32::Foundation::{CloseHandle, WAIT_OBJECT_0};
    use windows_sys::Win32::System::Threading::{
        GetExitCodeProcess, INFINITE, OpenProcess, PROCESS_QUERY_INFORMATION, PROCESS_SYNCHRONIZE,
        WaitForSingleObject,
    };

    let failed_exit = exit.clone();
    let spawned = spawn_capture_worker("remote-exec-exit-waiter", move || {
        let process =
            unsafe { OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_SYNCHRONIZE, 0, pid) };
        if process.is_null() {
            tracing::error!(pid, "failed to open process for exit waiter");
            exit.send_replace(Some(SessionExit::Unknown));
            return;
        }
        let status = unsafe { WaitForSingleObject(process, INFINITE) };
        let mut exit_code = 0;
        let result = if status == WAIT_OBJECT_0
            && unsafe { GetExitCodeProcess(process, &mut exit_code) } != 0
        {
            SessionExit::Exited(exit_code as i32)
        } else {
            tracing::error!(pid, status, "failed while waiting for exec process exit");
            SessionExit::Unknown
        };
        unsafe {
            CloseHandle(process);
        }
        let _ = exit.send_replace(Some(result));
    });
    match spawned {
        Ok(worker) => Some(worker),
        Err(error) => {
            tracing::error!(%error, pid, "failed to start exec exit waiter thread");
            failed_exit.send_replace(Some(SessionExit::Unknown));
            None
        }
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::mpsc::channel;

    use crate::exec::canonical::TextSanitizer;
    use crate::exec::replay_log::ReplayLog;

    #[cfg(windows)]
    use super::SessionExit;
    use super::{SessionWriter, start_output_pump};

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
    async fn captures_output_without_a_reader_and_writes_exit_record() {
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
        drop(sender);
        wait_finished(&output).await;

        let state = output.state();
        assert_eq!(state.total_bytes, 4);
        assert_eq!(output.read(0, 64).await.unwrap(), b"red\n");
        let exit =
            std::fs::read_to_string(root.path().join("daemon/instance/session/exit.json")).unwrap();
        assert!(exit.contains("\"exit_code\":null"), "{exit}");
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
        assert_eq!(output.state().exit, Some(SessionExit::Exited(23)));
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
        assert_eq!(output.read(0, 64).await.unwrap(), b"ijklmnop");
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
        output.cleanup().await;
        assert!(dir.exists(), "attached capture must survive cleanup");

        drop(attachment);
        tokio::time::timeout(Duration::from_secs(5), async {
            while dir.exists() {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await
        .expect("detach should remove the capture");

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
        assert_eq!(output.replay_snapshot().await.gaps, Vec::new());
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
        output.cleanup().await;
    }
}
