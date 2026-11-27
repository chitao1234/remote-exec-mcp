//! Output subscription and independently meaningful replay progress.
use remote_exec_host::exec::session::SessionTerminal;
use remote_exec_proto::wire_contract::{ExecReadFailure, GapInfo, ReplayInfo};
use tokio::sync::{mpsc, watch};

use crate::daemon_client::DaemonClientError;

#[derive(Debug)]
pub(crate) enum ExecEvent {
    Replay(ReplayInfo),
    Output {
        from_offset: u64,
        text: bytes::Bytes,
    },
    Gap(GapInfo),
    Terminal(SessionTerminal),
    ReadFailure(Box<ExecReadFailure>),
    // Failure of this attachment, not a terminal result of the source process.
    Interrupted(Box<DaemonClientError>),
}
impl ExecEvent {
    pub(crate) fn interrupted(error: DaemonClientError) -> Self {
        Self::Interrupted(Box::new(error))
    }
}
#[derive(Clone)]
pub(crate) struct ExecProgressSender {
    updates: watch::Sender<u64>,
}
impl ExecProgressSender {
    pub(crate) fn publish(&self, through: u64) {
        self.updates.send_if_modified(|latest| {
            if through <= *latest {
                return false;
            }
            *latest = through;
            true
        });
    }
}
pub(crate) struct ExecStream {
    events: mpsc::Receiver<ExecEvent>,
    progress: ExecProgressSender,
    task: tokio::task::JoinHandle<()>,
}
impl ExecStream {
    pub(crate) fn new(
        events: mpsc::Receiver<ExecEvent>,
        updates: watch::Sender<u64>,
        task: tokio::task::JoinHandle<()>,
    ) -> Self {
        Self {
            events,
            progress: ExecProgressSender { updates },
            task,
        }
    }
    pub(crate) async fn recv(&mut self) -> Option<ExecEvent> {
        self.events.recv().await
    }
    pub(crate) fn saved(&self, through: u64) {
        self.progress.publish(through);
    }
}
impl Drop for ExecStream {
    fn drop(&mut self) {
        self.task.abort();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn output_queue_slots_remain_compact() {
        assert!(std::mem::size_of::<ExecEvent>() <= 64);
    }

    #[tokio::test]
    async fn saved_progress_keeps_the_maximum_while_a_previous_update_is_in_flight() {
        let (updates, mut receiver) = watch::channel(0);
        let progress = ExecProgressSender { updates };
        progress.publish(1);
        receiver.changed().await.unwrap();
        assert_eq!(*receiver.borrow_and_update(), 1);
        // The consumer is occupied flushing the previous frame. There is no
        // later output event to rescue the final saved cursor.
        for through in 2..=1000 {
            progress.publish(through);
        }
        progress.publish(4);
        receiver.changed().await.unwrap();
        assert_eq!(*receiver.borrow_and_update(), 1000);
    }
}
