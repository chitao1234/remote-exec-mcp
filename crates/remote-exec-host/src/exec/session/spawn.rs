use anyhow::Context;
#[cfg(not(windows))]
use std::io::Read;
#[cfg(unix)]
use std::os::unix::process::CommandExt;
#[cfg(windows)]
use std::os::windows::process::CommandExt;
use std::process::{Command, Stdio};
#[cfg(not(any(unix, windows)))]
use std::sync::Mutex as StdMutex;

#[cfg(not(windows))]
use portable_pty::PtySystem;
use portable_pty::{CommandBuilder, NativePtySystem};
use tokio::sync::mpsc::{Sender, channel};

use crate::config::{ProcessEnvironment, WindowsPtyBackendOverride};
use crate::exec::replay_log::ReplayLog;
use crate::exec::replay_root::ReplayRoot;

use super::capability::default_pty_size;
#[cfg(not(windows))]
use super::capability::supports_pty;
use super::child::{PtySession, SessionChild};
use super::live::{LiveSession, new_live_session};
#[cfg(windows)]
use super::output_pump::spawn_capture_task;
#[cfg(not(windows))]
use super::output_pump::spawn_capture_worker;
use super::output_pump::{CAPTURE_QUEUE_CHUNKS, CaptureResult, CaptureWorker, SessionWriter};
use remote_exec_util::panic_message;

#[cfg(any(unix, windows))]
type CaptureReader = super::reader::OutputReader;
#[cfg(not(any(unix, windows)))]
type CaptureReader = Box<dyn Read + Send>;

const PIPE_OUTPUT_READ_BUFFER_SIZE: usize = 32 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SpawnCommand {
    pub program: String,
    pub argv0: Option<String>,
    pub args: Vec<String>,
    pub windows_raw_arg_tail: Option<String>,
}

impl SpawnCommand {
    pub fn from_argv(argv: &[String]) -> anyhow::Result<Self> {
        anyhow::ensure!(!argv.is_empty(), "spawn command argv must not be empty");
        Ok(Self {
            program: argv[0].clone(),
            argv0: None,
            args: argv[1..].to_vec(),
            windows_raw_arg_tail: None,
        })
    }

    pub fn argv(&self) -> Vec<String> {
        std::iter::once(self.program.clone())
            .chain(self.args.iter().cloned())
            .collect()
    }

    pub fn windows_command_line(&self) -> String {
        if let Some(raw_arg_tail) = &self.windows_raw_arg_tail {
            let mut line = quote_windows_argument(&self.program);
            if !raw_arg_tail.is_empty() {
                line.push(' ');
                line.push_str(raw_arg_tail);
            }
            line
        } else {
            command_line_from_argv(&self.argv())
        }
    }
}

fn command_line_from_argv(args: &[String]) -> String {
    args.iter()
        .map(|arg| quote_windows_argument(arg))
        .collect::<Vec<_>>()
        .join(" ")
}

fn quote_windows_argument(arg: &str) -> String {
    if arg.is_empty() {
        return "\"\"".to_string();
    }
    if !arg.chars().any(|ch| matches!(ch, ' ' | '\t' | '"')) {
        return arg.to_string();
    }

    let mut quoted = String::from("\"");
    let mut backslashes = 0;

    for ch in arg.chars() {
        match ch {
            '\\' => backslashes += 1,
            '"' => {
                quoted.push_str(&"\\".repeat(backslashes * 2 + 1));
                quoted.push('"');
                backslashes = 0;
            }
            _ => {
                quoted.push_str(&"\\".repeat(backslashes));
                backslashes = 0;
                quoted.push(ch);
            }
        }
    }

    quoted.push_str(&"\\".repeat(backslashes * 2));
    quoted.push('"');
    quoted
}

