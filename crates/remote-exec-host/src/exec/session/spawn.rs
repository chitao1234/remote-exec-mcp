#[cfg(not(any(unix, windows)))]
use std::io::Read;
#[cfg(unix)]
use std::os::unix::process::CommandExt;
#[cfg(windows)]
use std::os::windows::process::CommandExt;
use std::process::{Command, Stdio};
#[cfg(not(any(unix, windows)))]
use std::sync::Mutex as StdMutex;
#[cfg(windows)]
use std::sync::atomic::{AtomicBool, Ordering};
#[cfg(unix)]
use tokio::io::AsyncReadExt;

#[cfg(not(windows))]
use portable_pty::PtySystem;
use portable_pty::{CommandBuilder, NativePtySystem};
use tokio::sync::mpsc::{Sender, channel};
#[cfg(windows)]
use windows_sys::Win32::Foundation::ERROR_INVALID_FLAGS;
#[cfg(windows)]
use windows_sys::Win32::Globalization::{
    CPINFO, GetACP, GetCPInfo, GetOEMCP, MB_ERR_INVALID_CHARS, MultiByteToWideChar,
};
#[cfg(windows)]
use windows_sys::Win32::System::Console::GetConsoleOutputCP;

use crate::config::{ProcessEnvironment, WindowsPtyBackendOverride};
use crate::exec::replay_log::ReplayLog;
use crate::exec::replay_root::ReplayRoot;

use super::capability::default_pty_size;
#[cfg(not(windows))]
use super::capability::supports_pty;
use super::child::{PtySession, SessionChild};
use super::live::{LiveSession, new_live_session};
#[cfg(any(unix, windows))]
use super::output_pump::spawn_capture_task;
#[cfg(not(any(unix, windows)))]
use super::output_pump::spawn_capture_worker;
use super::output_pump::{CAPTURE_QUEUE_CHUNKS, CaptureWorker, SessionWriter};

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
    session_id: &str,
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
                session_id,
            )
        }

        #[cfg(not(windows))]
        {
            let _ = windows_pty_backend_override;
            anyhow::ensure!(supports_pty(), "tty is not supported on this host");
            spawn_pty(cmd, cwd, environment, replay_root, session_id)
        }
    } else {
        spawn_pipe(cmd, cwd, environment, replay_root, session_id)
    }
}

#[allow(dead_code, reason = "exercised through exec session tests")]
pub fn spawn(
    cmd: &[String],
    cwd: &std::path::Path,
    tty: bool,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
    session_id: &str,
) -> anyhow::Result<LiveSession> {
    let cmd = SpawnCommand::from_argv(cmd)?;
    spawn_with_windows_pty_backend_override(
        &cmd,
        cwd,
        tty,
        None,
        environment,
        replay_root,
        session_id,
    )
}

#[cfg(test)]
pub(crate) fn spawn_test_session(
    cmd: &[String],
    cwd: &std::path::Path,
    tty: bool,
    environment: &ProcessEnvironment,
) -> anyhow::Result<LiveSession> {
    spawn(
        cmd,
        cwd,
        tty,
        environment,
        &test_replay_root(),
        &crate::ids::new_exec_session_id(),
    )
}

#[cfg(test)]
pub(crate) fn test_replay_root() -> ReplayRoot {
    use std::sync::OnceLock;

    static ROOT: OnceLock<tempfile::TempDir> = OnceLock::new();
    let tempdir = ROOT.get_or_init(|| tempfile::tempdir().expect("test replay root"));
    ReplayRoot::new(
        crate::config::ExecReplayConfig {
            dir: tempdir.path().to_path_buf(),
            ..Default::default()
        },
        "test-daemon".to_string(),
        "inst_test".to_string(),
    )
}

#[cfg(test)]
pub(crate) fn test_replay_log() -> ReplayLog {
    test_replay_root()
        .open(&crate::ids::new_exec_session_id())
        .expect("test replay log")
}

