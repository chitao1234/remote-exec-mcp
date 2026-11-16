//! Output subscription and independently meaningful replay progress.
use remote_exec_proto::wire_contract::{ExecReadFailure, GapInfo, ReplayInfo, SourceTerminal};
use tokio::sync::mpsc;

#[derive(Debug)]
pub(crate) enum ExecEvent {
    Replay(ReplayInfo),
    Output { from_offset: u64, text: String },
    Gap(GapInfo),
    Terminal(SourceTerminal),
    ReadFailure(ExecReadFailure),
}
#[derive(Clone)]
pub(crate) struct ExecProgressSender {
    updates: mpsc::Sender<u64>,
}
impl ExecProgressSender {
    pub(crate) fn publish(&self, through: u64) {
        let _ = self.updates.try_send(through);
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
        updates: mpsc::Sender<u64>,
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
