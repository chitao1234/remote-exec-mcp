//! Broker-side live exec session output stream.

use remote_exec_host::exec::session::SessionEvent;
use tokio::sync::{mpsc, oneshot};

pub(crate) struct ExecAckRequest {
    pub(crate) through_offset: u64,
    pub(crate) terminal: bool,
    pub(crate) written: Option<oneshot::Sender<()>>,
}
use tokio::task::JoinHandle;

/// Events and acknowledgement channel for one attached session.
pub(crate) struct ExecStream {
    events: mpsc::Receiver<SessionEvent>,
    acks: mpsc::Sender<ExecAckRequest>,
    tasks: Vec<JoinHandle<()>>,
}

impl ExecStream {
    pub(crate) fn new(
        events: mpsc::Receiver<SessionEvent>,
        acks: mpsc::Sender<ExecAckRequest>,
        tasks: Vec<JoinHandle<()>>,
    ) -> Self {
        Self {
            events,
            acks,
            tasks,
        }
    }

    pub(crate) async fn recv(&mut self) -> Option<SessionEvent> {
        self.events.recv().await
    }

    pub(crate) async fn acknowledge(&self, through_offset: u64) {
        let _ = self
            .acks
            .send(ExecAckRequest {
                through_offset,
                terminal: false,
                written: None,
            })
            .await;
    }

    pub(crate) async fn acknowledge_terminal(&self, through_offset: u64) -> bool {
        let (written, confirmed) = oneshot::channel();
        if self
            .acks
            .send(ExecAckRequest {
                through_offset,
                terminal: true,
                written: Some(written),
            })
            .await
            .is_err()
        {
            return false;
        }
        confirmed.await.is_ok()
    }
}

impl Drop for ExecStream {
    fn drop(&mut self) {
        for task in &self.tasks {
            task.abort();
        }
    }
}
