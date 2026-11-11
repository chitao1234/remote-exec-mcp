//! Per-broker current-connection fencing.

use std::collections::HashMap;
use std::sync::Mutex;

use tokio_util::sync::CancellationToken;

#[derive(Debug, Default)]
pub(crate) struct MuxRegistry {
    connections: Mutex<HashMap<String, ConnectionEntry>>,
}

#[derive(Debug)]
struct ConnectionEntry {
    connection_id: String,
    cancel: CancellationToken,
}

impl MuxRegistry {
    /// Make `connection_id` current for `broker_id` and return the previous
    /// connection's cancellation token.
    pub(crate) fn install(
        &self,
        broker_id: &str,
        connection_id: &str,
        cancel: CancellationToken,
    ) -> Option<CancellationToken> {
        let mut connections = self.connections.lock().expect("mux registry poisoned");
        connections
            .insert(
                broker_id.to_string(),
                ConnectionEntry {
                    connection_id: connection_id.to_string(),
                    cancel,
                },
            )
            .map(|entry| entry.cancel)
    }

    /// Remove `connection_id` only if it is still current for `broker_id`.
    pub(crate) fn remove(&self, broker_id: &str, connection_id: &str) {
        let mut connections = self.connections.lock().expect("mux registry poisoned");
        let current = connections
            .get(broker_id)
            .is_some_and(|entry| entry.connection_id == connection_id);
        if current {
            connections.remove(broker_id);
        }
    }
}
