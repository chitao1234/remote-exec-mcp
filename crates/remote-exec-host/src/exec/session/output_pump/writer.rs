use std::io;
use std::sync::{Arc, Mutex as StdMutex};

use super::{STDIN_CLOSED_MESSAGE, SessionOutput};

#[cfg(unix)]
#[path = "writer/unix.rs"]
mod native;
#[cfg(windows)]
#[path = "writer/windows.rs"]
mod native;
#[cfg(not(any(unix, windows)))]
#[path = "writer/unsupported.rs"]
mod native;

fn stdin_closed() -> io::Error {
    io::Error::new(io::ErrorKind::BrokenPipe, STDIN_CLOSED_MESSAGE)
}

/// All clones share closure of the native input endpoint.
#[derive(Clone)]
pub(crate) enum SessionWriter {
    Native(Arc<StdMutex<Option<native::Input>>>),
    Closed,
}

impl SessionWriter {
    fn new(input: native::Input) -> Self {
        Self::Native(Arc::new(StdMutex::new(Some(input))))
    }

    fn snapshot(&self) -> Option<native::Input> {
        match self {
            Self::Native(handle) => handle.lock().unwrap_or_else(|p| p.into_inner()).clone(),
            Self::Closed => None,
        }
    }

    pub(super) fn close(&self) {
        if let Self::Native(handle) = self {
            *handle.lock().unwrap_or_else(|p| p.into_inner()) = None;
        }
    }

    pub(crate) async fn acquire(
        &self,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<tokio::sync::OwnedMutexGuard<()>> {
        let serial = self.snapshot().ok_or_else(stdin_closed)?.serial();
        tokio::select! {
            biased;
            _ = output.control_cancelled() => Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "session is stopping")),
            result = tokio::time::timeout_at(deadline, serial.lock_owned()) => {
                result.map_err(|_| std::io::Error::new(std::io::ErrorKind::TimedOut, "session stdin write timed out"))
            }
        }
    }

    pub(crate) async fn write(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
        if chars.is_empty() {
            return Ok(());
        }
        let _serial = self.acquire(deadline, output).await?;
        self.write_unserialized(chars, deadline, output).await
    }

    /// The finite input owner holds acquire() across all of its data blocks.
    pub(crate) async fn write_unserialized(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
        self.snapshot()
            .ok_or_else(stdin_closed)?
            .write(chars, deadline, output)
            .await
    }
}
