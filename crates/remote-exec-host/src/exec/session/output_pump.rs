//! Continuous session output capture.
//!
//! One pump task per session drains the child output into a bounded replay log
//! whether or not a consumer is attached. Readers tail the log by absolute
//! offset, so a slow or absent consumer never blocks the child.

use std::io::Write;
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};

use serde::Serialize;
use tokio::sync::{Mutex, mpsc::UnboundedReceiver, watch};

use crate::exec::canonical::TextSanitizer;
use crate::exec::replay_log::ReplayLog;

use super::pty_filter::TerminalOutputState;

const FLUSH_INTERVAL: Duration = Duration::from_millis(50);
const EXIT_CODE_SETTLE: Duration = Duration::from_millis(500);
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

/// Point-in-time capture state. Cheap to copy so callers never hold the log
/// lock just to inspect offsets.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct OutputState {
    pub total_bytes: u64,
    pub earliest_offset: u64,
    pub finished: bool,
    pub exit_code: Option<i32>,
}

#[derive(Serialize)]
struct ReplayExit {
    exit_code: Option<i32>,
    wall_time_ms: u64,
}

#[derive(Clone)]
pub(crate) struct SessionOutput {
    inner: Arc<Inner>,
}

struct Inner {
    state: watch::Sender<OutputState>,
    exit: watch::Sender<Option<Option<i32>>>,
    replay: Mutex<ReplayLog>,
    session_dir: std::path::PathBuf,
    started_at: Instant,
}

impl SessionOutput {
    fn open(replay: ReplayLog, pid: Option<u32>) -> Self {
        let initial = OutputState {
            total_bytes: replay.total_bytes(),
            earliest_offset: replay.earliest_offset(),
            finished: false,
            exit_code: None,
        };
        let session_dir = replay.session_dir().to_path_buf();
        let (state, _) = watch::channel(initial);
        let (exit, _) = watch::channel(None);
        #[cfg(unix)]
        if let Some(pid) = pid {
            spawn_exit_waiter(pid, exit.clone());
        }
        #[cfg(not(unix))]
        let _ = pid;
        Self {
            inner: Arc::new(Inner {
                state,
                exit,
                replay: Mutex::new(replay),
                session_dir,
                started_at: Instant::now(),
            }),
        }
    }

    pub(crate) fn state(&self) -> OutputState {
        *self.inner.state.borrow()
    }

    pub(crate) fn subscribe(&self) -> watch::Receiver<OutputState> {
        self.inner.state.subscribe()
    }

    pub(crate) fn exit_status(&self) -> Option<Option<i32>> {
        *self.inner.exit.borrow()
    }

    fn subscribe_exit(&self) -> watch::Receiver<Option<Option<i32>>> {
        self.inner.exit.subscribe()
    }

    /// Report an exit status observed by the session owner.
    #[cfg_attr(unix, allow(dead_code))]
    pub(crate) fn report_exit(&self, exit_code: Option<i32>) {
        let _ = self.inner.exit.send_replace(Some(exit_code));
    }

    pub(crate) fn session_dir(&self) -> &std::path::Path {
        &self.inner.session_dir
    }

