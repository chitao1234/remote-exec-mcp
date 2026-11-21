use std::os::windows::process::CommandExt;
use std::process::Command;

use portable_pty::{CommandBuilder, MasterPty, NativePtySystem, PtyPair};

use super::super::capability::default_pty_size;
use super::super::reader::{InputWriter, input_pipe};
pub(super) use super::super::reader::{ReaderWake, output_pipe as capture_pipe};
pub(super) use super::super::windows::spawn_tty_session;
use super::{CaptureReader, ProcessEnvironment, SessionWriter, SpawnCommand};

pub(super) struct PtyIo {
    input_writer: InputWriter,
    wake: ReaderWake,
    reader: CaptureReader,
}

pub(super) fn open_pty() -> anyhow::Result<(PtyIo, PtyPair)> {
    let (reader, writer, wake) = capture_pipe()?;
    let (input, input_writer) = input_pipe()?;
    let pty = NativePtySystem::default().openpty_with_input_output(
        default_pty_size(),
        input,
        reader.clone_pipe()?,
        writer,
    )?;
    Ok((
        PtyIo {
            input_writer,
            wake,
            reader,
        },
        pty,
    ))
}

impl PtyIo {
    pub(super) fn attach(
        self,
        _master: &dyn MasterPty,
    ) -> anyhow::Result<(SessionWriter, CaptureReader, ReaderWake)> {
        Ok((
            SessionWriter::windows_pty(self.input_writer),
            self.reader,
            self.wake,
        ))
    }
}

pub(super) fn set_pty_args(builder: &mut CommandBuilder, cmd: &SpawnCommand) {
    if let Some(raw_arg_tail) = &cmd.windows_raw_arg_tail {
        builder.raw_arg(raw_arg_tail);
    } else {
        for arg in &cmd.args {
            builder.arg(arg);
        }
    }
}

pub(super) fn configure_pipe_command(
    command: &mut Command,
    cmd: &SpawnCommand,
    environment: &ProcessEnvironment,
) {
    if let Some(raw_arg_tail) = &cmd.windows_raw_arg_tail {
        command.raw_arg(raw_arg_tail);
    } else {
        command.args(&cmd.args);
    }
    super::super::environment::apply_overlay_std_command(command, environment);
}
