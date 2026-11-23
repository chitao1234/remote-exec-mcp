use std::io::{self, Read};
use std::net::Shutdown;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

use super::{ReadControl, ReadInterest};

pub(crate) struct PollWake {
    socket: UnixStream,
    cancelled: Arc<AtomicBool>,
}

pub(crate) struct PollWait {
    socket: UnixStream,
    cancelled: Arc<AtomicBool>,
}

pub(crate) fn poll_cancellation() -> io::Result<(PollWake, PollWait)> {
    let (wake, wait) = UnixStream::pair()?;
    let cancelled = Arc::new(AtomicBool::new(false));
    Ok((
        PollWake {
            socket: wake,
            cancelled: cancelled.clone(),
        },
        PollWait {
            socket: wait,
            cancelled,
        },
    ))
}

impl PollWake {
    pub(crate) fn cancel(&self) {
        self.cancelled.store(true, Ordering::Release);
        // EOF remains observable even if the worker has not entered poll yet.
        let _ = self.socket.shutdown(Shutdown::Write);
    }
}

impl Drop for PollWake {
    fn drop(&mut self) {
        self.cancel();
    }
}

impl PollWait {
    pub(crate) fn ready(&self, fd: RawFd, events: nix::libc::c_short) -> io::Result<bool> {
        // Native poll gives exec pipes and PTYs level-triggered readiness and
        // lets cancellation wake this wait independently of EOF. Tokio 1.54
        // fixed child stdio (Tokio #8042). Raw descriptors using AsyncFd have a
        // separate rearm issue (Tokio #8620). Before switching backends, verify
        // repeated I/O after WouldBlock with Mio's poll selector.
        let mut descriptors = [
            nix::libc::pollfd {
                fd: self.socket.as_raw_fd(),
                events: nix::libc::POLLIN,
                revents: 0,
            },
            nix::libc::pollfd {
                fd,
                events,
                revents: 0,
            },
        ];
        while !self.cancelled.load(Ordering::Acquire) {
            if unsafe { nix::libc::poll(descriptors.as_mut_ptr(), 2, -1) } >= 0 {
                return Ok(descriptors[0].revents == 0 && !self.cancelled.load(Ordering::Acquire));
            }
            let error = io::Error::last_os_error();
            if error.kind() != io::ErrorKind::Interrupted {
                return Err(error);
            }
        }
        Ok(false)
    }
}

pub(crate) async fn wait_writable(
    fd: Arc<OwnedFd>,
    cancel: &tokio_util::sync::CancellationToken,
    deadline: tokio::time::Instant,
) -> io::Result<()> {
    let (wake, wait) = poll_cancellation()?;
    // Only the readiness wait runs off-thread. The stdin owner performs
    // every write, so dropping its future cannot leave a writer behind.
    let mut worker =
        tokio::task::spawn_blocking(move || wait.ready(fd.as_raw_fd(), nix::libc::POLLOUT));
    let reason = tokio::select! {
        biased;
        _ = cancel.cancelled() => io::Error::new(io::ErrorKind::Interrupted, "session is stopping"),
        _ = tokio::time::sleep_until(deadline) => io::Error::new(io::ErrorKind::TimedOut, "session stdin write timed out"),
        result = &mut worker => {
            return match result.map_err(io::Error::other)?? {
                true => Ok(()),
                false => Err(io::Error::new(io::ErrorKind::Interrupted, "session is stopping")),
            };
        }
    };
    wake.cancel();
    worker.abort(); // If the blocking pool has not started this wait.
    let _ = worker.await;
    Err(reason)
}

pub(crate) struct ReaderWake {
    control: Arc<ReadControl>,
    wake: PollWake,
}

impl ReaderWake {
    pub(crate) fn finish(&self) {
        self.control.finish();
        self.wake.cancel();
    }

    pub(crate) fn cancel(&self) {
        self.control.abandon();
        self.wake.cancel();
    }
}

impl Drop for ReaderWake {
    fn drop(&mut self) {
        self.cancel();
    }
}

pub(crate) struct OutputReader {
    fd: Arc<OwnedFd>,
    wait: PollWait,
    control: Arc<ReadControl>,
    remaining: Option<usize>,
}

