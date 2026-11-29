#[cfg(all(test, unix))]
use std::time::Duration;
use std::time::Instant;

use tokio::sync::mpsc::Receiver;

use super::super::canonical::TextSanitizer;
use super::child::SessionChild;
use super::output_pump::{
    CaptureSource, READ_CHUNK_BYTES, SessionExit, SessionOutput, SessionWriter, start_output_pump,
};
use crate::exec::replay_log::ReplayLog;

pub struct LiveSession {
    pub tty: bool,
    pub started_at: Instant,
    process: std::sync::Arc<super::process::SessionProcess>,
    writer: SessionWriter,
    output: SessionOutput,
    read_offset: u64,
    pub(super) exit_code: Option<i32>,
}

#[cfg(all(test, unix))]
pub(crate) enum OutputWait {
    Chunk(String),
    Closed,
    TimedOut,
}

pub(super) fn new_live_session(
    tty: bool,
    child: SessionChild,
    writer: SessionWriter,
    receiver: Receiver<super::output_pump::CaptureResult>,
    replay: ReplayLog,
    start_reader: impl FnOnce() -> std::io::Result<Option<CaptureSource>>,
) -> anyhow::Result<LiveSession> {
    new_live_session_with_terminal_output_state(
        tty,
        child,
        writer,
        receiver,
        replay,
        tty.then(super::pty_filter::TerminalOutputState::default),
        start_reader,
    )
}

#[cfg(all(windows, feature = "winpty"))]
pub(super) fn new_winpty_live_session(
    tty: bool,
    child: SessionChild,
    writer: SessionWriter,
    receiver: Receiver<super::output_pump::CaptureResult>,
    replay: ReplayLog,
    start_reader: impl FnOnce() -> std::io::Result<Option<CaptureSource>>,
) -> anyhow::Result<LiveSession> {
    new_live_session_with_terminal_output_state(
        tty,
        child,
        writer,
        receiver,
        replay,
        Some(super::pty_filter::TerminalOutputState::winpty()),
        start_reader,
    )
}

fn new_live_session_with_terminal_output_state(
    tty: bool,
    child: SessionChild,
    writer: SessionWriter,
    receiver: Receiver<super::output_pump::CaptureResult>,
    replay: ReplayLog,
    terminal_output_state: Option<super::pty_filter::TerminalOutputState>,
    start_reader: impl FnOnce() -> std::io::Result<Option<CaptureSource>>,
) -> anyhow::Result<LiveSession> {
    let mut launch = super::process::LaunchGuard::new(&child)?;
    let process = super::process::SessionProcess::new(child)?;
    // Complete fallible native setup before starting the reader. Its worker
    // and wake are then installed together before the pump can observe EOF.
    let source = start_reader()?;
    launch.installed();
    let output = start_output_pump(
        receiver,
        writer.clone(),
        terminal_output_state,
        (!tty).then(TextSanitizer::new),
        replay,
        Some(process.clone()),
        source,
    );
    Ok(LiveSession {
        tty,
        started_at: Instant::now(),
        process,
        writer,
        output,
        read_offset: 0,
        exit_code: None,
    })
}

impl LiveSession {
    pub(crate) fn input_writer(&self) -> SessionWriter {
        self.writer.clone()
    }
    pub async fn read_available(&mut self) -> anyhow::Result<String> {
        let mut output = String::new();
        loop {
            let state = self.output.state();
            if self.read_offset < state.earliest_offset {
                tracing::warn!(
                    requested_offset = self.read_offset,
                    earliest_offset = state.earliest_offset,
                    total_bytes = state.total_bytes,
                    "exec replay window dropped output before it was read"
                );
                self.read_offset = state.earliest_offset;
            }
            if self.read_offset >= state.total_bytes {
                break;
            }
            let available = state.total_bytes - self.read_offset;
            let max_bytes = available.min(READ_CHUNK_BYTES as u64) as usize;
            let read = self.output.read(self.read_offset, max_bytes).await?;
            self.read_offset = read.from_offset;
            if read.text.is_empty() {
                break;
            }
            self.read_offset += read.text.len() as u64;
            if output.is_empty() {
                output = read.text;
            } else {
                output.push_str(&read.text);
            }
        }
        Ok(output)
    }