fn open_replay(replay_root: &ReplayRoot, session_id: &str) -> anyhow::Result<ReplayLog> {
    replay_root
        .open(session_id)
        .map_err(|error| anyhow::anyhow!("failed to open exec replay log: {error}"))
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
    session_id: &str,
) -> anyhow::Result<LiveSession> {
    let replay = open_replay(replay_root, session_id)?;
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
    let (writer, reader) = {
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
        let reader = super::reader::OutputReader::from_fd(owned)?;
        (SessionWriter::unix_pty(reader.shared_fd()), reader)
    };
    #[cfg(windows)]
    let writer = SessionWriter::windows_pty(input_writer);
    #[cfg(not(any(unix, windows)))]
    let writer = SessionWriter::pty(pty.master.take_writer()?);
    #[cfg(not(any(unix, windows)))]
    let reader = pty.master.try_clone_reader()?;
    let (sender, receiver) = channel(CAPTURE_QUEUE_CHUNKS);
    #[cfg(unix)]
    let reader_wake = tokio_util::sync::CancellationToken::new();
    let reader = spawn_output_reader(
        reader,
        sender,
        #[cfg(unix)]
        reader_wake.clone(),
    )?;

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
    session_id: &str,
) -> anyhow::Result<LiveSession> {
    let replay = open_replay(replay_root, session_id)?;
    #[cfg(not(windows))]
    let (reader, writer) = os_pipe::pipe()?;
    #[cfg(windows)]
    let (reader, writer, reader_wake) = super::reader::output_pipe()?;
    #[cfg(unix)]
    let reader = {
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

    #[cfg(unix)]
    let reader_wake = tokio_util::sync::CancellationToken::new();
    session.output_handle().add_worker(spawn_output_reader(
        reader,
        sender,
        #[cfg(unix)]
        reader_wake.clone(),
    )?);
    #[cfg(any(unix, windows))]
    session
        .output_handle()
        .set_reader_cancel(move || reader_wake.cancel());

    Ok(session)
}

fn spawn_output_reader(
    reader: CaptureReader,
    sender: Sender<String>,
    #[cfg(unix)] cancel: tokio_util::sync::CancellationToken,
) -> std::io::Result<CaptureWorker> {
    spawn_decoded_reader(
        reader,
        sender,
        PipeDecoder::new(),
        #[cfg(unix)]
        cancel,
    )
}

#[cfg(all(windows, feature = "winpty"))]
pub(crate) fn spawn_utf8_output_reader(
    reader: CaptureReader,
    sender: Sender<String>,
) -> std::io::Result<CaptureWorker> {
    spawn_decoded_reader(reader, sender, Utf8PipeDecoder::new())
}

trait CaptureDecoder {
    fn push(&mut self, bytes: &[u8]) -> Option<String>;
    fn finish(&mut self) -> Option<String>;
}

fn spawn_decoded_reader<D>(
    mut reader: CaptureReader,
    sender: Sender<String>,
    mut decoder: D,
    #[cfg(unix)] cancel: tokio_util::sync::CancellationToken,
) -> std::io::Result<CaptureWorker>
where
    D: CaptureDecoder + Send + 'static,
{
    #[cfg(any(unix, windows))]
    return Ok(spawn_capture_task(async move {
        // Allocate when the task first runs; the suspended future only owns the
        // buffer handle. Its fixed allocation also stays stable during Windows
        // OVERLAPPED reads and their cancellation completion.
        let mut buffer = vec![0u8; PIPE_OUTPUT_READ_BUFFER_SIZE].into_boxed_slice();
        loop {
            #[cfg(windows)]
            let read = reader.read(&mut buffer).await;
            #[cfg(unix)]
            let read = tokio::select! {
                biased;
                _ = cancel.cancelled() => Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "exec output drain ended")),
                read = reader.read(&mut buffer) => read,
            };
            let (chunk, eof) = match read {
                Ok(0) | Err(_) => (decoder.finish(), true),
                Ok(count) => (decoder.push(&buffer[..count]), false),
            };
            if let Some(chunk) = chunk {
                if sender.send(chunk).await.is_err() {
                    return;
                }
            }
            if eof {
                return;
            }
        }
    }));
    #[cfg(not(any(unix, windows)))]
    spawn_capture_worker("remote-exec-output-reader", move || {
        let mut buffer = [0u8; PIPE_OUTPUT_READ_BUFFER_SIZE];
        loop {
            match reader.read(&mut buffer) {
                Ok(0) => {
                    if let Some(chunk) = decoder.finish() {
                        let _ = sender.blocking_send(chunk);
                    }
                    break;
                }
                Ok(read) => {
                    let Some(chunk) = decoder.push(&buffer[..read]) else {
                        continue;
                    };
                    if sender.blocking_send(chunk).is_err() {
                        break;
                    }
                }
                Err(_) => {
                    if let Some(chunk) = decoder.finish() {
                        let _ = sender.blocking_send(chunk);
                    }
                    break;
                }
            }
        }
    })
}

