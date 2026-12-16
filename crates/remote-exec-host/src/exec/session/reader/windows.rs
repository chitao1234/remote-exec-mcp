use std::fs::File;
use std::io;
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};

use tokio::sync::Mutex;
use tokio_util::sync::CancellationToken;
use windows_sys::Win32::Foundation::{
    ERROR_BROKEN_PIPE, ERROR_IO_PENDING, ERROR_NO_DATA, ERROR_OPERATION_ABORTED,
    ERROR_PIPE_CONNECTED, ERROR_PIPE_NOT_CONNECTED, GENERIC_READ, GENERIC_WRITE,
    INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_FLAG_OVERLAPPED, OPEN_EXISTING, PIPE_ACCESS_INBOUND,
    PIPE_ACCESS_OUTBOUND, ReadFile, WriteFile,
};
use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
use windows_sys::Win32::System::Pipes::{
    ConnectNamedPipe, CreateNamedPipeW, PIPE_READMODE_BYTE, PIPE_TYPE_BYTE, PIPE_WAIT,
};
use windows_sys::Win32::System::Threading::CreateEventW;

use super::native_wait::NativeWait;
pub(crate) type ReaderWake = CancellationToken;

/// The host owns an overlapped endpoint; the child receives a synchronous end.
/// Setup completes before either endpoint becomes visible to an I/O task.
fn pipe_pair(output: bool) -> io::Result<(File, File)> {
    let name: Vec<u16> = std::ffi::OsStr::new(&format!(
        r"\\.\pipe\remote-exec-io-{}",
        uuid::Uuid::new_v4()
    ))
    .encode_wide()
    .chain(Some(0))
    .collect();
    let access = if output {
        PIPE_ACCESS_INBOUND
    } else {
        PIPE_ACCESS_OUTBOUND
    };
    let server = unsafe {
        CreateNamedPipeW(
            name.as_ptr(),
            access | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            64 * 1024,
            64 * 1024,
            0,
            std::ptr::null(),
        )
    };
    if server == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let server = unsafe { File::from_raw_handle(server) };
    let client = unsafe {
        CreateFileW(
            name.as_ptr(),
            if output { GENERIC_WRITE } else { GENERIC_READ },
            0,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            std::ptr::null_mut(),
        )
    };
    if client == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let client = unsafe { File::from_raw_handle(client) };
    let mut setup = PipeIo::new(&server, IoBuffer::Setup)?;
    if unsafe { ConnectNamedPipe(server.as_raw_handle(), &mut *setup.overlap) } == 0 {
        let error = io::Error::last_os_error();
        match error.raw_os_error().map(|code| code as u32) {
            Some(ERROR_PIPE_CONNECTED) => {}
            Some(ERROR_IO_PENDING) => {
                setup.pending = true;
                // Our own client already exists. Cancel a surprising pending
                // connect and drain it before its OVERLAPPED is destroyed.
                return Err(error);
            }
            _ => return Err(error),
        }
    }
    drop(setup);
    Ok((server, client))
}

pub(crate) fn output_pipe() -> io::Result<(OutputReader, File, ReaderWake)> {
    let (reader, writer) = pipe_pair(true)?;
    let (reader, cancel) = OutputReader::from_pipe(reader)?;
    Ok((reader, writer, cancel))
}

pub(crate) fn input_pipe() -> io::Result<(File, InputWriter)> {
    let (writer, reader) = pipe_pair(false)?;
    Ok((reader, InputWriter::from_pipe(writer)))
}

/// An operation owns its stable OVERLAPPED/event until native completion. The
/// caller retains its borrowed read/write buffer through this guard's lifetime.
enum IoBuffer<'a> {
    Setup,
    Read(&'a mut [u8]),
    Write(&'a [u8]),
}

struct PipeIo<'a> {
    pipe: &'a File,
    buffer: IoBuffer<'a>,
    overlap: Box<OVERLAPPED>,
    event: NativeWait,
    pending: bool,
}

// The kernel only accesses the pinned allocation, never this movable guard.
// Rust examines the operation result only after native completion.
unsafe impl Send for PipeIo<'_> {}

impl<'a> PipeIo<'a> {
    fn new(pipe: &'a File, buffer: IoBuffer<'a>) -> io::Result<Self> {
        let event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        if event.is_null() {
            return Err(io::Error::last_os_error());
        }
        let event = NativeWait::new(unsafe { OwnedHandle::from_raw_handle(event) })?;
        let mut overlap = Box::<OVERLAPPED>::new(unsafe { std::mem::zeroed() });
        overlap.hEvent = event.raw_handle();
        Ok(Self {
            pipe,
            buffer,
            overlap,
            event,
            pending: false,
        })
    }