    #[cfg(all(test, unix))]
    pub(crate) async fn wait_for_output(
        &mut self,
        timeout: Duration,
    ) -> anyhow::Result<OutputWait> {
        let deadline = Instant::now() + timeout;
        let mut changes = self.output.subscribe();
        loop {
            let state = self.output.state();
            if state.total_bytes > self.read_offset {
                return Ok(OutputWait::Chunk(self.read_available().await?));
            }
            if state.finished() {
                return Ok(OutputWait::Closed);
            }
            let now = Instant::now();
            if now >= deadline {
                return Ok(OutputWait::TimedOut);
            }
            let remaining = deadline.saturating_duration_since(now);
            match tokio::time::timeout(remaining, changes.changed()).await {
                Ok(Ok(())) => continue,
                Ok(Err(_)) => return Ok(OutputWait::Closed),
                Err(_) => {
                    let state = self.output.state();
                    if state.total_bytes > self.read_offset {
                        return Ok(OutputWait::Chunk(self.read_available().await?));
                    }
                    return Ok(OutputWait::TimedOut);
                }
            }
        }
    }

    #[cfg(test)]
    pub(crate) fn output_closed(&self) -> bool {
        self.output.state().finished()
    }

    pub async fn has_exited(&mut self) -> anyhow::Result<bool> {
        if let Some(exit) = self.output.exit_result() {
            let exit = exit?;
            anyhow::ensure!(
                exit != SessionExit::Unknown,
                "the host could not collect the process exit status"
            );
            self.exit_code = exit.code();
            return Ok(true);
        }
        Ok(false)
    }

    pub async fn terminate(&mut self) -> anyhow::Result<()> {
        self.output.stop_process().await
    }

    pub async fn write(&mut self, chars: &str) -> anyhow::Result<()> {
        self.write_until(
            chars,
            tokio::time::Instant::now() + std::time::Duration::from_secs(5),
        )
        .await
    }

    pub async fn write_until(
        &mut self,
        chars: &str,
        deadline: tokio::time::Instant,
    ) -> anyhow::Result<()> {
        let normalized = super::pty_filter::normalize_input(chars, self.tty);
        self.writer
            .write(&normalized, deadline, &self.output)
            .await
            .map_err(Into::into)
    }

    pub async fn resize_pty(
        &mut self,
        size: remote_exec_proto::rpc::ExecPtySize,
    ) -> anyhow::Result<()> {
        self.process.resize(size)?;
        Ok(())
    }

    pub fn exit_code(&self) -> Option<i32> {
        self.exit_code
    }

    pub fn output_handle(&self) -> SessionOutput {
        self.output.clone()
    }

    /// Private circular replay file owned by this session.
    pub fn replay_path(&self) -> Option<&std::path::Path> {
        self.output.replay_path()
    }

    /// Remove this session's replay file once it is no longer needed.
    pub async fn discard_capture(&mut self) {
        if let Err(error) = self.output.stop_process().await {
            tracing::warn!(error = %format!("{error:#}"), "unstored exec process may still be running");
        }
        self.output.cancel_capture();
        self.output.join_capture().await;
        if let Err(error) = self.output.cleanup().await {
            tracing::error!(%error, "failed to discard unstored exec replay capture");
        }
    }
}

impl Drop for LiveSession {
    fn drop(&mut self) {
        if self.output.cleanup_started() {
            return;
        }
        // The source's stop work retains physical ownership after this caller
        // disappears. A normal result never submits another group/tree kill.
        let output = self.output.clone();
        if let Ok(runtime) = tokio::runtime::Handle::try_current() {
            runtime.spawn(async move {
                if let Err(error) = output.stop_process().await {
                    tracing::warn!(error = %format!("{error:#}"), "unstored exec process may still be running");
                }
                output.cancel_capture();
                output.join_capture().await;
                output.close_process().await;
                if let Err(error) = output.cleanup().await {
                    tracing::warn!(%error, "failed to remove unstored exec replay capture");
                }
            });
            return;
        }
        if self.output.exit_status().is_none() {
            tracing::error!("live exec owner dropped outside its runtime");
        }
        self.output.cancel_capture();
    }
}
