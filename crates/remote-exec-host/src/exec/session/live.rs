use std::time::{Duration, Instant};

use tokio::sync::mpsc::UnboundedReceiver;

use super::super::canonical::TextSanitizer;
use super::super::transcript::TranscriptBuffer;
#[cfg(not(unix))]
use super::child::ChildStatus;
use super::child::SessionChild;

const TRANSCRIPT_LIMIT_BYTES: usize = 1024 * 1024;

pub struct LiveSession {
    pub tty: bool,
    pub started_at: Instant,
    pub transcript: TranscriptBuffer,
    pub(crate) child: SessionChild,
    pub(super) receiver: UnboundedReceiver<String>,
    pub(super) exit_code: Option<i32>,
    terminal_output_state: Option<super::pty_filter::TerminalOutputState>,
    sanitizer: Option<TextSanitizer>,
    #[cfg(unix)]
    exit_watch: tokio::sync::watch::Receiver<Option<Option<i32>>>,
}

pub(crate) enum OutputWait {
    Chunk(String),
    Closed,
    TimedOut,
}

pub(super) fn new_live_session(
    tty: bool,
    child: SessionChild,
    receiver: UnboundedReceiver<String>,
) -> LiveSession {
    new_live_session_with_terminal_output_state(
        tty,
        child,
        receiver,
        tty.then(super::pty_filter::TerminalOutputState::default),
    )
}

#[cfg(all(windows, feature = "winpty"))]
pub(super) fn new_winpty_live_session(
    tty: bool,
    child: SessionChild,
    receiver: UnboundedReceiver<String>,
) -> LiveSession {
    new_live_session_with_terminal_output_state(
        tty,
        child,
        receiver,
        Some(super::pty_filter::TerminalOutputState::winpty()),
    )
}

#[cfg(unix)]
fn spawn_exit_watcher(pid: Option<u32>) -> tokio::sync::watch::Receiver<Option<Option<i32>>> {
    let (sender, receiver) = tokio::sync::watch::channel(None);
    match pid {
        Some(pid) => {
            let _ = std::thread::Builder::new()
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
                    let _ = sender.send(Some(code));
                });
        }
        None => {
            let _ = sender.send(Some(None));
        }
    }
    receiver
}

fn new_live_session_with_terminal_output_state(
    tty: bool,
    child: SessionChild,
    receiver: UnboundedReceiver<String>,
    terminal_output_state: Option<super::pty_filter::TerminalOutputState>,
) -> LiveSession {
    #[cfg(unix)]
    let exit_watch = spawn_exit_watcher(child.process_id());
    LiveSession {
        tty,
        started_at: Instant::now(),
        transcript: TranscriptBuffer::new(TRANSCRIPT_LIMIT_BYTES),
        child,
        receiver,
        exit_code: None,
        terminal_output_state,
        sanitizer: (!tty).then(TextSanitizer::new),
        #[cfg(unix)]
        exit_watch,
    }
}

impl LiveSession {
    pub async fn read_available(&mut self) -> anyhow::Result<String> {
        let mut output = String::new();
        while let Ok(chunk) = self.receiver.try_recv() {
            let chunk = self.filter_output_chunk(chunk)?;
            output.push_str(&chunk);
        }

        output.push_str(&self.flush_terminal_output_due());

        Ok(output)
    }

    pub(crate) async fn read_available_final(&mut self) -> anyhow::Result<String> {
        let mut output = self.read_available().await?;
        output.push_str(&self.drain_terminal_output_buffer());
        if let Some(sanitizer) = &mut self.sanitizer {
            output.push_str(&sanitizer.finish());
        }
        Ok(output)
    }

    pub(crate) async fn wait_for_output(
        &mut self,
        timeout: Duration,
    ) -> anyhow::Result<OutputWait> {
        match tokio::time::timeout(timeout, self.receiver.recv()).await {
            Ok(Some(chunk)) => {
                let mut output = self.filter_output_chunk(chunk)?;
                output.push_str(&self.read_available().await?);
                Ok(OutputWait::Chunk(output))
            }
            Ok(None) => Ok(OutputWait::Closed),
            Err(_) => Ok(OutputWait::TimedOut),
        }
    }

    pub(crate) fn output_closed(&self) -> bool {
        self.receiver.is_closed()
    }