pub fn spawn_with_windows_pty_backend_override(
    cmd: &SpawnCommand,
    cwd: &std::path::Path,
    tty: bool,
    windows_pty_backend_override: Option<WindowsPtyBackendOverride>,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    if tty {
        #[cfg(windows)]
        {
            super::windows::spawn_tty_session(
                cmd,
                cwd,
                windows_pty_backend_override,
                environment,
                replay_root,
            )
        }

        #[cfg(not(windows))]
        {
            let _ = windows_pty_backend_override;
            anyhow::ensure!(supports_pty(), "tty is not supported on this host");
            spawn_pty(cmd, cwd, environment, replay_root)
        }
    } else {
        spawn_pipe(cmd, cwd, environment, replay_root)
    }
}

#[allow(dead_code, reason = "exercised through exec session tests")]
pub fn spawn(
    cmd: &[String],
    cwd: &std::path::Path,
    tty: bool,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    let cmd = SpawnCommand::from_argv(cmd)?;
    spawn_with_windows_pty_backend_override(&cmd, cwd, tty, None, environment, replay_root)
}

#[cfg(test)]
pub(crate) fn spawn_test_session(
    cmd: &[String],
    cwd: &std::path::Path,
    tty: bool,
    environment: &ProcessEnvironment,
) -> anyhow::Result<LiveSession> {
    spawn(cmd, cwd, tty, environment, &test_replay_root())
}

#[cfg(test)]
pub(crate) fn test_replay_root() -> ReplayRoot {
    use std::sync::OnceLock;

    static ROOT: OnceLock<(tempfile::TempDir, ReplayRoot)> = OnceLock::new();
    ROOT.get_or_init(|| {
        let tempdir = tempfile::tempdir().expect("test replay root");
        let replay = ReplayRoot::new(
            crate::config::ExecReplayConfig {
                dir: tempdir.path().to_path_buf(),
                ..Default::default()
            },
            "test-daemon".to_string(),
        );
        (tempdir, replay)
    })
    .1
    .clone()
}

#[cfg(test)]
pub(crate) fn test_replay_log() -> ReplayLog {
    test_replay_root().open().expect("test replay log")
}

fn open_replay(replay_root: &ReplayRoot) -> anyhow::Result<ReplayLog> {
    replay_root.open().context("failed to open exec replay log")
}

#[cfg(windows)]
pub async fn windows_pty_debug_report(cmd: &SpawnCommand, cwd: &std::path::Path) -> String {
    super::windows::debug_report(cmd, cwd).await
}

pub(super) fn spawn_pty(
    cmd: &SpawnCommand,
    cwd: &std::path::Path,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    let replay = open_replay(replay_root)?;
    #[cfg(not(windows))]
    let pty = NativePtySystem::default().openpty(default_pty_size())?;
    #[cfg(windows)]
    let (reader, writer, reader_wake) = super::reader::output_pipe()?;
    #[cfg(windows)]
    let (input, input_writer) = super::reader::input_pipe()?;
    #[cfg(windows)]
    let pty = NativePtySystem::default().openpty_with_input_output(
        default_pty_size(),
        input,
        reader.clone_pipe()?,
        writer,
    )?;
    let mut builder = CommandBuilder::new(&cmd.program);
    if let Some(argv0) = &cmd.argv0 {
        builder.arg0(argv0);
    }
    #[cfg(windows)]
    if let Some(raw_arg_tail) = &cmd.windows_raw_arg_tail {
        builder.raw_arg(raw_arg_tail);
    } else {
        for arg in &cmd.args {
            builder.arg(arg);
        }
    }
    #[cfg(not(windows))]
    {
        for arg in &cmd.args {
            builder.arg(arg);
        }
    }
    builder.cwd(cwd);
    super::environment::apply_overlay_builder(&mut builder, environment);

    let child = pty.slave.spawn_command(builder)?;
    // Guard the setup between successful spawn and installation in the source.
    let native = SessionChild::Pty(PtySession {
        child,
        master: pty.master,
    });
    let mut launch = super::process::LaunchGuard::new(&native)?;
    #[cfg(not(windows))]
    let SessionChild::Pty(pty) = &native else {
        unreachable!()
    };
    #[cfg(unix)]
    let (writer, reader, reader_wake) = {
        use std::os::fd::{FromRawFd, OwnedFd};
        let fd = pty
            .master
            .as_raw_fd()
            .ok_or_else(|| anyhow::anyhow!("PTY does not expose its descriptor"))?;
        let duplicate = unsafe { nix::libc::fcntl(fd, nix::libc::F_DUPFD_CLOEXEC, 0) };
        if duplicate < 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        let owned = unsafe { OwnedFd::from_raw_fd(duplicate) };
        let (reader, wake) = super::reader::OutputReader::from_fd(owned)?;
        (SessionWriter::unix_pty(reader.shared_fd()), reader, wake)
    };
    #[cfg(windows)]
    let writer = SessionWriter::windows_pty(input_writer);
    #[cfg(not(any(unix, windows)))]
    let writer = SessionWriter::pty(pty.master.take_writer()?);
    #[cfg(not(any(unix, windows)))]
    let reader = pty.master.try_clone_reader()?;
    let (sender, receiver) = channel(CAPTURE_QUEUE_CHUNKS);
    let reader = spawn_output_reader(reader, sender)?;

    launch.installed(); // new_live_session takes over launch-failure responsibility.
    let session = new_live_session(true, native, writer, receiver, replay)?;
    session.output_handle().add_worker(reader);
    #[cfg(any(unix, windows))]
    session
        .output_handle()
        .set_reader_cancel(move || reader_wake.cancel());
    Ok(session)
}