#[cfg(not(windows))]
type PipeDecoder = Utf8PipeDecoder;

#[cfg(windows)]
type PipeDecoder = WindowsPipeDecoder;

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

#[cfg(windows)]
struct WindowsPipeDecoder {
    primary_code_page: u32,
    fallback_code_page: u32,
    pending: Vec<u8>,
}

#[cfg(windows)]
impl CaptureDecoder for WindowsPipeDecoder {
    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        WindowsPipeDecoder::push(self, bytes)
    }
    fn finish(&mut self) -> Option<String> {
        WindowsPipeDecoder::finish(self)
    }
}

#[cfg(windows)]
impl WindowsPipeDecoder {
    fn new() -> Self {
        unsafe { Self::with_code_pages(windows_pipe_primary_code_page(), GetACP()) }
    }

    fn with_code_pages(primary_code_page: u32, fallback_code_page: u32) -> Self {
        Self {
            primary_code_page,
            fallback_code_page,
            pending: Vec::new(),
        }
    }

    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        self.decode_chunk(bytes, false)
    }

    fn finish(&mut self) -> Option<String> {
        self.decode_chunk(&[], true)
    }

    fn decode_chunk(&mut self, bytes: &[u8], flush: bool) -> Option<String> {
        self.pending.extend_from_slice(bytes);
        if self.pending.is_empty() {
            return None;
        }

        let mut raw = std::mem::take(&mut self.pending);
        if !flush {
            carry_incomplete_windows_code_page_suffix(
                self.primary_code_page,
                &mut raw,
                &mut self.pending,
            );
            if raw.is_empty() {
                return None;
            }
        }

        let output = match utf8_from_windows_code_page(self.primary_code_page, &raw) {
            Ok(output) => output,
            Err(primary_err) => {
                log_windows_console_ansi_fallback_once(&primary_err);
                match utf8_from_windows_code_page(self.fallback_code_page, &raw) {
                    Ok(output) => output,
                    Err(fallback_err) => {
                        log_windows_console_utf8_fallback_once(&fallback_err);
                        raw.extend_from_slice(&self.pending);
                        self.pending.clear();
                        return decode_utf8_lossy_stream_chunk(&mut self.pending, &raw, flush);
                    }
                }
            }
        };
        Some(output)
    }
}

#[cfg(windows)]
fn windows_pipe_primary_code_page() -> u32 {
    let console_output_code_page = unsafe { GetConsoleOutputCP() };
    if console_output_code_page != 0 {
        console_output_code_page
    } else {
        unsafe { GetOEMCP() }
    }
}

#[cfg(windows)]
fn carry_incomplete_windows_code_page_suffix(
    code_page: u32,
    raw: &mut Vec<u8>,
    carry: &mut Vec<u8>,
) {
    let Some(max_char_size) = windows_code_page_max_char_size(code_page) else {
        return;
    };

    if windows_code_page_decodes(code_page, raw) {
        return;
    }

    let max_suffix = raw.len().min(max_char_size - 1);
    for suffix_size in 1..=max_suffix {
        let prefix_size = raw.len() - suffix_size;
        if prefix_size == 0 || windows_code_page_decodes(code_page, &raw[..prefix_size]) {
            carry.extend_from_slice(&raw[prefix_size..]);
            raw.truncate(prefix_size);
            return;
        }
    }
}

#[cfg(windows)]
fn windows_code_page_max_char_size(code_page: u32) -> Option<usize> {
    let mut info = CPINFO {
        MaxCharSize: 0,
        DefaultChar: [0; 2],
        LeadByte: [0; 12],
    };
    if unsafe { GetCPInfo(code_page, &mut info) } == 0 {
        return None;
    }
    let max_char_size = info.MaxCharSize as usize;
    (max_char_size > 1).then_some(max_char_size)
}

