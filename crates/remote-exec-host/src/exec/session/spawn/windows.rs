use std::os::windows::process::CommandExt;
use std::process::Command;

use portable_pty::{CommandBuilder, MasterPty, NativePtySystem, PtyPair};
use tokio::sync::mpsc::Sender;

use super::super::capability::default_pty_size;
use super::super::output_pump::{CaptureResult, CaptureWorker, spawn_capture_task};
use super::super::reader::{InputWriter, input_pipe};
pub(super) use super::super::reader::{ReaderWake, output_pipe as capture_pipe};
pub(super) use super::super::windows::spawn_tty_session;
use super::{
    CaptureDecoder, CaptureReader, PIPE_OUTPUT_READ_BUFFER_SIZE, ProcessEnvironment, SessionWriter,
    SpawnCommand, capture_read_error, capture_reader_panic,
};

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

pub(super) fn spawn_decoded_reader<D>(
    mut reader: CaptureReader,
    sender: Sender<CaptureResult>,
    mut decoder: D,
) -> std::io::Result<CaptureWorker>
where
    D: CaptureDecoder + Send + 'static,
{
    Ok(spawn_capture_task(async move {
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
        let _ = sender.send(Err(Box::new(error))).await;
    }))
}
