//! Native cancellation belongs to the source session, independently of process
//! exit and output EOF. Abandon wakes a physical read and cleanup still joins it.

#[cfg(unix)]
mod unix {
    use std::io;
    use std::net::Shutdown;
    use std::os::fd::{AsRawFd, RawFd};
    use std::os::unix::net::UnixStream;

    pub(crate) struct ReaderWake(UnixStream);
    pub(crate) struct ReadWait(UnixStream);

    pub(crate) fn cancellation() -> io::Result<(ReaderWake, ReadWait)> {
        let (wake, wait) = UnixStream::pair()?;
        Ok((ReaderWake(wake), ReadWait(wait)))
    }

    impl ReaderWake {
        pub(crate) fn cancel(&self) {
            // Persistent HUP wakes poll even when cancellation precedes the read.
            let _ = self.0.shutdown(Shutdown::Write);
        }
    }

    impl ReadWait {
        pub(crate) fn ready(&self, output: RawFd) -> io::Result<bool> {
            let mut descriptors = [
                nix::libc::pollfd {
                    fd: self.0.as_raw_fd(),
                    events: nix::libc::POLLIN,
                    revents: 0,
                },
                nix::libc::pollfd {
                    fd: output,
                    events: nix::libc::POLLIN,
                    revents: 0,
                },
            ];
            loop {
                if unsafe { nix::libc::poll(descriptors.as_mut_ptr(), 2, -1) } >= 0 {
                    return Ok(descriptors[0].revents == 0);
                }
                let error = io::Error::last_os_error();
                if error.kind() != io::ErrorKind::Interrupted {
                    return Err(error);
                }
            }
        }
    }
}

#[cfg(unix)]
pub(crate) use unix::{ReadWait, cancellation};

#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub(crate) use windows::output_pipe;
#[cfg(all(windows, feature = "winpty"))]
pub(crate) use windows::{OutputReader, ReaderWake};