#[cfg(windows)]
fn windows_code_page_decodes(code_page: u32, raw: &[u8]) -> bool {
    if raw.is_empty() {
        return true;
    }

    match wide_len_from_windows_code_page(code_page, MB_ERR_INVALID_CHARS, raw) {
        Ok(_) => true,
        Err(err) if err.raw_os_error() == Some(ERROR_INVALID_FLAGS as i32) => {
            wide_len_from_windows_code_page(code_page, 0, raw).is_ok()
        }
        Err(_) => false,
    }
}

#[cfg(windows)]
static LOGGED_WINDOWS_CONSOLE_ANSI_FALLBACK: AtomicBool = AtomicBool::new(false);
#[cfg(windows)]
static LOGGED_WINDOWS_CONSOLE_UTF8_FALLBACK: AtomicBool = AtomicBool::new(false);

#[cfg(windows)]
fn log_windows_console_ansi_fallback_once(err: &std::io::Error) {
    if LOGGED_WINDOWS_CONSOLE_ANSI_FALLBACK
        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
    {
        tracing::warn!(
            error = %err,
            "Windows pipe output OEM decode failed; falling back to ANSI code page"
        );
    }
}

#[cfg(windows)]
fn log_windows_console_utf8_fallback_once(err: &std::io::Error) {
    if LOGGED_WINDOWS_CONSOLE_UTF8_FALLBACK
        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
    {
        tracing::warn!(
            error = %err,
            "Windows pipe output ANSI decode failed; falling back to UTF-8 replacement decoding"
        );
    }
}

#[cfg(windows)]
fn utf8_from_windows_code_page(code_page: u32, raw: &[u8]) -> std::io::Result<String> {
    if raw.is_empty() {
        return Ok(String::new());
    }

    match wide_from_windows_code_page(code_page, MB_ERR_INVALID_CHARS, raw) {
        Ok(wide) => Ok(String::from_utf16_lossy(&wide)),
        Err(err) if err.raw_os_error() == Some(ERROR_INVALID_FLAGS as i32) => {
            let wide = wide_from_windows_code_page(code_page, 0, raw)?;
            Ok(String::from_utf16_lossy(&wide))
        }
        Err(err) => Err(err),
    }
}

#[cfg(windows)]
fn wide_from_windows_code_page(
    code_page: u32,
    flags: u32,
    raw: &[u8],
) -> std::io::Result<Vec<u16>> {
    let wide_len = wide_len_from_windows_code_page(code_page, flags, raw)?;
    let mut wide = vec![0u16; wide_len as usize];
    let written = unsafe {
        MultiByteToWideChar(
            code_page,
            flags,
            raw.as_ptr(),
            raw.len() as i32,
            wide.as_mut_ptr(),
            wide_len,
        )
    };
    if written <= 0 {
        return Err(std::io::Error::last_os_error());
    }
    wide.truncate(written as usize);
    Ok(wide)
}

#[cfg(windows)]
fn wide_len_from_windows_code_page(code_page: u32, flags: u32, raw: &[u8]) -> std::io::Result<i32> {
    let raw_len = i32::try_from(raw.len()).map_err(|_| {
        std::io::Error::new(
            std::io::ErrorKind::InvalidInput,
            "Windows pipe output chunk is too large to decode",
        )
    })?;

    let wide_len = unsafe {
        MultiByteToWideChar(
            code_page,
            flags,
            raw.as_ptr(),
            raw_len,
            std::ptr::null_mut(),
            0,
        )
    };
    if wide_len <= 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(wide_len)
}

