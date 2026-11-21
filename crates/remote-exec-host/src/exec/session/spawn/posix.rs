use std::io::Read;
use std::path::Path;
use std::process::Command;

#[cfg(unix)]
use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
#[cfg(unix)]
use std::os::unix::process::CommandExt;

use portable_pty::{CommandBuilder, MasterPty, NativePtySystem, PtyPair, PtySystem};
use tokio::sync::mpsc::Sender;

use super::super::capability::{default_pty_size, supports_pty};
use super::super::output_pump::{CaptureResult, CaptureWorker, spawn_capture_worker};
#[cfg(unix)]
pub(super) use super::super::reader::PollWake as ReaderWake;
use super::{
    CaptureDecoder, CaptureReader, LiveSession, PIPE_OUTPUT_READ_BUFFER_SIZE, ProcessEnvironment,
    ReplayRoot, SessionWriter, SpawnCommand, WindowsPtyBackendOverride, capture_read_error,
    capture_reader_panic,
};

pub(super) fn spawn_tty_session(
    cmd: &SpawnCommand,
    cwd: &Path,
    _backend_override: Option<WindowsPtyBackendOverride>,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    anyhow::ensure!(supports_pty(), "tty is not supported on this host");
    super::spawn_pty(cmd, cwd, environment, replay_root)
}

#[cfg(not(unix))]
pub(super) struct ReaderWake;

pub(super) struct PtyIo;

pub(super) fn open_pty() -> anyhow::Result<(PtyIo, PtyPair)> {
    let pty = NativePtySystem::default().openpty(default_pty_size())?;
    Ok((PtyIo, pty))
}

impl PtyIo {
    pub(super) fn attach(
        self,
        master: &dyn MasterPty,
    ) -> anyhow::Result<(SessionWriter, CaptureReader, ReaderWake)> {
        #[cfg(unix)]
        {
            let fd = master
                .as_raw_fd()
                .ok_or_else(|| anyhow::anyhow!("PTY does not expose its descriptor"))?;
            let duplicate = unsafe { nix::libc::fcntl(fd, nix::libc::F_DUPFD_CLOEXEC, 0) };
            if duplicate < 0 {
                return Err(std::io::Error::last_os_error().into());
            }
            let owned = unsafe { OwnedFd::from_raw_fd(duplicate) };
            let (reader, wake) = CaptureReader::from_fd(owned)?;
            Ok((SessionWriter::unix_pty(reader.shared_fd()), reader, wake))
        }
        #[cfg(not(unix))]
        {
            let writer = SessionWriter::pty(master.take_writer()?);
            let reader = master.try_clone_reader()?;
            Ok((writer, reader, ReaderWake))
        }
    }
}

pub(super) fn capture_pipe() -> std::io::Result<(CaptureReader, os_pipe::PipeWriter, ReaderWake)> {
    let (reader, writer) = os_pipe::pipe()?;
    #[cfg(unix)]
    let (reader, wake) = {
        let fd = unsafe { OwnedFd::from_raw_fd(reader.into_raw_fd()) };
        CaptureReader::from_fd(fd)?
    };
    #[cfg(not(unix))]
    let (reader, wake): (CaptureReader, ReaderWake) = (Box::new(reader), ReaderWake);
    Ok((reader, writer, wake))
}

pub(super) fn set_pty_args(builder: &mut CommandBuilder, cmd: &SpawnCommand) {
    for arg in &cmd.args {
        builder.arg(arg);
    }
}

pub(super) fn configure_pipe_command(
    command: &mut Command,
    cmd: &SpawnCommand,
    environment: &ProcessEnvironment,
) {
    command.args(&cmd.args);
    #[cfg(unix)]
    if let Some(argv0) = &cmd.argv0 {
        command.arg0(argv0);
    }
    super::super::environment::apply_overlay_std_command(command, environment);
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
}

pub(super) fn spawn_decoded_reader<D>(
    mut reader: CaptureReader,
    sender: Sender<CaptureResult>,
    mut decoder: D,
) -> std::io::Result<CaptureWorker>
where
    D: CaptureDecoder + Send + 'static,
{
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
