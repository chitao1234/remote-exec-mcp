//! Broker-side live exec session output stream.

use remote_exec_host::exec::session::SessionEvent;
use tokio::sync::mpsc;
use tokio::task::JoinHandle;

/// Events and acknowledgement channel for one attached session.
pub(crate) struct ExecStream {
    events: mpsc::Receiver<SessionEvent>,
    acks: mpsc::Sender<u64>,
    tasks: Vec<JoinHandle<()>>,
}

impl ExecStream {
    pub(crate) fn new(
        events: mpsc::Receiver<SessionEvent>,
        acks: mpsc::Sender<u64>,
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
        let _ = self.acks.send(through_offset).await;
    }
}

impl Drop for ExecStream {
    fn drop(&mut self) {
        for task in &self.tasks {
            task.abort();
        }
    }
}
