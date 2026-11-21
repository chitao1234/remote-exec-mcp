use std::sync::Arc;

use tokio::sync::Mutex;

use super::super::super::reader::InputWriter;
use super::{SessionOutput, SessionWriter};

#[derive(Clone)]
pub(crate) struct Input(Arc<InputWriter>);

impl SessionWriter {
    pub(in crate::exec::session) fn windows_pty(writer: InputWriter) -> Self {
        Self::new(Input(Arc::new(writer)))
    }
}

impl Input {
    pub(super) fn serial(&self) -> Arc<Mutex<()>> {
        self.0.serial()
    }

    pub(super) async fn write(
        &self,
        chars: &str,
        deadline: tokio::time::Instant,
        output: &SessionOutput,
    ) -> std::io::Result<()> {
        let result = self
            .0
            .write_unserialized(chars.as_bytes(), &output.inner.control_cancel, deadline)
            .await;
        if result.as_ref().is_err_and(|error| {
            matches!(
                error.kind(),
                std::io::ErrorKind::Interrupted | std::io::ErrorKind::TimedOut
            )
        }) {
            if let Err(error) = output.stop_process().await {
                tracing::error!(error = %format!("{error:#}"), "failed to stop exec after interrupted stdin write");
            }
        }
        result
    }
}