impl OutputReader {
    pub(crate) fn from_fd(fd: OwnedFd) -> io::Result<(Self, ReaderWake)> {
        let raw = fd.as_raw_fd();
        let flags = unsafe { nix::libc::fcntl(raw, nix::libc::F_GETFL) };
        if flags < 0
            || unsafe { nix::libc::fcntl(raw, nix::libc::F_SETFL, flags | nix::libc::O_NONBLOCK) }
                < 0
        {
            return Err(io::Error::last_os_error());
        }
        let (wake, wait) = poll_cancellation()?;
        let control = Arc::new(ReadControl::new());
        Ok((
            Self {
                fd: Arc::new(fd),
                wait,
                control: control.clone(),
                remaining: None,
            },
            ReaderWake { control, wake },
        ))
    }

    pub(crate) fn shared_fd(&self) -> Arc<OwnedFd> {
        self.fd.clone()
    }
}

impl Read for OutputReader {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if buffer.is_empty() {
            return Ok(0);
        }
        let fd = self.fd.as_raw_fd();
        loop {
            let limit = match self.control.interest() {
                ReadInterest::Abandon => return Ok(0),
                ReadInterest::Capture => buffer.len(),
                ReadInterest::Finish => {
                    let remaining = match self.remaining {
                        Some(remaining) => remaining,
                        None => {
                            let mut available: nix::libc::c_int = 0;
                            let result = loop {
                                let result = unsafe {
                                    nix::libc::ioctl(fd, nix::libc::FIONREAD, &mut available)
                                };
                                if result >= 0
                                    || io::Error::last_os_error().kind()
                                        != io::ErrorKind::Interrupted
                                {
                                    break result;
                                }
                            };
                            if result < 0 {
                                return Err(crate::error::io_context(
                                    io::Error::last_os_error(),
                                    "ioctl(FIONREAD) while selecting final exec output",
                                ));
                            }
                            let available = usize::try_from(available).map_err(|_| {
                                io::Error::other("negative remaining exec output byte count")
                            })?;
                            self.remaining = Some(available);
                            available
                        }
                    };
                    if remaining == 0 {
                        return Ok(0);
                    }
                    remaining.min(buffer.len())
                }
            };
            let count = unsafe { nix::libc::read(fd, buffer.as_mut_ptr().cast(), limit) };
            if count >= 0 {
                if let Some(remaining) = &mut self.remaining {
                    *remaining = if count == 0 {
                        0
                    } else {
                        *remaining - count as usize
                    };
                }
                return Ok(count as usize);
            }
            let error = io::Error::last_os_error();
            match error.kind() {
                io::ErrorKind::Interrupted => continue,
                io::ErrorKind::WouldBlock => {
                    if self.remaining.is_some() {
                        // Availability is a native best-effort upper bound.
                        // Finish never waits for later writers to fill it.
                        self.remaining = Some(0);
                        return Ok(0);
                    }
                    if !self.wait.ready(fd, nix::libc::POLLIN)? {
                        continue;
                    }
                }
                // A PTY reports slave close with EIO rather than read EOF.
                _ if error.raw_os_error() == Some(nix::libc::EIO) => {
                    if self.remaining.is_some() {
                        self.remaining = Some(0);
                    }
                    return Ok(0);
                }
                _ => return Err(error),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use std::os::fd::{FromRawFd, IntoRawFd};
    use std::time::Duration;

    fn pipe() -> (OutputReader, os_pipe::PipeWriter, ReaderWake) {
        let (read, write) = os_pipe::pipe().unwrap();
        let fd = unsafe { OwnedFd::from_raw_fd(read.into_raw_fd()) };
        let (reader, wake) = OutputReader::from_fd(fd).unwrap();
        (reader, write, wake)
    }

    #[test]
    fn finish_before_first_read_keeps_a_multi_read_tail_without_waiting_for_eof() {
        let (mut reader, mut writer, wake) = pipe();
        let tail: Vec<u8> = (0..4096).map(|i| (i % 251) as u8).collect();
        writer.write_all(&tail).unwrap();
        wake.finish();
        let mut output = Vec::new();
        let mut buffer = [0; 127];
        loop {
            let count = reader.read(&mut buffer).unwrap();
            if count == 0 {
                break;
            }
            output.extend_from_slice(&buffer[..count]);
        }
        assert_eq!(output, tail);
        // This writer never closed: finish must be independent of real EOF.
        writer.write_all(b"later").unwrap();
        assert_eq!(reader.read(&mut buffer).unwrap(), 0);
    }

    #[test]
    fn finish_does_not_expand_its_cutoff_when_more_output_arrives() {
        let (mut reader, mut writer, wake) = pipe();
        writer.write_all(b"selected-tail").unwrap();
        wake.finish();
        let mut first = [0; 3];
        assert_eq!(reader.read(&mut first).unwrap(), first.len());
        assert_eq!(&first, b"sel");
        writer.write_all(b"future-output").unwrap();
        let mut rest = Vec::new();
        reader.read_to_end(&mut rest).unwrap();
        assert_eq!(rest, b"ected-tail");
        let mut available = 0;
        assert_eq!(
            unsafe { nix::libc::ioctl(reader.fd.as_raw_fd(), nix::libc::FIONREAD, &mut available) },
            0
        );
        assert_eq!(available, b"future-output".len() as i32);
    }

    #[test]
    fn finish_wakes_a_read_without_an_inherited_writer_closing() {
        let (mut reader, writer, wake) = pipe();
        let (entered, ready) = std::sync::mpsc::channel();
        let (done, result) = std::sync::mpsc::channel();
        let worker = std::thread::spawn(move || {
            entered.send(()).unwrap();
            done.send(reader.read(&mut [0; 32])).unwrap();
        });
        ready.recv().unwrap();
        wake.finish();
        assert_eq!(
            result
                .recv_timeout(Duration::from_secs(2))
                .unwrap()
                .unwrap(),
            0
        );
        worker.join().unwrap();
        drop(writer);
    }

    #[test]
    fn abandonment_overrides_a_partially_drained_tail() {
        let (mut reader, mut writer, wake) = pipe();
        writer.write_all(b"selected-tail").unwrap();
        wake.finish();
        assert_eq!(reader.read(&mut [0]).unwrap(), 1);
        wake.cancel();
        wake.finish(); // A later finish request cannot reacquire capture rights.
        assert_eq!(reader.read(&mut [0; 32]).unwrap(), 0);
    }

    #[test]
    fn finite_pty_tail_does_not_require_the_slave_to_close() {
        let pty = nix::pty::openpty(None, None).unwrap();
        let (mut reader, wake) = OutputReader::from_fd(pty.master).unwrap();
        let mut writer = std::fs::File::from(pty.slave);
        writer.write_all(b"pty-tail").unwrap();
        let mut poll = nix::libc::pollfd {
            fd: reader.fd.as_raw_fd(),
            events: nix::libc::POLLIN,
            revents: 0,
        };
        assert_eq!(unsafe { nix::libc::poll(&mut poll, 1, 2000) }, 1);
        wake.finish();
        let mut bytes = Vec::new();
        reader.read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"pty-tail");
    }

    #[test]
    fn finish_after_pty_slave_close_preserves_buffered_output() {
        let pty = nix::pty::openpty(None, None).unwrap();
        let (mut reader, wake) = OutputReader::from_fd(pty.master).unwrap();
        let mut writer = std::fs::File::from(pty.slave);
        writer.write_all(b"pty-final-tail").unwrap();
        // The terminal driver can defer its flip-buffer work after write().
        // Test a buffered tail at close, not data still pending in that driver.
        let mut poll = nix::libc::pollfd {
            fd: reader.fd.as_raw_fd(),
            events: nix::libc::POLLIN,
            revents: 0,
        };
        assert_eq!(unsafe { nix::libc::poll(&mut poll, 1, 2000) }, 1);
        drop(writer);
        wake.finish();
        let mut bytes = Vec::new();
        reader.read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"pty-final-tail");
    }

    #[test]
    fn native_tail_query_failure_remains_a_capture_error() {
        let fd = OwnedFd::from(std::fs::File::open("/dev/null").unwrap());
        let (mut reader, wake) = OutputReader::from_fd(fd).unwrap();
        wake.finish();
        let error = reader.read(&mut [0; 16]).unwrap_err();
        assert!(error.to_string().contains("ioctl(FIONREAD)"));
        assert!(std::error::Error::source(&error).is_some());
    }
}
