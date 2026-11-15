//! Broker-side live exec session output stream.

use remote_exec_host::exec::session::SessionEvent;
use tokio::sync::{mpsc, oneshot};

pub(crate) struct ExecAckRequest {
    pub(crate) through_offset: u64,
    pub(crate) terminal: bool,
    pub(crate) caller_fetch: bool,
    pub(crate) confirmed: Option<oneshot::Sender<()>>,
}

#[derive(Clone)]
pub(crate) struct ExecAcker {
    acks: mpsc::Sender<ExecAckRequest>,
}

impl ExecAcker {
    pub(crate) fn notify_fetch(&self, through_offset: u64) {
        // Caller LRU notifications do not gate output delivery. Capture ACKs
        // remain owned by the relay and carry the actual saved offset.
        let _ = self.acks.try_send(ExecAckRequest {
            through_offset,
            terminal: false,
            caller_fetch: true,
            confirmed: None,
        });
    }

    #[cfg(test)]
    pub(crate) async fn acknowledge_fetch(&self, through_offset: u64) -> bool {
        self.acks
            .send(ExecAckRequest {
                through_offset,
                terminal: false,
                caller_fetch: true,
                confirmed: None,
            })
            .await
            .is_ok()
    }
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
                caller_fetch: false,
                confirmed: None,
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
                caller_fetch: false,
                confirmed: Some(written),
            })
            .await
            .is_err()
        {
            return false;
        }
        confirmed.await.is_ok()
    }

    pub(crate) fn acker(&self) -> ExecAcker {
        ExecAcker {
            acks: self.acks.clone(),
        }
    }
}

impl Drop for ExecStream {
    fn drop(&mut self) {
        for task in &self.tasks {
            task.abort();
        }
    }
}
