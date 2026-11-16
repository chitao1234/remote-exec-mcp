use std::fs::File;
use std::io::{self, Read};
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::sync::Arc;
use std::time::Duration;

use windows_sys::Win32::Foundation::{
    ERROR_BROKEN_PIPE, ERROR_IO_PENDING, ERROR_PIPE_CONNECTED, GENERIC_WRITE, INVALID_HANDLE_VALUE,
    WAIT_OBJECT_0,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_FLAG_OVERLAPPED, OPEN_EXISTING, PIPE_ACCESS_INBOUND,
    ReadFile,
};
use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
use windows_sys::Win32::System::Pipes::{
    ConnectNamedPipe, CreateNamedPipeW, PIPE_READMODE_BYTE, PIPE_TYPE_BYTE, PIPE_WAIT,
};
use windows_sys::Win32::System::Threading::{
    CreateEventW, INFINITE, ResetEvent, SetEvent, WaitForMultipleObjects, WaitForSingleObject,
};

#[derive(Clone)]
pub(crate) struct ReaderWake(Arc<OwnedHandle>);

impl ReaderWake {
    pub(crate) fn new() -> io::Result<Self> {
        let event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        if event.is_null() {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(Arc::new(unsafe {
            OwnedHandle::from_raw_handle(event)
        })))
    }

    pub(crate) fn cancel(&self) {
        unsafe { SetEvent(self.0.as_raw_handle()) };
    }

    pub(crate) fn wait(&self, timeout: Duration) -> bool {
        unsafe {
            WaitForSingleObject(
                self.0.as_raw_handle(),
                timeout.as_millis().min(u32::MAX as u128) as u32,
            ) == WAIT_OBJECT_0
        }
    }
}

