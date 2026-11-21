use std::path::Path;
use std::process::Command;

#[cfg(unix)]
use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
#[cfg(unix)]
use std::os::unix::process::CommandExt;

use portable_pty::{CommandBuilder, MasterPty, NativePtySystem, PtyPair, PtySystem};

use super::super::capability::{default_pty_size, supports_pty};
#[cfg(unix)]
pub(super) use super::super::reader::PollWake as ReaderWake;
use super::{
    CaptureReader, LiveSession, ProcessEnvironment, ReplayRoot, SessionWriter, SpawnCommand,
    WindowsPtyBackendOverride,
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