    pub async fn has_exited(&mut self) -> anyhow::Result<bool> {
        #[cfg(unix)]
        {
            if let Some(exit_code) = *self.exit_watch.borrow() {
                self.exit_code = exit_code;
                return Ok(true);
            }
            Ok(false)
        }
        #[cfg(not(unix))]
        match self.child.try_wait_status()? {
            ChildStatus::Running => Ok(false),
            ChildStatus::Exited(exit_code) => {
                self.exit_code = exit_code;
                Ok(true)
            }
        }
    }

    pub async fn terminate(&mut self) -> anyhow::Result<()> {
        if self.has_exited().await? {
            return Ok(());
        }

        self.child.terminate()
    }

    pub async fn write(&mut self, chars: &str) -> anyhow::Result<()> {
        self.write_chars_internal(chars)
    }

    pub async fn resize_pty(
        &mut self,
        size: remote_exec_proto::rpc::ExecPtySize,
    ) -> anyhow::Result<()> {
        self.child.resize_pty(size)?;
        Ok(())
    }

    fn write_chars_internal(&mut self, chars: &str) -> anyhow::Result<()> {
        if chars.is_empty() {
            return Ok(());
        }

        let normalized_chars = super::pty_filter::normalize_input(chars, self.tty);

        match &mut self.child {
            SessionChild::Pty(pty) => {
                use std::io::Write;

                pty.writer.write_all(normalized_chars.as_bytes())?;
                pty.writer.flush()?;
                Ok(())
            }
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(pty) => pty.write(normalized_chars.as_ref()),
            SessionChild::Pipe(_) => anyhow::bail!(
                "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open"
            ),
        }
    }

    fn filter_output_chunk(&mut self, chunk: String) -> anyhow::Result<String> {
        let result = self
            .terminal_output_state
            .as_mut()
            .map(|state| state.filter_chunk(&chunk));
        if let Some(result) = result {
            self.write_chars_internal(&result.response)?;
            return Ok(result.output);
        }
        if let Some(sanitizer) = &mut self.sanitizer {
            return Ok(sanitizer.push(&chunk));
        }
        Ok(chunk)
    }

    fn drain_terminal_output_buffer(&mut self) -> String {
        self.terminal_output_state
            .as_mut()
            .map(super::pty_filter::TerminalOutputState::drain_pending)
            .unwrap_or_default()
    }

    fn flush_terminal_output_due(&mut self) -> String {
        self.terminal_output_state
            .as_mut()
            .map(super::pty_filter::TerminalOutputState::flush_due)
            .unwrap_or_default()
    }

    pub fn exit_code(&self) -> Option<i32> {
        self.exit_code
    }

    pub fn record_output(&mut self, chunk: &str) {
        self.transcript.push(chunk.as_bytes());
    }
}

impl Drop for LiveSession {
    fn drop(&mut self) {
        #[cfg(unix)]
        let already_exited = self.exit_watch.borrow().is_some();
        #[cfg(not(unix))]
        let already_exited = false;
        if self.exit_code.is_none() && !already_exited {
            let _ = self.child.terminate();
        }
    }
}

#[cfg(all(test, windows, feature = "winpty"))]
mod tests {
    use std::process::{Command, Stdio};

    use tokio::sync::mpsc::{UnboundedReceiver, unbounded_channel};

    use crate::exec::output;

    use super::super::child::SessionChild;
    use super::super::pty_filter::TerminalOutputState;
    use super::{LiveSession, new_live_session_with_terminal_output_state};

    fn finished_winpty_filtered_pipe_session(receiver: UnboundedReceiver<String>) -> LiveSession {
        let mut command = Command::new("cmd.exe");
        command
            .args(["/D", "/C", "exit 0"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null());

        let child = command.spawn().expect("test child should spawn");
        let mut session = new_live_session_with_terminal_output_state(
            true,
            SessionChild::Pipe(Box::new(child)),
            receiver,
            Some(TerminalOutputState::winpty()),
        );
        session.exit_code = Some(0);
        session
    }

    #[tokio::test]
    async fn read_available_after_exit_does_not_finalize_winpty_rows() {
        let (sender, receiver) = unbounded_channel();
        let mut session = finished_winpty_filtered_pipe_session(receiver);

        sender.send("open".to_string()).expect("open row");
        let mut output = session.read_available().await.expect("read open row");

        sender
            .send("\r\nnext\r\n".to_string())
            .expect("closed rows");
        drop(sender);

        output.push_str(
            &output::drain_after_exit(&mut session)
                .await
                .expect("exit drain"),
        );

        assert_eq!(output, "open\nnext\n");
    }
}