    fn start(&mut self) -> io::Result<Option<usize>> {
        let mut count = 0;
        let started = match &mut self.buffer {
            IoBuffer::Read(buffer) => unsafe {
                ReadFile(
                    self.pipe.as_raw_handle(),
                    buffer.as_mut_ptr(),
                    buffer.len().min(u32::MAX as usize) as u32,
                    &mut count,
                    &mut *self.overlap,
                )
            },
            IoBuffer::Write(buffer) => unsafe {
                WriteFile(
                    self.pipe.as_raw_handle(),
                    buffer.as_ptr(),
                    buffer.len().min(u32::MAX as usize) as u32,
                    &mut count,
                    &mut *self.overlap,
                )
            },
            IoBuffer::Setup => unreachable!("pipe setup uses ConnectNamedPipe"),
        };
        if started != 0 {
            return Ok(Some(count as usize));
        }
        let error = io::Error::last_os_error();
        if error.raw_os_error() != Some(ERROR_IO_PENDING as i32) {
            return Err(error);
        }
        self.pending = true;
        Ok(None)
    }

    async fn finish(
        &mut self,
        cancel: &CancellationToken,
        deadline: Option<tokio::time::Instant>,
    ) -> io::Result<usize> {
        let timeout = async {
            match deadline {
                Some(deadline) => tokio::time::sleep_until(deadline).await,
                None => std::future::pending().await,
            }
        };
        let interrupted = tokio::select! {
            biased;
            _ = cancel.cancelled() => Some(io::ErrorKind::Interrupted),
            _ = timeout => Some(io::ErrorKind::TimedOut),
            _ = &mut self.event => None,
        };
        if interrupted.is_some() {
            unsafe { CancelIoEx(self.pipe.as_raw_handle(), &*self.overlap) };
            (&mut self.event).await;
        }
        self.collect(interrupted)
    }

    fn collect(&mut self, interrupted: Option<io::ErrorKind>) -> io::Result<usize> {
        let mut count = 0;
        let complete = unsafe {
            GetOverlappedResult(self.pipe.as_raw_handle(), &*self.overlap, &mut count, 0)
        };
        let error = (complete == 0).then(io::Error::last_os_error);
        self.pending = false;
        if let Some(error) = error {
            // A finish wake only explains ERROR_OPERATION_ABORTED. Preserve
            // independent native failures instead of inventing successful EOF.
            if error.raw_os_error() != Some(ERROR_OPERATION_ABORTED as i32) || interrupted.is_none()
            {
                return Err(error);
            }
        }
        if let Some(kind) = interrupted {
            if !(complete != 0 && matches!(self.buffer, IoBuffer::Read(_))) {
                return Err(io::Error::new(kind, "exec pipe operation cancelled"));
            }
        }
        Ok(count as usize)
    }
}

impl Drop for PipeIo<'_> {
    fn drop(&mut self) {
        if self.pending {
            // Normal cancellation drains asynchronously in finish(). Future
            // destruction must also preserve the kernel's borrowed buffer even
            // if its task is aborted during runtime teardown or unwinding.
            unsafe {
                CancelIoEx(self.pipe.as_raw_handle(), &*self.overlap);
                let mut count = 0;
                GetOverlappedResult(self.pipe.as_raw_handle(), &*self.overlap, &mut count, 1);
            }
        }
    }
}

pub(crate) struct OutputReader {
    pipe: File,
    wake: ReaderWake,
}

impl OutputReader {
    pub(crate) fn from_pipe(pipe: File) -> io::Result<(Self, ReaderWake)> {
        let wake = ReaderWake::new();
        Ok((
            Self {
                pipe,
                wake: wake.clone(),
            },
            wake,
        ))
    }

    pub(crate) fn clone_pipe(&self) -> io::Result<File> {
        self.pipe.try_clone()
    }

    pub(crate) async fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if buffer.is_empty() || self.wake.is_cancelled() {
            return Ok(0);
        }
        let mut operation = PipeIo::new(&self.pipe, IoBuffer::Read(buffer))?;
        let result = match operation.start() {
            Ok(Some(count)) => Ok(count),
            Ok(None) => operation.finish(&self.wake, None).await,
            Err(error) => Err(error),
        };
        match result {
            Err(error) if closed_pipe(&error) => Ok(0),
            Err(error)
                if error.kind() == io::ErrorKind::Interrupted && self.wake.is_cancelled() =>
            {
                Ok(0)
            }
            result => result,
        }
    }
}

fn closed_pipe(error: &io::Error) -> bool {
    matches!(
        error.raw_os_error().map(|code| code as u32),
        Some(ERROR_BROKEN_PIPE | ERROR_NO_DATA | ERROR_PIPE_NOT_CONNECTED)
    )
}

pub(crate) struct InputWriter {
    pipe: File,
    serial: std::sync::Arc<Mutex<()>>,
}

impl InputWriter {
    pub(crate) fn from_pipe(pipe: File) -> Self {
        Self {
            pipe,
            serial: std::sync::Arc::new(Mutex::new(())),
        }
    }

    #[cfg(test)]
    pub(crate) async fn write(
        &self,
        bytes: &[u8],
        cancel: &CancellationToken,
        deadline: tokio::time::Instant,
    ) -> io::Result<()> {
        let _serial = tokio::select! {
            biased;
            _ = cancel.cancelled() => return Err(io::Error::new(io::ErrorKind::Interrupted, "session is stopping")),
            _ = tokio::time::sleep_until(deadline) => return Err(io::Error::new(io::ErrorKind::TimedOut, "session stdin write timed out")),
            serial = self.serial.lock() => serial,
        };
        self.write_unserialized(bytes, cancel, deadline).await
    }

