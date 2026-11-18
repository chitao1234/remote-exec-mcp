//! Native cancellation belongs to the source session, independently of process
//! exit and output EOF. Abandon wakes a physical read and cleanup still joins it.

#[cfg(unix)]
mod unix {
    use std::io;
    use std::os::fd::{AsRawFd, OwnedFd};
    use std::pin::Pin;
    use std::sync::Arc;
    use std::task::{Context, Poll, ready};

    use tokio::io::{AsyncRead, ReadBuf, unix::AsyncFd};

    pub(crate) struct OutputReader(Arc<AsyncFd<OwnedFd>>);

    impl OutputReader {
        pub(crate) fn from_fd(fd: OwnedFd) -> io::Result<Self> {
            let raw = fd.as_raw_fd();
            let flags = unsafe { nix::libc::fcntl(raw, nix::libc::F_GETFL) };
            if flags < 0
                || unsafe {
                    nix::libc::fcntl(raw, nix::libc::F_SETFL, flags | nix::libc::O_NONBLOCK)
                } < 0
            {
                return Err(io::Error::last_os_error());
            }
            Ok(Self(Arc::new(AsyncFd::new(fd)?)))
        }

        pub(crate) fn shared_fd(&self) -> Arc<AsyncFd<OwnedFd>> {
            self.0.clone()
        }
    }

    impl AsyncRead for OutputReader {
        fn poll_read(
            self: Pin<&mut Self>,
            cx: &mut Context<'_>,
            buffer: &mut ReadBuf<'_>,
        ) -> Poll<io::Result<()>> {
            if buffer.remaining() == 0 {
                return Poll::Ready(Ok(()));
            }
            loop {
                let mut readiness = ready!(self.0.poll_read_ready(cx))?;
                match readiness.try_io(|fd| {
                    let target = buffer.initialize_unfilled();
                    let count = unsafe {
                        nix::libc::read(
                            fd.get_ref().as_raw_fd(),
                            target.as_mut_ptr().cast(),
                            target.len(),
                        )
                    };
                    if count >= 0 {
                        Ok(count as usize)
                    } else {
                        let error = io::Error::last_os_error();
                        // A PTY reports slave close with EIO rather than read EOF.
                        if error.raw_os_error() == Some(nix::libc::EIO) {
                            Ok(0)
                        } else {
                            Err(error)
                        }
                    }
                }) {
                    Ok(Ok(count)) => {
                        buffer.advance(count);
                        return Poll::Ready(Ok(()));
                    }
                    Ok(Err(error)) if error.kind() == io::ErrorKind::Interrupted => continue,
                    Ok(Err(error)) => return Poll::Ready(Err(error)),
                    Err(_) => continue,
                }
            }
        }
    }
}

#[cfg(unix)]
pub(crate) use unix::OutputReader;

#[cfg(windows)]
pub(super) mod native_wait;
#[cfg(windows)]
mod windows;
#[cfg(all(windows, feature = "winpty"))]
pub(crate) use windows::ReaderWake;
#[cfg(windows)]
pub(crate) use windows::{InputWriter, OutputReader, input_pipe, output_pipe};