/// A synchronous child write end and an overlapped source-owned read end. The
/// persistent cancellation event closes the race between checking cancellation
/// and beginning ReadFile, without cancelling an unrelated worker thread.
pub(crate) fn output_pipe() -> io::Result<(OutputReader, File, ReaderWake)> {
    let name: Vec<u16> = std::ffi::OsStr::new(&format!(
        r"\\.\pipe\remote-exec-output-{}",
        uuid::Uuid::new_v4()
    ))
    .encode_wide()
    .chain(Some(0))
    .collect();
    let read = unsafe {
        CreateNamedPipeW(
            name.as_ptr(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            64 * 1024,
            64 * 1024,
            0,
            std::ptr::null(),
        )
    };
    if read == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let pipe = unsafe { File::from_raw_handle(read) };
    let write = unsafe {
        CreateFileW(
            name.as_ptr(),
            GENERIC_WRITE,
            0,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            std::ptr::null_mut(),
        )
    };
    if write == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let writer = unsafe { File::from_raw_handle(write) };
    let (reader, cancel) = OutputReader::from_pipe(pipe)?;
    let mut connection: OVERLAPPED = unsafe { std::mem::zeroed() };
    connection.hEvent = reader.event.as_raw_handle();
    if unsafe { ConnectNamedPipe(reader.pipe.as_raw_handle(), &mut connection) } == 0 {
        let error = io::Error::last_os_error();
        match error.raw_os_error().map(|code| code as u32) {
            // Our owned client opened before ConnectNamedPipe, which is a
            // documented successful connection race on native Windows.
            Some(ERROR_PIPE_CONNECTED) => {}
            Some(ERROR_IO_PENDING) => {
                // The pair already owns its client. Never leave setup waiting
                // for another client, or drop an unfinished OVERLAPPED.
                unsafe { CancelIoEx(reader.pipe.as_raw_handle(), &connection) };
                let mut transferred = 0;
                if unsafe {
                    GetOverlappedResult(
                        reader.pipe.as_raw_handle(),
                        &connection,
                        &mut transferred,
                        1,
                    )
                } == 0
                {
                    return Err(io::Error::last_os_error());
                }
            }
            _ => return Err(error),
        }
    }
    Ok((reader, writer, cancel))
}

pub(crate) struct OutputReader {
    pipe: File,
    event: OwnedHandle,
    cancel: ReaderWake,
}

impl OutputReader {
    pub(crate) fn from_pipe(pipe: File) -> io::Result<(Self, ReaderWake)> {
        let event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        if event.is_null() {
            return Err(io::Error::last_os_error());
        }
        let event = unsafe { OwnedHandle::from_raw_handle(event) };
        let cancel = ReaderWake::new()?;
        Ok((
            Self {
                pipe,
                event,
                cancel: cancel.clone(),
            },
            cancel,
        ))
    }

    pub(crate) fn clone_pipe(&self) -> io::Result<File> {
        self.pipe.try_clone()
    }
}

impl Read for OutputReader {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if self.cancel.wait(Duration::ZERO) {
            return Err(io::Error::new(
                io::ErrorKind::Interrupted,
                "output capture abandoned",
            ));
        }
        let mut overlap: OVERLAPPED = unsafe { std::mem::zeroed() };
        overlap.hEvent = self.event.as_raw_handle();
        unsafe { ResetEvent(overlap.hEvent) };
        let mut count = 0;
        let started = unsafe {
            ReadFile(
                self.pipe.as_raw_handle(),
                buffer.as_mut_ptr(),
                buffer.len().min(u32::MAX as usize) as u32,
                &mut count,
                &mut overlap,
            )
        };
        if started != 0 {
            return Ok(count as usize);
        }
        let error = io::Error::last_os_error();
        if error.raw_os_error() == Some(ERROR_BROKEN_PIPE as i32) {
            return Ok(0);
        }
        if error.raw_os_error() != Some(ERROR_IO_PENDING as i32) {
            return Err(error);
        }
        let events = [self.cancel.0.as_raw_handle(), overlap.hEvent];
        let waited = unsafe { WaitForMultipleObjects(2, events.as_ptr(), 0, INFINITE) };
        if waited != WAIT_OBJECT_0 + 1 {
            let wait_error = io::Error::last_os_error();
            // Cancellation is only a request. Keep OVERLAPPED and buffer alive
            // until the kernel completes the operation, including a racing read.
            unsafe { CancelIoEx(self.pipe.as_raw_handle(), &overlap) };
            unsafe { GetOverlappedResult(self.pipe.as_raw_handle(), &overlap, &mut count, 1) };
            return Err(if waited == WAIT_OBJECT_0 {
                io::Error::new(io::ErrorKind::Interrupted, "output capture abandoned")
            } else {
                wait_error
            });
        }
        if unsafe { GetOverlappedResult(self.pipe.as_raw_handle(), &overlap, &mut count, 0) } == 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() == Some(ERROR_BROKEN_PIPE as i32) {
                return Ok(0);
            }
            return Err(error);
        }
        Ok(count as usize)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    #[test]
    fn cancellation_joins_a_blocked_read_without_writer_eof() {
        let (mut reader, mut writer, cancel) = output_pipe().unwrap();
        writer.write_all(b"ready").unwrap();
        let (started, ready) = std::sync::mpsc::channel();
        let (finished, done) = std::sync::mpsc::channel();
        let worker = std::thread::spawn(move || {
            let mut bytes = [0; 5];
            reader.read_exact(&mut bytes).unwrap();
            assert_eq!(&bytes, b"ready");
            started.send(()).unwrap();
            finished.send(reader.read(&mut bytes)).unwrap();
        });
        ready.recv_timeout(Duration::from_secs(2)).unwrap();
        cancel.cancel();
        let error = done
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::Interrupted);
        worker.join().unwrap();
        // The write end is deliberately alive through the completed reader join.
        drop(writer);
    }

    #[test]
    fn cancellation_before_io_is_persistent() {
        let (mut reader, writer, cancel) = output_pipe().unwrap();
        cancel.cancel();
        assert_eq!(
            reader.read(&mut [0]).unwrap_err().kind(),
            io::ErrorKind::Interrupted
        );
        drop(writer);
    }
}