fn spawn_pipe(
    cmd: &SpawnCommand,
    cwd: &std::path::Path,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    let replay = open_replay(replay_root)?;
    #[cfg(not(windows))]
    let (reader, writer) = os_pipe::pipe()?;
    #[cfg(windows)]
    let (reader, writer, reader_wake) = super::reader::output_pipe()?;
    #[cfg(unix)]
    let (reader, reader_wake) = {
        use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
        let fd = unsafe { OwnedFd::from_raw_fd(reader.into_raw_fd()) };
        super::reader::OutputReader::from_fd(fd)?
    };
    let stderr = writer.try_clone()?;
    let mut command = Command::new(&cmd.program);
    command
        .current_dir(cwd)
        .stdin(Stdio::null())
        .stdout(Stdio::from(writer))
        .stderr(Stdio::from(stderr));
    #[cfg(windows)]
    if let Some(raw_arg_tail) = &cmd.windows_raw_arg_tail {
        command.raw_arg(raw_arg_tail);
    } else {
        command.args(&cmd.args);
    }
    #[cfg(not(windows))]
    command.args(&cmd.args);
    #[cfg(unix)]
    if let Some(argv0) = &cmd.argv0 {
        command.arg0(argv0);
    }
    super::environment::apply_overlay_std_command(&mut command, environment);
    #[cfg(unix)]
    unsafe {
        command.pre_exec(|| {
            let result = nix::libc::setpgid(0, 0);
            if result == 0 {
                Ok(())
            } else {
                Err(std::io::Error::last_os_error())
            }
        });
    }
    let child = command.spawn()?;
    let (sender, receiver) = channel(CAPTURE_QUEUE_CHUNKS);
    let session = new_live_session(
        false,
        SessionChild::Pipe(Box::new(child)),
        SessionWriter::Closed,
        receiver,
        replay,
    )?;

    session
        .output_handle()
        .add_worker(spawn_output_reader(reader, sender)?);
    #[cfg(any(unix, windows))]
    session
        .output_handle()
        .set_reader_cancel(move || reader_wake.cancel());

    Ok(session)
}

fn spawn_output_reader(
    reader: CaptureReader,
    sender: Sender<CaptureResult>,
) -> std::io::Result<CaptureWorker> {
    spawn_decoded_reader(reader, sender, PipeDecoder::new())
}

#[cfg(all(windows, feature = "winpty"))]
pub(crate) fn spawn_utf8_output_reader(
    reader: CaptureReader,
    sender: Sender<CaptureResult>,
) -> std::io::Result<CaptureWorker> {
    spawn_decoded_reader(reader, sender, Utf8PipeDecoder::new())
}

trait CaptureDecoder {
    fn push(&mut self, bytes: &[u8]) -> Option<String>;
    fn finish(&mut self) -> Option<String>;
}

