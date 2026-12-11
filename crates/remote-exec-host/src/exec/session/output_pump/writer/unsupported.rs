use std::io::Write;
use std::sync::{Arc, Mutex as StdMutex};

use tokio::sync::Mutex;

use super::super::spawn_capture_worker;
use super::{SessionOutput, SessionWriter};

#[derive(Clone)]
pub(crate) struct Input {
    writer: Arc<StdMutex<Box<dyn Write + Send>>>,
    serial: Arc<Mutex<()>>,
}

impl SessionWriter {
    pub(in crate::exec::session) fn pty(writer: Box<dyn Write + Send>) -> Self {
        Self::new(Input {
            writer: Arc::new(StdMutex::new(writer)),
            serial: Arc::new(Mutex::new(())),
        })
    }
}

impl Input {
    pub(super) fn serial(&self) -> Arc<Mutex<()>> {
        self.serial.clone()
    }

    pub(super) async fn write(
        self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
        let writer = self.writer;
        let text = chars.to_string();
        let (done, result) = tokio::sync::oneshot::channel();
        let worker = spawn_capture_worker("remote-exec-stdin", move || {
            let result = writer
                .lock()
                .map_err(|_| std::io::Error::other("session stdin mutex poisoned"))
                .and_then(|mut writer| {
                    writer.write_all(text.as_bytes())?;
                    writer.flush()?;
                    Ok(())
                });
            let _ = done.send(result);
        })?;
        output.inner.io_workers.lock().await.push(worker);
        tokio::pin!(result);
        let interrupted = tokio::select! {
            biased;
            _ = output.control_cancelled() => std::io::Error::new(std::io::ErrorKind::Interrupted, "session is stopping"),
            _ = tokio::time::sleep_until(deadline) => std::io::Error::new(std::io::ErrorKind::TimedOut, "session stdin write timed out"),
            result = &mut result => return result.map_err(|_| std::io::Error::other("stdin worker ended without result"))?,
        };
        // A synchronous write is interrupted by terminating its own
        // process/pipe, then its actual worker is joined before returning.
        if let Err(error) = output.stop_process().await {
            tracing::error!(error = %format!("{error:#}"), "failed to stop exec after interrupted stdin write");
        }
        if let Ok(Err(error)) = result.await {
            tracing::debug!(%error, "interrupted stdin worker completed with a secondary error");
        }
        Err(interrupted)
    }
}
