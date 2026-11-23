use std::fs::File;
use std::io;
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::sync::Arc;

use tokio::sync::{Mutex, Notify};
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
    PeekNamedPipe,
};
use windows_sys::Win32::System::Threading::CreateEventW;

use super::native_wait::NativeWait;
use super::{ReadControl, ReadInterest};

#[derive(Clone)]
pub(crate) struct ReaderWake {
    control: Arc<ReadControl>,
    changed: Arc<Notify>,
}

impl ReaderWake {
    pub(crate) fn finish(&self) {
        self.control.finish();
        self.changed.notify_one();
    }

    pub(crate) fn cancel(&self) {
        self.control.abandon();
        self.changed.notify_one();
    }
}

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

    // Finish settles an ordinary read before selecting its finite tail. A
    // finite read must never wait for future bytes: an overstated native byte
    // count can still yield pending I/O, which we immediately cancel/collect.
    async fn finish_output(&mut self, wake: &ReaderWake, draining: bool) -> io::Result<usize> {
        let interrupted = loop {
            let changed = wake.changed.notified();
            tokio::pin!(changed);
            changed.as_mut().enable();
            let interest = wake.control.interest();
            if draining || interest != ReadInterest::Capture {
                break Some(io::ErrorKind::Interrupted);
            }
            tokio::select! {
                _ = &mut changed => {},
                _ = &mut self.event => break None,
            }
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
    // One-time upper cap selected after the original native read settles. Old
    // Windows can overstate this count, so each finite read also checks current
    // availability. Those checks never replenish the cap for later writers.
    remaining: Option<usize>,
}

impl OutputReader {
    pub(crate) fn from_pipe(pipe: File) -> io::Result<(Self, ReaderWake)> {
        let wake = ReaderWake {
            control: Arc::new(ReadControl::new()),
            changed: Arc::new(Notify::new()),
        };
        Ok((
            Self {
                pipe,
                wake: wake.clone(),
                remaining: None,
            },
            wake,
        ))
    }

    pub(crate) fn is_cancelled(&self) -> bool {
        self.wake.control.interest() == ReadInterest::Abandon
    }

    pub(crate) fn clone_pipe(&self) -> io::Result<File> {
        self.pipe.try_clone()
    }

    fn available_bytes(&self) -> io::Result<usize> {
        let mut count = 0;
        if unsafe {
            PeekNamedPipe(
                self.pipe.as_raw_handle(),
                std::ptr::null_mut(),
                0,
                std::ptr::null_mut(),
                &mut count,
                std::ptr::null_mut(),
            )
        } == 0
        {
            let error = io::Error::last_os_error();
            if closed_pipe(&error) {
                return Ok(0);
            }
            return Err(crate::error::io_context(
                error,
                "PeekNamedPipe while selecting final exec output",
            ));
        }
        Ok(count as usize)
    }

    pub(crate) async fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if buffer.is_empty() {
            return Ok(0);
        }
        loop {
            match self.wake.control.interest() {
                ReadInterest::Abandon => {
                    return Err(io::Error::new(
                        io::ErrorKind::Interrupted,
                        "output capture abandoned",
                    ));
                }
                ReadInterest::Finish if self.remaining.is_none() => {
                    self.remaining = Some(self.available_bytes()?);
                }
                _ => {}
            }
            let limit = match self.remaining {
                Some(0) => return Ok(0),
                Some(remaining) => remaining.min(buffer.len()).min(self.available_bytes()?),
                None => buffer.len(),
            };
            if limit == 0 {
                self.remaining = Some(0);
                return Ok(0);
            }
            let mut operation = PipeIo::new(&self.pipe, IoBuffer::Read(&mut buffer[..limit]))?;
            let result = match operation.start() {
                Ok(Some(count)) => Ok(count),
                Ok(None) => {
                    operation
                        .finish_output(&self.wake, self.remaining.is_some())
                        .await
                }
                Err(error) => Err(error),
            };
            // Release the native borrow before a normal-finish wake selects
            // the next batch. A read which won that wake retains its bytes.
            drop(operation);
            match result {
                Ok(count) => {
                    if let Some(remaining) = &mut self.remaining {
                        *remaining = remaining.saturating_sub(count);
                    }
                    return Ok(count);
                }
                Err(error) if closed_pipe(&error) => return Ok(0),
                Err(error)
                    if error.kind() == io::ErrorKind::Interrupted
                        && self.wake.control.interest() == ReadInterest::Finish =>
                {
                    if self.remaining.is_some() {
                        self.remaining = Some(0);
                        return Ok(0);
                    }
                }
                Err(error) => return Err(error),
            }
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
    async fn finish_before_first_read_preserves_the_buffered_tail_without_writer_eof() {
        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        let expected = b"written before root exit";
        writer.write_all(expected).unwrap();
        wake.finish();
        assert!(!reader.is_cancelled());
        let mut buffer = [0; 7];
        let mut output = Vec::new();
        loop {
            let count = tokio::time::timeout(Duration::from_secs(2), reader.read(&mut buffer))
                .await
                .unwrap()
                .unwrap();
            if count == 0 {
                break;
            }
            output.extend_from_slice(&buffer[..count]);
        }
        assert_eq!(output, expected);
        // The writer deliberately remains open. Finish must not wait for EOF.
        writer.write_all(b"after cutoff").unwrap();
        assert_eq!(reader.read(&mut buffer).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn finish_after_writer_close_preserves_the_buffered_tail() {
        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        writer.write_all(b"last bytes").unwrap();
        drop(writer);
        wake.finish();
        let mut buffer = [0; 16];
        let count = reader.read(&mut buffer).await.unwrap();
        assert_eq!(&buffer[..count], b"last bytes");
        assert_eq!(reader.read(&mut buffer).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn finish_drains_multiple_batches_without_expanding_its_tail_for_later_writes() {
        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        let expected = (0..28 * 1024).map(|index| index as u8).collect::<Vec<_>>();
        writer.write_all(&expected).unwrap();
        wake.finish();
        let mut buffer = [0; 127];
        let count = reader.read(&mut buffer).await.unwrap();
        let mut output = buffer[..count].to_vec();
        writer
            .write_all(b"this belongs to a later descendant write")
            .unwrap();
        // Delaying this consumer models replay backpressure between batches.
        tokio::task::yield_now().await;
        loop {
            let count = tokio::time::timeout(Duration::from_secs(2), reader.read(&mut buffer))
                .await
                .unwrap()
                .unwrap();
            if count == 0 {
                break;
            }
            output.extend_from_slice(&buffer[..count]);
        }
        assert_eq!(output, expected);
        assert_eq!(
            reader.available_bytes().unwrap(),
            b"this belongs to a later descendant write".len()
        );
    }

    #[tokio::test]
    async fn an_overstated_tail_cap_stops_when_the_held_open_pipe_becomes_empty() {
        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        let expected = vec![b'x'; 12 * 1024];
        writer.write_all(&expected).unwrap();
        wake.finish();
        let mut buffer = [0; 127];
        let count = reader.read(&mut buffer).await.unwrap();
        let mut output = buffer[..count].to_vec();
        // NT31 may keep counting the consumed prefix of a pending writer's
        // original WriteFile record. Model that after the actual first query.
        *reader.remaining.as_mut().unwrap() += 16 * 1024;
        loop {
            let count = tokio::time::timeout(Duration::from_secs(2), reader.read(&mut buffer))
                .await
                .unwrap()
                .unwrap();
            if count == 0 {
                break;
            }
            output.extend_from_slice(&buffer[..count]);
        }
        assert_eq!(output, expected);
        assert_eq!(reader.remaining, Some(0));
        writer
            .write_all(b"later data cannot restart the finished tail")
            .unwrap();
        assert_eq!(reader.read(&mut buffer).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn a_pending_finite_read_is_cancelled_without_waiting_for_future_output() {
        let (reader, _writer, wake) = output_pipe().unwrap();
        wake.finish();
        let mut buffer = [0; 16];
        let mut operation = PipeIo::new(&reader.pipe, IoBuffer::Read(&mut buffer)).unwrap();
        assert_eq!(operation.start().unwrap(), None);
        // Simulate a read returning pending despite an earlier nonzero native
        // availability query. Keeping the writer open cannot delay this drain.
        let error =
            tokio::time::timeout(Duration::from_secs(2), operation.finish_output(&wake, true))
                .await
                .unwrap()
                .unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::Interrupted);
        assert!(!operation.pending);
    }

    #[tokio::test]
    async fn a_completed_finite_read_keeps_its_bytes_when_cancelled_immediately() {
        let (reader, mut writer, wake) = output_pipe().unwrap();
        wake.finish();
        let mut buffer = [0; 16];
        let mut operation = PipeIo::new(&reader.pipe, IoBuffer::Read(&mut buffer)).unwrap();
        assert_eq!(operation.start().unwrap(), None);
        writer.write_all(b"completed tail").unwrap();
        let count =
            tokio::time::timeout(Duration::from_secs(2), operation.finish_output(&wake, true))
                .await
                .unwrap()
                .unwrap();
        drop(operation);
        assert_eq!(&buffer[..count], b"completed tail");
    }

    #[tokio::test]
    async fn finish_wakes_and_settles_a_pending_read_without_writer_eof() {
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
        wake.finish();
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), reading)
                .await
                .unwrap()
                .unwrap(),
            0
        );
        assert!(!reader.is_cancelled());
    }

    #[tokio::test]
    async fn a_completed_read_keeps_its_bytes_when_finish_wins_the_wake_selection() {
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
        // Synchronous WriteFile commits to the pending read before Finish is
        // observed. Cancelling that operation must preserve its completion.
        writer.write_all(b"completed").unwrap();
        wake.finish();
        let count = tokio::time::timeout(Duration::from_secs(2), reading)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&buffer[..count], b"completed");
        assert_eq!(reader.read(&mut buffer).await.unwrap(), 0);
    }

    #[tokio::test]
    async fn abandonment_overrides_a_partially_drained_finite_tail() {
        let (mut reader, mut writer, wake) = output_pipe().unwrap();
        writer
            .write_all(b"the remaining bytes may be abandoned")
            .unwrap();
        wake.finish();
        assert_eq!(reader.read(&mut [0; 4]).await.unwrap(), 4);
        wake.cancel();
        // A redundant normal finish cannot restore abandoned capture rights.
        wake.finish();
        assert!(reader.is_cancelled());
        assert_eq!(
            reader.read(&mut [0; 4]).await.unwrap_err().kind(),
            io::ErrorKind::Interrupted
        );
    }

    #[tokio::test]
    async fn a_failed_finish_query_retains_its_native_error_context() {
        let (mut reader, wake) = OutputReader::from_pipe(File::open("NUL").unwrap()).unwrap();
        wake.finish();
        let error = reader.read(&mut [0; 4]).await.unwrap_err();
        assert!(error.to_string().contains("PeekNamedPipe"), "{error}");
        assert!(std::error::Error::source(&error).is_some());
    }

    #[tokio::test]
    async fn cancellation_joins_a_blocked_read_without_writer_eof() {
        let (mut reader, mut writer, cancel) = output_pipe().unwrap();
        writer.write_all(b"ready").unwrap();
        let mut bytes = [0; 5];
        assert_eq!(reader.read(&mut bytes).await.unwrap(), 5);
        assert_eq!(&bytes, b"ready");
        let worker = tokio::spawn(async move { reader.read(&mut bytes).await });
        cancel.cancel();
        let error = tokio::time::timeout(Duration::from_secs(2), worker)
            .await
            .unwrap()
            .unwrap()
            .unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::Interrupted);
        drop(writer);
    }

    #[tokio::test]
    async fn cancellation_before_io_is_persistent() {
        let (mut reader, writer, cancel) = output_pipe().unwrap();
        cancel.cancel();
        assert_eq!(
            reader.read(&mut [0]).await.unwrap_err().kind(),
            io::ErrorKind::Interrupted
        );
        drop(writer);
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