fn spawn_decoded_reader<D>(
    mut reader: CaptureReader,
    sender: Sender<CaptureResult>,
    mut decoder: D,
) -> std::io::Result<CaptureWorker>
where
    D: CaptureDecoder + Send + 'static,
{
    #[cfg(windows)]
    return Ok(spawn_capture_task(async move {
        use futures_util::FutureExt;
        use std::panic::AssertUnwindSafe;
        let result = AssertUnwindSafe(async {
            // This allocation stays stable while the kernel owns OVERLAPPED I/O.
            let mut buffer = vec![0u8; PIPE_OUTPUT_READ_BUFFER_SIZE].into_boxed_slice();
            loop {
                let (chunk, eof) = match reader.read(&mut buffer).await {
                    Ok(0) => (decoder.finish(), true),
                    Ok(count) => (decoder.push(&buffer[..count]), false),
                    Err(error)
                        if error.kind() == std::io::ErrorKind::Interrupted
                            && reader.is_cancelled() =>
                    {
                        (decoder.finish(), true)
                    }
                    Err(error) => return Err(error),
                };
                if let Some(chunk) = chunk {
                    if sender.send(Ok(chunk)).await.is_err() {
                        return Ok(());
                    }
                }
                if eof {
                    return Ok(());
                }
            }
        })
        .catch_unwind()
        .await;
        let error = match result {
            Ok(Ok(())) => return,
            Ok(Err(error)) => capture_read_error(error),
            Err(panic) => capture_reader_panic(panic.as_ref()),
        };
        let _ = sender.send(Err(error)).await;
    }));
    #[cfg(not(windows))]
    spawn_capture_worker("remote-exec-output-reader", move || {
        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            capture_blocking_reader(&mut reader, &sender, &mut decoder)
        }));
        let error = match result {
            Ok(Ok(())) => return,
            Ok(Err(error)) => capture_read_error(error),
            Err(panic) => capture_reader_panic(panic.as_ref()),
        };
        let _ = sender.blocking_send(Err(error));
    })
}

fn capture_read_error(error: std::io::Error) -> crate::HostRpcError {
    crate::HostRpcError::internal(
        remote_exec_proto::rpc::RpcErrorCode::FileReadFailed,
        format!("reading native exec output failed: {error}"),
    )
    .with_operation("exec_capture")
}

fn capture_reader_panic(panic: &(dyn std::any::Any + Send)) -> crate::HostRpcError {
    crate::HostRpcError::internal(
        remote_exec_proto::rpc::RpcErrorCode::Internal,
        format!("exec output reader panicked: {}", panic_message(panic)),
    )
    .with_operation("exec_capture")
}

#[cfg(not(windows))]
fn capture_blocking_reader<R: Read, D: CaptureDecoder>(
    reader: &mut R,
    sender: &Sender<CaptureResult>,
    decoder: &mut D,
) -> std::io::Result<()> {
    let mut buffer = [0u8; PIPE_OUTPUT_READ_BUFFER_SIZE];
    loop {
        match reader.read(&mut buffer) {
            Ok(0) => {
                if let Some(chunk) = decoder.finish() {
                    let _ = sender.blocking_send(Ok(chunk));
                }
                return Ok(());
            }
            Ok(read) => {
                if let Some(chunk) = decoder.push(&buffer[..read]) {
                    if sender.blocking_send(Ok(chunk)).is_err() {
                        return Ok(());
                    }
                }
            }
            Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error),
        }
    }
}

#[cfg(not(windows))]
type PipeDecoder = Utf8PipeDecoder;

#[cfg(windows)]
mod windows_pipe_decoder;
#[cfg(windows)]
use windows_pipe_decoder::WindowsPipeDecoder as PipeDecoder;

#[cfg(any(not(windows), feature = "winpty", test))]
struct Utf8PipeDecoder {
    pending: Vec<u8>,
}

#[cfg(any(not(windows), feature = "winpty", test))]
impl Utf8PipeDecoder {
    fn new() -> Self {
        Self {
            pending: Vec::new(),
        }
    }

    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        decode_utf8_lossy_stream_chunk(&mut self.pending, bytes, false)
    }

    fn finish(&mut self) -> Option<String> {
        decode_utf8_lossy_stream_chunk(&mut self.pending, &[], true)
    }
}

