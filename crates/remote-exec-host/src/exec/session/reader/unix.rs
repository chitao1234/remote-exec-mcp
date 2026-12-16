use std::io::{self, Read};
use std::net::Shutdown;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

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

pub(crate) type ReaderWake = PollWake;

pub(crate) struct OutputReader {
    fd: Arc<OwnedFd>,
    wait: PollWait,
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
        Ok((
            Self {
                fd: Arc::new(fd),
                wait,
            },
            wake,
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
            if self.wait.cancelled.load(Ordering::Acquire) {
                return Ok(0);
            }
            let count = unsafe { nix::libc::read(fd, buffer.as_mut_ptr().cast(), buffer.len()) };
            if count >= 0 {
                return Ok(count as usize);
            }
            let error = io::Error::last_os_error();
            match error.kind() {
                io::ErrorKind::Interrupted => continue,
                io::ErrorKind::WouldBlock => {
                    if !self.wait.ready(fd, nix::libc::POLLIN)? {
                        continue;
                    }
                }
                // A PTY reports slave close with EIO rather than read EOF.
                _ if error.raw_os_error() == Some(nix::libc::EIO) => {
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

    fn raw_terminal(fd: RawFd) {
        use nix::sys::termios::{SetArg, cfmakeraw, tcgetattr, tcsetattr};
        let fd = unsafe { std::os::fd::BorrowedFd::borrow_raw(fd) };
        let mut settings = tcgetattr(fd).unwrap();
        cfmakeraw(&mut settings);
        tcsetattr(fd, SetArg::TCSANOW, &settings).unwrap();
    }

    #[test]
    fn stop_wakes_a_read_without_an_inherited_writer_closing() {
        let (mut reader, writer, wake) = pipe();
        let (entered, ready) = std::sync::mpsc::channel();
        let (done, result) = std::sync::mpsc::channel();
        let worker = std::thread::spawn(move || {
            entered.send(()).unwrap();
            done.send(reader.read(&mut [0; 32])).unwrap();
        });
        ready.recv().unwrap();
        wake.cancel();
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
    fn stop_ends_pty_capture_without_waiting_for_slave_close() {
        let pty = nix::pty::openpty(None, None).unwrap();
        raw_terminal(pty.slave.as_raw_fd());
        let (mut reader, wake) = OutputReader::from_fd(pty.master).unwrap();
        let mut writer = std::fs::File::from(pty.slave);
        writer.write_all(b"pty-tail").unwrap();
        let mut poll = nix::libc::pollfd {
            fd: reader.fd.as_raw_fd(),
            events: nix::libc::POLLIN,
            revents: 0,
        };
        assert_eq!(unsafe { nix::libc::poll(&mut poll, 1, 2000) }, 1);
        let mut bytes = [0; 32];
        assert_eq!(reader.read(&mut bytes).unwrap(), b"pty-tail".len());
        wake.cancel();
        writer.write_all(b"later").unwrap();
        assert_eq!(reader.read(&mut bytes).unwrap(), 0);
    }

    #[test]
    #[cfg(not(target_os = "macos"))]
    fn pty_eof_preserves_buffered_output() {
        let pty = nix::pty::openpty(None, None).unwrap();
        raw_terminal(pty.slave.as_raw_fd());
        let (mut reader, _wake) = OutputReader::from_fd(pty.master).unwrap();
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
        let mut bytes = Vec::new();
        reader.read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"pty-final-tail");
    }
}
