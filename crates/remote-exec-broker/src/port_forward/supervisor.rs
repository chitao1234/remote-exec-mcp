mod mux;
mod open;

use remote_exec_proto::public::ForwardPortEntry;

use super::store::PortForwardStore;

pub use open::open_forward;

/// The caller's interest in an internally owned, not-yet-published forward.
/// Dropping this guard cancels setup; the registered owner performs cleanup.
pub struct OpenedForward {
    entry: ForwardPortEntry,
    store: PortForwardStore,
    pending: bool,
}

impl OpenedForward {
    pub fn entry(&self) -> &ForwardPortEntry {
        &self.entry
    }

    pub(super) fn new(entry: ForwardPortEntry, store: PortForwardStore) -> Self {
        Self {
            entry,
            store,
            pending: true,
        }
    }

    pub(super) fn prepared(&mut self, entry: ForwardPortEntry) {
        self.entry = entry;
    }

    pub fn accept(&mut self) {
        self.pending = false;
    }

    pub fn cancel(&self) {
        self.store.abandon_open(self.entry.forward_id.as_str());
    }

    pub async fn close_unregistered(self) -> ForwardPortEntry {
        self.cancel();
        let _ = self.store.close(&[self.entry.forward_id.clone()]).await;
        let mut entry = self.entry.clone();
        entry.status = remote_exec_proto::public::ForwardPortStatus::Closed;
        entry.phase = remote_exec_proto::public::ForwardPortPhase::Closed;
        entry
    }
}

impl Drop for OpenedForward {
    fn drop(&mut self) {
        if self.pending {
            self.store.abandon_open(self.entry.forward_id.as_str());
        }
    }
}
