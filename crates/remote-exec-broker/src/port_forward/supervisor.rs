mod mux;
mod open;

use remote_exec_proto::public::ForwardPortEntry;
use tokio::task::JoinHandle;

use super::FORWARD_TASK_STOP_TIMEOUT;
use super::store::{OpenForwardReservation, PortForwardRecord};

pub use open::open_forward;

pub struct OpenedForward {
    pub record: PortForwardRecord,
    reservation: OpenForwardReservation,
}

impl OpenedForward {
    pub fn entry(&self) -> &ForwardPortEntry {
        self.record.entry()
    }

    pub(super) fn from_mux(record: PortForwardRecord, reservation: OpenForwardReservation) -> Self {
        Self {
            record,
            reservation,
        }
    }

    pub async fn register_and_start(
        self,
        store: super::store::PortForwardStore,
    ) -> anyhow::Result<()> {
        if let Err(err) = store.commit_open(self.reservation, self.record).await {
            let message = err.to_string();
            let _ = super::store::close_record(err.into_record()).await;
            return Err(anyhow::anyhow!(message));
        }
        Ok(())
    }

    pub async fn close_unregistered(self) -> ForwardPortEntry {
        drop(self.reservation);
        super::store::close_record(self.record).await
    }
}

pub(super) async fn wait_for_forward_task_stop(task: JoinHandle<()>) -> anyhow::Result<()> {
    match tokio::time::timeout(FORWARD_TASK_STOP_TIMEOUT, task).await {
        Ok(Ok(())) => Ok(()),
        Ok(Err(error)) => Err(anyhow::anyhow!("forward task stopped: {error}")),
        Err(_) => Err(anyhow::anyhow!(
            "forward task did not stop within {FORWARD_TASK_STOP_TIMEOUT:?}"
        )),
    }
}