    pub(crate) async fn read(
        &self,
        from_offset: u64,
        max_bytes: usize,
    ) -> std::io::Result<Vec<u8>> {
        self.inner
            .replay
            .lock()
            .await
            .read(from_offset, max_bytes)
            .await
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

    async fn finish(&self, exit_code: Option<i32>) {
        let replay = self.inner.replay.lock().await;
        let exit = ReplayExit {
            exit_code,
            wall_time_ms: self.inner.started_at.elapsed().as_millis() as u64,
        };
        if let Ok(bytes) = serde_json::to_vec(&exit) {
            if let Err(error) = replay.write_exit(&bytes).await {
                tracing::warn!(%error, "failed to write exec replay exit record");
            }
        }
        let current = *self.inner.state.borrow();
        let _ = self.inner.state.send_replace(OutputState {
            finished: true,
            exit_code,
            ..current
        });
    }

    /// Record an exit code learned after the pump already stopped.
    #[cfg_attr(unix, allow(dead_code))]
    pub(crate) async fn record_exit(&self, exit_code: Option<i32>) {
        let exit = ReplayExit {
            exit_code,
            wall_time_ms: self.inner.started_at.elapsed().as_millis() as u64,
        };
        {
            let replay = self.inner.replay.lock().await;
            if let Ok(bytes) = serde_json::to_vec(&exit) {
                if let Err(error) = replay.write_exit(&bytes).await {
                    tracing::warn!(%error, "failed to update exec replay exit record");
                }
            }
        }
        let current = *self.inner.state.borrow();
        let _ = self.inner.state.send_replace(OutputState {
            exit_code,
            ..current
        });
    }

    pub(crate) async fn cleanup(&self) {
        let mut replay = self.inner.replay.lock().await;
        if let Err(error) = replay.remove_session_dir().await {
            tracing::debug!(%error, "failed to remove exec replay session directory");
        }
    }
}

pub(super) fn start_output_pump(
    receiver: UnboundedReceiver<String>,
    writer: SessionWriter,
    terminal: Option<TerminalOutputState>,
    sanitizer: Option<TextSanitizer>,
    replay: ReplayLog,
    pid: Option<u32>,
) -> SessionOutput {
    let output = SessionOutput::open(replay, pid);
    tokio::spawn(run_pump(
        receiver,
        writer,
        terminal,
        sanitizer,
        output.clone(),
    ));
    output
}

async fn run_pump(
    mut receiver: UnboundedReceiver<String>,
    writer: SessionWriter,
    mut terminal: Option<TerminalOutputState>,
    mut sanitizer: Option<TextSanitizer>,
    output: SessionOutput,
) {
    let mut exit_rx = output.subscribe_exit();
    let mut ticker = tokio::time::interval(FLUSH_INTERVAL);
    ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);

    loop {
        tokio::select! {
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
    if exit_rx.borrow().is_none() {
        let _ = tokio::time::timeout(EXIT_CODE_SETTLE, exit_rx.changed()).await;
    }
    let exit_code = (*exit_rx.borrow_and_update()).flatten();
    output.finish(exit_code).await;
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
fn spawn_exit_waiter(pid: u32, exit: watch::Sender<Option<Option<i32>>>) {
    let spawned = std::thread::Builder::new()
        .name("remote-exec-exit-waiter".to_string())
        .spawn(move || {
            use nix::sys::wait::{WaitStatus, waitpid};
            use nix::unistd::Pid;

            let code = loop {
                match waitpid(Pid::from_raw(pid as i32), None) {
                    Ok(WaitStatus::Exited(_, code)) => break Some(code),
                    Ok(WaitStatus::Signaled(_, _, _)) => break None,
                    Ok(_) => break None,
                    Err(nix::errno::Errno::EINTR) => continue,
                    Err(_) => break None,
                }
            };
            let _ = exit.send_replace(Some(code));
        });
    if let Err(error) = spawned {
        tracing::error!(%error, pid, "failed to start exec exit waiter thread");
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::mpsc::unbounded_channel;

    use crate::exec::canonical::TextSanitizer;
    use crate::exec::replay_log::ReplayLog;

    use super::{SessionWriter, start_output_pump};

    fn replay(root: &std::path::Path, window_bytes: u64) -> ReplayLog {
        ReplayLog::open_blocking(root, "daemon", "instance", "session", window_bytes).unwrap()
    }

    async fn wait_finished(output: &super::SessionOutput) {
        tokio::time::timeout(Duration::from_secs(5), async {
            while !output.state().finished {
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
        let (sender, receiver) = unbounded_channel();
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("\u{1b}[31mred\u{1b}[0m\n".to_string()).unwrap();
        drop(sender);
        wait_finished(&output).await;

        let state = output.state();
        assert_eq!(state.total_bytes, 4);
        assert_eq!(output.read(0, 64).await.unwrap(), b"red\n");
        let exit =
            std::fs::read_to_string(root.path().join("daemon/instance/session/exit.json")).unwrap();
        assert!(exit.contains("\"exit_code\":null"), "{exit}");
    }

    #[tokio::test]
    async fn replay_window_trims_and_reports_the_earliest_offset() {
        let root = tempfile::tempdir().unwrap();
        let log = replay(root.path(), 8);
        let (sender, receiver) = unbounded_channel();
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("abcdefgh".to_string()).unwrap();
        sender.send("ijklmnop".to_string()).unwrap();
        drop(sender);
        wait_finished(&output).await;

        let state = output.state();
        assert_eq!(state.total_bytes, 16);
        assert_eq!(state.earliest_offset, 8);
        assert_eq!(output.read(0, 64).await.unwrap(), b"ijklmnop");
    }
}