#[cfg(test)]
mod tests {
    #[cfg(unix)]
    #[tokio::test]
    async fn asynchronous_capture_cancels_and_joins_without_waiting_for_pipe_eof() {
        use std::io::Write;
        use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
        use std::time::Duration;

        let (reader, mut writer) = os_pipe::pipe().unwrap();
        let fd = unsafe { OwnedFd::from_raw_fd(reader.into_raw_fd()) };
        let reader = super::super::reader::OutputReader::from_fd(fd).unwrap();
        let cancel = tokio_util::sync::CancellationToken::new();
        let (sender, mut receiver) = tokio::sync::mpsc::channel(1);
        let mut worker = super::spawn_output_reader(reader, sender, cancel.clone()).unwrap();
        writer.write_all(b"ready").unwrap();
        assert_eq!(receiver.recv().await.as_deref(), Some("ready"));
        cancel.cancel();
        tokio::time::timeout(Duration::from_secs(2), worker.join())
            .await
            .unwrap();
        assert!(receiver.recv().await.is_none());
        // EOF is deliberately unavailable until after the physical reader joined.
        drop(writer);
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
    #[cfg(windows)]
    use super::{WindowsPipeDecoder, utf8_from_windows_code_page};
    #[cfg(windows)]
    use windows_sys::Win32::Globalization::{CP_UTF8, WideCharToMultiByte};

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

    #[cfg(windows)]
    fn code_page_available(code_page: u32) -> bool {
        utf8_from_windows_code_page(code_page, b"x").is_ok()
    }

    #[cfg(windows)]
    fn bytes_from_windows_code_page(code_page: u32, wide: &[u16]) -> Option<Vec<u8>> {
        if wide.is_empty() {
            return Some(Vec::new());
        }

        let wide_len = i32::try_from(wide.len()).ok()?;
        let raw_len = unsafe {
            WideCharToMultiByte(
                code_page,
                0,
                wide.as_ptr(),
                wide_len,
                std::ptr::null_mut(),
                0,
                std::ptr::null(),
                std::ptr::null_mut(),
            )
        };
        if raw_len <= 0 {
            return None;
        }

        let mut raw = vec![0u8; raw_len as usize];
        let written = unsafe {
            WideCharToMultiByte(
                code_page,
                0,
                wide.as_ptr(),
                wide_len,
                raw.as_mut_ptr(),
                raw_len,
                std::ptr::null(),
                std::ptr::null_mut(),
            )
        };
        if written <= 0 {
            return None;
        }
        raw.truncate(written as usize);
        Some(raw)
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_carries_split_dbcs_character() {
        if !code_page_available(936) {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(936, 1252);

        assert_eq!(decoder.push(&[0xc4]), None);
        assert_eq!(decoder.push(&[0xe3]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_carries_split_utf8_when_console_code_page_is_utf8() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 1252);

        assert_eq!(decoder.push(&[0xe4, 0xbd]), None);
        assert_eq!(decoder.push(&[0xa0]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);

        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 1252);

        assert_eq!(decoder.push(&[0xf0]), None);
        assert_eq!(decoder.push(&[0x9f, 0x98]), None);
        assert_eq!(decoder.push(&[0x80]), Some("😀".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_prefers_utf8_when_console_code_page_is_utf8() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 936);

        assert_eq!(
            decoder.push("正在下载\n".as_bytes()),
            Some("正在下载\n".to_string())
        );
        assert_eq!(
            decoder.push("▒▒▒▒\n".as_bytes()),
            Some("▒▒▒▒\n".to_string())
        );
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_carries_split_four_byte_code_page_sequence() {
        if !code_page_available(54936) {
            return;
        }

        let Some(raw) = bytes_from_windows_code_page(54936, &[0xd83d, 0xde00]) else {
            return;
        };
        if raw.len() != 4 {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(54936, 1252);

        assert_eq!(decoder.push(&raw[..2]), None);
        assert_eq!(decoder.push(&raw[2..3]), None);
        assert_eq!(decoder.push(&raw[3..]), Some("😀".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_falls_back_to_ansi_code_page() {
        if !code_page_available(1252) {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 1252);

        assert_eq!(decoder.push(b"caf\xe9"), Some("café".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_falls_back_to_utf8_with_replacement() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 99998);

        assert_eq!(
            decoder.push(b"caf\xc3\xa9 ok\xff"),
            Some("café ok\u{fffd}".to_string())
        );
        assert_eq!(decoder.finish(), None);
    }

    #[cfg(windows)]
    #[test]
    fn windows_pipe_decoder_carries_split_utf8_during_utf8_fallback() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 99998);

        assert_eq!(decoder.push(&[0xe4, 0xbd]), None);
        assert_eq!(decoder.push(&[0xa0]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);
    }
}
