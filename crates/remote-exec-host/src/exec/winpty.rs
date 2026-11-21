use std::ffi::OsString;
use std::path::Path;
use std::sync::{Arc, Mutex, MutexGuard};

use super::session::output_pump::{CAPTURE_QUEUE_CHUNKS, CaptureWorker};
use tokio::sync::mpsc::{Receiver, channel};
use winptyrs::{AgentBuilder, AgentFlags, Child, EnvBlock, MouseMode, Pty, PtySize, SpawnConfig};

use crate::exec::session::SpawnCommand;

const WINPTY_DEFAULT_COLS: u16 = 120;
const WINPTY_DEFAULT_ROWS: u16 = 24;
const WINPTY_OPEN_TIMEOUT_MS: u32 = 10_000;

pub(crate) struct WinptySession {
    child: Arc<Mutex<Child>>,
    pty: Mutex<Option<Pty>>,
    agent: std::os::windows::io::OwnedHandle,
}

fn lock_winpty<'a, T>(
    mutex: &'a Mutex<T>,
    name: &'static str,
) -> anyhow::Result<MutexGuard<'a, T>> {
    mutex
        .lock()
        .map_err(|_| anyhow::anyhow!("winpty {name} mutex poisoned"))
}

fn winpty_builder() -> AgentBuilder {
    AgentBuilder::new()
        .size(
            PtySize::new(WINPTY_DEFAULT_COLS, WINPTY_DEFAULT_ROWS)
                .expect("default winpty size is valid"),
        )
        .mouse_mode(MouseMode::None)
        .timeout_ms(WINPTY_OPEN_TIMEOUT_MS)
        .agent_flags(AgentFlags::COLOR_ESCAPES)
}

fn resolve_executable_for_winpty(program: &str) -> OsString {
    let path = Path::new(program);
    if path.is_absolute() || program.contains(['\\', '/']) {
        return OsString::from(program);
    }

    let candidates = executable_candidates(program);
    if let Some(path_env) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&path_env) {
            for candidate in &candidates {
                let resolved = dir.join(candidate);
                if std::fs::metadata(&resolved)
                    .map(|metadata| metadata.is_file())
                    .unwrap_or(false)
                {
                    return resolved.into_os_string();
                }
            }
        }
    }

    OsString::from(program)
}

fn executable_candidates(program: &str) -> Vec<OsString> {
    let lower = program.to_ascii_lowercase();
    if lower.ends_with(".exe")
        || lower.ends_with(".com")
        || lower.ends_with(".bat")
        || lower.ends_with(".cmd")
    {
        return vec![OsString::from(program)];
    }

    let mut candidates = vec![OsString::from(program)];
    for extension in [".exe", ".com", ".bat", ".cmd"] {
        let mut candidate = OsString::from(program);
        candidate.push(extension);
        candidates.push(candidate);
    }
    candidates
}

pub(crate) fn supports_winpty() -> anyhow::Result<()> {
    winpty_builder()
        .open()
        .map(|_| ())
        .map_err(anyhow::Error::new)
}

pub(crate) struct SpawnedWinpty {
    pub session: Arc<WinptySession>,
    pub receiver: Receiver<super::session::output_pump::CaptureResult>,
    pub worker: CaptureWorker,
    pub writer: super::session::reader::InputWriter,
    pub wake: super::session::reader::ReaderWake,
}

pub(crate) fn spawn_winpty(
    cmd: &SpawnCommand,
    cwd: &Path,
    environment: EnvBlock,
) -> anyhow::Result<SpawnedWinpty> {
    let (mut pty, writer, reader) = winpty_builder()
        .open_with_io_handles()
        .map_err(anyhow::Error::new)?;
    let agent = pty.duplicate_agent_handle()?;
    let (reader, wake) = super::session::reader::OutputReader::from_pipe(reader)?;
    let spawn = SpawnConfig::new(resolve_executable_for_winpty(&cmd.program))
        .cwd(cwd.as_os_str().to_os_string())
        .manual_output_shutdown(true);
    // Winpty forwards this string to CreateProcessW as lpCommandLine. Include argv[0]
    // so programs that rely on CRT-style argv parsing, such as Git Bash, still see
    // switches like `-c` and `-l` in argv[1..] instead of losing them into argv[0].
    let spawn = spawn.cmdline(OsString::from(cmd.windows_command_line()));
    let child = pty
        .spawn(spawn.env(environment))
        .map_err(anyhow::Error::new)?;

    let pty = Mutex::new(Some(pty));
    let child: Arc<Mutex<Child>> = Arc::new(Mutex::new(child));
    let (sender, receiver) = channel(CAPTURE_QUEUE_CHUNKS);
    // The source's post-exit deadline requests the agent's final scrape.
    // Its queued CONOUT bytes are then captured through real EOF.
    let worker = super::session::spawn_utf8_output_reader(reader, sender)?;

    Ok(SpawnedWinpty {
        session: Arc::new(WinptySession { child, pty, agent }),
        receiver,
        worker,
        writer: super::session::reader::InputWriter::from_pipe(writer),
        wake,
    })
}