#[cfg(any(not(windows), feature = "winpty", test))]
impl CaptureDecoder for Utf8PipeDecoder {
    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        Utf8PipeDecoder::push(self, bytes)
    }
    fn finish(&mut self) -> Option<String> {
        Utf8PipeDecoder::finish(self)
    }
}

#[cfg(test)]
mod tests {
    #[cfg(unix)]
    #[tokio::test]
    async fn native_capture_reads_across_idle_gaps_and_cancels_before_pipe_eof() {
        use std::io::Write;
        use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
        use std::time::Duration;

        let (reader, mut writer) = os_pipe::pipe().unwrap();
        let fd = unsafe { OwnedFd::from_raw_fd(reader.into_raw_fd()) };
        let (reader, wake) = super::super::reader::OutputReader::from_fd(fd).unwrap();
        let (sender, mut receiver) = tokio::sync::mpsc::channel(1);
        let mut worker = super::spawn_output_reader(reader, sender).unwrap();
        for text in ["first", "later"] {
            writer.write_all(text.as_bytes()).unwrap();
            let received = tokio::time::timeout(Duration::from_secs(2), receiver.recv())
                .await
                .unwrap();
            assert_eq!(received.unwrap().unwrap(), text);
            tokio::time::sleep(Duration::from_millis(30)).await;
        }
        wake.cancel();
        tokio::time::timeout(Duration::from_secs(2), worker.join())
            .await
            .unwrap()
            .unwrap();
        assert!(receiver.recv().await.is_none());
        // EOF is deliberately unavailable until after the physical reader joined.
        drop(writer);
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn native_reader_errors_and_panics_are_delivered_before_eof() {
        use std::os::fd::OwnedFd;
        use std::time::Duration;
        let root = tempfile::tempdir().unwrap();
        for panics in [false, true] {
            let path = root.path().join(if panics { "panic" } else { "writeonly" });
            std::fs::write(&path, b"visible").unwrap();
            let file = if panics {
                std::fs::File::open(&path).unwrap()
            } else {
                std::fs::OpenOptions::new().write(true).open(&path).unwrap()
            };
            let owned: OwnedFd = file.into();
            let (reader, _wake) = super::super::reader::OutputReader::from_fd(owned).unwrap();
            struct Decoder(bool);
            impl super::CaptureDecoder for Decoder {
                fn push(&mut self, _: &[u8]) -> Option<String> {
                    assert!(!self.0, "reader decoder panic");
                    None
                }
                fn finish(&mut self) -> Option<String> {
                    None
                }
            }
            let (sender, mut receiver) = tokio::sync::mpsc::channel(1);
            let mut worker = super::spawn_decoded_reader(reader, sender, Decoder(panics)).unwrap();
            let failure = tokio::time::timeout(Duration::from_secs(2), receiver.recv())
                .await
                .unwrap()
                .unwrap()
                .unwrap_err();
            assert_eq!(failure.operation.as_deref(), Some("exec_capture"));
            if panics {
                assert_eq!(failure.code.as_str(), "internal_error");
                assert!(failure.message.contains("reader decoder panic"));
            } else {
                assert_eq!(failure.code.as_str(), "file_read_failed");
                assert!(failure.message.contains("Bad file descriptor"));
            }
            assert!(receiver.recv().await.is_none());
            worker.join().await.unwrap();
        }
    }

    use super::{SpawnCommand, command_line_from_argv, quote_windows_argument};

    #[test]
    fn quote_windows_argument_leaves_simple_arguments_unchanged() {
        assert_eq!(quote_windows_argument("plain"), "plain");
        assert_eq!(quote_windows_argument(r#"C:\Tools\bin"#), r#"C:\Tools\bin"#);
    }

    #[test]
    fn quote_windows_argument_quotes_whitespace_and_embedded_quotes() {
        assert_eq!(quote_windows_argument("two words"), r#""two words""#);
        assert_eq!(
            quote_windows_argument(r#"quote "mark""#),
            r#""quote \"mark\"""#
        );
    }

    #[test]
    fn quote_windows_argument_doubles_trailing_backslashes_before_closing_quote() {
        assert_eq!(
            quote_windows_argument(r#"C:\Program Files\Test Folder\"#),
            r#""C:\Program Files\Test Folder\\""#,
        );
    }

    #[test]
    fn command_line_from_argv_quotes_each_argument_for_windows_spawn() {
        assert_eq!(
            command_line_from_argv(&[
                "bash.exe".to_string(),
                "-c".to_string(),
                "printf ok".to_string(),
            ]),
            r#"bash.exe -c "printf ok""#
        );
    }

    #[test]
    fn command_line_from_argv_quotes_whole_argv_for_windows_spawn() {
        assert_eq!(
            command_line_from_argv(&[
                "pwsh.exe".to_string(),
                "plain".to_string(),
                "two words".to_string(),
                r#"quote "mark""#.to_string(),
                r#"C:\Program Files\Test Folder\"#.to_string(),
            ]),
            r#"pwsh.exe plain "two words" "quote \"mark\"" "C:\Program Files\Test Folder\\""#,
        );
    }

    #[test]
    fn windows_command_line_appends_raw_arg_tail_verbatim() {
        let cmd = SpawnCommand {
            program: "cmd.exe".to_string(),
            argv0: None,
            args: vec![
                "/D".to_string(),
                "/C".to_string(),
                r#"cmd /c "echo hello world""#.to_string(),
            ],
            windows_raw_arg_tail: Some(r#"/D /C cmd /c "echo hello world""#.to_string()),
        };

        assert_eq!(
            cmd.windows_command_line(),
            r#"cmd.exe /D /C cmd /c "echo hello world""#
        );
    }
}

fn complete_utf8_lossy_prefix_len(bytes: &[u8]) -> usize {
    let mut offset = 0;
    loop {
        match std::str::from_utf8(&bytes[offset..]) {
            Ok(_) => return bytes.len(),
            Err(err) => {
                let invalid_at = offset + err.valid_up_to();
                match err.error_len() {
                    Some(error_len) => offset = invalid_at + error_len,
                    None => return invalid_at,
                }
            }
        }
    }
}

fn decode_utf8_lossy_stream_chunk(
    pending: &mut Vec<u8>,
    bytes: &[u8],
    flush: bool,
) -> Option<String> {
    if pending.is_empty() {
        let complete = if flush {
            bytes.len()
        } else {
            complete_utf8_lossy_prefix_len(bytes)
        };
        pending.extend_from_slice(&bytes[complete..]);
        return (complete != 0).then(|| String::from_utf8_lossy(&bytes[..complete]).into_owned());
    }
    pending.extend_from_slice(bytes);
    if pending.is_empty() {
        return None;
    }

    let complete_len = if flush {
        pending.len()
    } else {
        complete_utf8_lossy_prefix_len(pending)
    };
    if complete_len == 0 {
        return None;
    }

    let output = String::from_utf8_lossy(&pending[..complete_len]).into_owned();
    pending.drain(..complete_len);
    Some(output)
}

#[cfg(test)]
mod exec_pipe_decoder_tests {
    use super::Utf8PipeDecoder;

    #[test]
    fn split_multibyte_codepoint_is_emitted_once() {
        let mut decoder = Utf8PipeDecoder::new();

        assert_eq!(decoder.push(&[0xe4, 0xbd]), None);
        assert_eq!(decoder.push(&[0xa0]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn invalid_complete_sequence_is_lossy_but_trailing_prefix_is_preserved() {
        let mut decoder = Utf8PipeDecoder::new();

        assert_eq!(
            decoder.push(&[0xff, b'a', 0xf0, 0x9f]),
            Some("\u{fffd}a".to_string())
        );
        assert_eq!(decoder.push(&[0x98, 0x80]), Some("😀".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn unfinished_sequence_is_replaced_on_finish() {
        let mut decoder = Utf8PipeDecoder::new();

        assert_eq!(decoder.push(&[b'a', 0xe4, 0xbd]), Some("a".to_string()));
        assert_eq!(decoder.finish(), Some("\u{fffd}".to_string()));
    }
}