    pub(crate) fn serial(&self) -> std::sync::Arc<Mutex<()>> {
        self.serial.clone()
    }

    pub(crate) async fn write_unserialized(
        &self,
        mut bytes: &[u8],
        cancel: &CancellationToken,
        deadline: tokio::time::Instant,
    ) -> io::Result<()> {
        while !bytes.is_empty() {
            let mut operation = PipeIo::new(&self.pipe, IoBuffer::Write(bytes))?;
            let count = match operation.start()? {
                Some(count) => count,
                None => operation.finish(cancel, Some(deadline)).await?,
            };
            if count == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::WriteZero,
                    "session stdin closed",
                ));
            }
            bytes = &bytes[count..];
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::time::Duration;

    #[tokio::test]
    async fn output_pipe_preserves_the_last_bytes_before_writer_eof() {
        let (mut reader, mut writer, _cancel) = output_pipe().unwrap();
        writer.write_all(b"last").unwrap();
        drop(writer);
        let mut bytes = [0; 8];
        let count = tokio::time::timeout(Duration::from_secs(3), reader.read(&mut bytes))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&bytes[..count], b"last");
        for _ in 0..2 {
            assert_eq!(
                tokio::time::timeout(Duration::from_secs(3), reader.read(&mut bytes))
                    .await
                    .unwrap()
                    .unwrap(),
                0
            );
        }
    }

    #[tokio::test]
    async fn stop_wakes_and_settles_a_pending_read_without_writer_eof() {
        use std::future::Future;
        use std::task::Poll;

        let (mut reader, _writer, wake) = output_pipe().unwrap();
        let mut buffer = [0; 16];
        let mut reading = Box::pin(reader.read(&mut buffer));
        std::future::poll_fn(|cx| {
            assert!(reading.as_mut().poll(cx).is_pending());
            Poll::Ready(())
        })
        .await;
        wake.cancel();
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), reading)
                .await
                .unwrap()
                .unwrap(),
            0
        );
    }

    #[tokio::test]
    async fn a_completed_read_keeps_its_bytes_when_stop_wins_the_wake_selection() {
        use std::future::Future;
        use std::task::Poll;

        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        let mut buffer = [0; 16];
        let mut reading = Box::pin(reader.read(&mut buffer));
        std::future::poll_fn(|cx| {
            assert!(reading.as_mut().poll(cx).is_pending());
            Poll::Ready(())
        })
        .await;
        // Synchronous WriteFile commits to the pending read before Stop is
        // observed. Cancelling that operation must preserve its completion.
        writer.write_all(b"completed").unwrap();
        wake.cancel();
        let count = tokio::time::timeout(Duration::from_secs(2), reading)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&buffer[..count], b"completed");
        assert_eq!(reader.read(&mut buffer).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn dropping_a_pending_read_drains_before_reusing_its_buffer() {
        use std::future::Future;
        use std::task::Poll;

        let (mut reader, mut writer, _) = output_pipe().unwrap();
        let mut bytes = [0; 5];
        let mut reading = Box::pin(reader.read(&mut bytes));
        std::future::poll_fn(|cx| {
            assert!(reading.as_mut().poll(cx).is_pending());
            Poll::Ready(())
        })
        .await;
        drop(reading);
        // The next read may use the same buffer and handle: the cancelled
        // operation cannot still have a kernel borrow of these bytes.
        writer.write_all(b"again").unwrap();
        assert_eq!(reader.read(&mut bytes).await.unwrap(), 5);
        assert_eq!(&bytes, b"again");
    }

    #[tokio::test]
    async fn cancelling_a_pending_write_drains_native_io_before_returning() {
        use std::future::Future;
        use std::task::Poll;

        let (reader, writer) = input_pipe().unwrap();
        let cancel = CancellationToken::new();
        let bytes = vec![b'x'; 256 * 1024];
        let mut writing = Box::pin(writer.write(
            &bytes,
            &cancel,
            tokio::time::Instant::now() + Duration::from_secs(5),
        ));
        std::future::poll_fn(|cx| {
            assert!(writing.as_mut().poll(cx).is_pending());
            Poll::Ready(())
        })
        .await;
        cancel.cancel();
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), writing)
                .await
                .unwrap()
                .unwrap_err()
                .kind(),
            io::ErrorKind::Interrupted
        );
        // The peer remains alive, so completion cannot depend on EOF.
        drop(reader);
    }

    #[tokio::test]
    async fn stdin_uses_overlapped_completion_and_preserves_write_order() {
        let (mut reader, writer) = input_pipe().unwrap();
        let cancel = CancellationToken::new();
        writer
            .write(
                b"hello",
                &cancel,
                tokio::time::Instant::now() + Duration::from_secs(2),
            )
            .await
            .unwrap();
        let mut bytes = [0; 5];
        reader.read_exact(&mut bytes).unwrap();
        assert_eq!(&bytes, b"hello");
    }
}