impl WinptySession {
    pub(crate) fn resize(&self, size: remote_exec_proto::rpc::ExecPtySize) -> anyhow::Result<()> {
        let size = PtySize::new(size.cols, size.rows).map_err(anyhow::Error::new)?;
        lock_winpty(&self.pty, "pty")?
            .as_ref()
            .ok_or_else(|| anyhow::anyhow!("winpty is closed"))?
            .resize(size)
            .map_err(anyhow::Error::new)
    }

    pub(crate) fn with_process_handle<T>(
        &self,
        work: impl FnOnce(std::os::windows::io::BorrowedHandle<'_>) -> T,
    ) -> anyhow::Result<T> {
        use std::os::windows::io::AsHandle;
        let child = lock_winpty(&self.child, "child")?;
        Ok(work(child.as_handle()))
    }

    pub(crate) fn duplicate_process_handle(
        &self,
    ) -> anyhow::Result<std::os::windows::io::OwnedHandle> {
        Ok(lock_winpty(&self.child, "child")?.duplicate_process_handle()?)
    }

    pub(crate) fn finish_output(&self) -> anyhow::Result<()> {
        lock_winpty(&self.pty, "pty")?
            .as_ref()
            .ok_or_else(|| anyhow::anyhow!("winpty is closed"))?
            .finish_output()
            .map_err(Into::into)
    }

    pub(crate) fn close(&self) -> anyhow::Result<()> {
        // Freeing control detaches the agent normally. Do this before waiting:
        // an abandoned reader may already have closed CONOUT and FinishOutput
        // might not have been accepted.
        drop(lock_winpty(&self.pty, "pty")?.take());
        use std::os::windows::io::AsRawHandle;
        use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
        use windows_sys::Win32::System::Threading::{INFINITE, WaitForSingleObject};
        if unsafe { WaitForSingleObject(self.agent.as_raw_handle(), INFINITE) } != WAIT_OBJECT_0 {
            return Err(std::io::Error::last_os_error().into());
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use std::ffi::OsString;

    use crate::exec::session::SpawnCommand;

    #[test]
    fn spawn_command_line_quotes_each_argument_for_winpty_spawn() {
        let cmd = SpawnCommand::from_argv(&[
            "bash.exe".to_string(),
            "-c".to_string(),
            "printf ok".to_string(),
        ])
        .unwrap();

        assert_eq!(
            OsString::from(cmd.windows_command_line()),
            OsString::from(r#"bash.exe -c "printf ok""#)
        );
    }

    #[test]
    fn spawn_command_line_quotes_whole_argv_for_winpty_spawn() {
        let cmd = SpawnCommand::from_argv(&[
            "pwsh.exe".to_string(),
            "plain".to_string(),
            "two words".to_string(),
            r#"quote "mark""#.to_string(),
            r#"C:\Program Files\Test Folder\"#.to_string(),
        ])
        .unwrap();

        assert_eq!(
            OsString::from(cmd.windows_command_line()),
            OsString::from(
                r#"pwsh.exe plain "two words" "quote \"mark\"" "C:\Program Files\Test Folder\\""#,
            )
        );
    }

    #[test]
    fn spawn_command_line_appends_cmd_raw_tail_for_winpty_spawn() {
        let cmd = SpawnCommand {
            program: "cmd.exe".to_string(),
            argv0: None,
            args: vec![
                "/D".to_string(),
                "/C".to_string(),
                r#"echo "A & B""#.to_string(),
            ],
            windows_raw_arg_tail: Some(r#"/D /C echo "A & B""#.to_string()),
        };

        assert_eq!(
            OsString::from(cmd.windows_command_line()),
            OsString::from(r#"cmd.exe /D /C echo "A & B""#)
        );
    }
}
