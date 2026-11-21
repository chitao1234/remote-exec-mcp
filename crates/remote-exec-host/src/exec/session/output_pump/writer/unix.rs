use std::os::fd::OwnedFd;
use std::sync::Arc;

use tokio::sync::Mutex;

use super::super::super::reader::wait_writable;
use super::{SessionOutput, SessionWriter};

#[derive(Clone)]
pub(crate) struct Input {
    fd: Arc<OwnedFd>,
    serial: Arc<Mutex<()>>,
}

impl SessionWriter {
    pub(in crate::exec::session) fn unix_pty(fd: Arc<OwnedFd>) -> Self {
        Self::new(Input {
            fd,
            serial: Arc::new(Mutex::new(())),
        })
    }
}

impl Input {
    pub(super) fn serial(&self) -> Arc<Mutex<()>> {
        self.serial.clone()
    }

    pub(super) async fn write(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
        let mut bytes = chars.as_bytes();
        while !bytes.is_empty() {
            if output.control_is_closed() {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::Interrupted,
                    "session is stopping",
                ));
            }
            if tokio::time::Instant::now() >= deadline {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::TimedOut,
                    "session stdin write timed out",
                ));
            }
            match nix::unistd::write(self.fd.as_ref(), bytes) {
                Ok(0) => {
                    return Err(std::io::Error::new(
                        std::io::ErrorKind::BrokenPipe,
                        "session stdin closed",
                    ));
                }
                Ok(count) => bytes = &bytes[count..],
                Err(nix::errno::Errno::EINTR) => continue,
                Err(nix::errno::Errno::EAGAIN) => {
                    wait_writable(self.fd.clone(), &output.inner.control_cancel, deadline).await?;
                }
                Err(error) => return Err(std::io::Error::from(error)),
            }
        }
        Ok(())
    }
}
