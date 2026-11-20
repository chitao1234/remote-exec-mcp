//! Native cancellation belongs to the source session, independently of process
//! exit and output EOF. Abandon wakes a physical read and cleanup still joins it.

#[cfg(unix)]
mod unix {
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
            // Native poll is level-triggered. Raw exec descriptors must not
            // rely on AsyncFd rearming Mio's poll selector (Tokio #8620).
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
                    return Ok(
                        descriptors[0].revents == 0 && !self.cancelled.load(Ordering::Acquire)
                    );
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

    pub(crate) struct OutputReader {
        fd: Arc<OwnedFd>,
        wait: PollWait,
    }

    impl OutputReader {
        pub(crate) fn from_fd(fd: OwnedFd) -> io::Result<(Self, PollWake)> {
            let raw = fd.as_raw_fd();
            let flags = unsafe { nix::libc::fcntl(raw, nix::libc::F_GETFL) };
            if flags < 0
                || unsafe {
                    nix::libc::fcntl(raw, nix::libc::F_SETFL, flags | nix::libc::O_NONBLOCK)
                } < 0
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
            let fd = self.fd.as_raw_fd();
            while !self.wait.cancelled.load(Ordering::Acquire) {
                let count =
                    unsafe { nix::libc::read(fd, buffer.as_mut_ptr().cast(), buffer.len()) };
                if count >= 0 {
                    return Ok(count as usize);
                }
                let error = io::Error::last_os_error();
                match error.kind() {
                    io::ErrorKind::Interrupted => continue,
                    io::ErrorKind::WouldBlock => {
                        if !self.wait.ready(fd, nix::libc::POLLIN)? {
                            break;
                        }
                    }
                    // A PTY reports slave close with EIO rather than read EOF.
                    _ if error.raw_os_error() == Some(nix::libc::EIO) => break,
                    _ => return Err(error),
                }
            }
            Ok(0)
        }
    }
}

#[cfg(unix)]
pub(crate) use unix::OutputReader;
#[cfg(unix)]
pub(super) use unix::wait_writable;

#[cfg(windows)]
pub(super) mod native_wait;
#[cfg(windows)]
mod windows;
#[cfg(all(windows, feature = "winpty"))]
pub(crate) use windows::ReaderWake;
#[cfg(windows)]
pub(crate) use windows::{InputWriter, OutputReader, input_pipe, output_pipe};
