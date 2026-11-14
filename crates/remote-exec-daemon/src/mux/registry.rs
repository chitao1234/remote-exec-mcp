//! Per-broker current-connection fencing and object ownership state.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use tokio_util::sync::CancellationToken;

use crate::ownership::{Ownership, OwnershipLimits};

use super::forward::ForwardRegistry;

pub(crate) struct MuxRegistry {
    connections: Mutex<HashMap<String, ConnectionEntry>>,
    ownership: Ownership,
    forwards: Arc<ForwardRegistry>,
    allowed_brokers: Option<Vec<String>>,
    expected_broker_id: Option<String>,
}

#[derive(Debug)]
struct ConnectionEntry {
    connection_id: String,
    cancel: CancellationToken,
}

impl Default for MuxRegistry {
    fn default() -> Self {
        Self::new(OwnershipLimits::default(), None, None)
    }
}

impl MuxRegistry {
    pub(crate) fn new(
        limits: OwnershipLimits,
        allowed_brokers: Option<Vec<String>>,
        expected_broker_id: Option<String>,
    ) -> Self {
        let ownership = Ownership::new(limits);
        Self {
            connections: Mutex::new(HashMap::new()),
            forwards: ForwardRegistry::new(ownership.clone(), Duration::from_secs(10)),
            ownership,
            allowed_brokers,
            expected_broker_id,
        }
    }

    pub(crate) fn ownership(&self) -> &Ownership {
        &self.ownership
    }

    pub(crate) fn forwards(&self) -> Arc<ForwardRegistry> {
        self.forwards.clone()
    }

    /// Whether `broker_id` is in the configured principal allowlist. An empty
    /// allowlist accepts any self-asserted broker id (plaintext compatibility).
    pub(crate) fn broker_allowed(&self, broker_id: &str) -> bool {
        match &self.allowed_brokers {
            None => true,
            Some(entries) => entries.iter().any(|entry| entry == broker_id),
        }
    }

    pub(crate) fn broker_expected(&self, broker_id: &str) -> bool {
        self.expected_broker_id
            .as_ref()
            .is_none_or(|expected| expected == broker_id)
    }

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

#[cfg(test)]
mod tests {
    use super::MuxRegistry;
    use crate::ownership::OwnershipLimits;

    #[test]
    fn broker_allowlist_rejects_unlisted_principals() {
        let registry = MuxRegistry::new(
            OwnershipLimits::default(),
            Some(vec!["broker-a".to_string()]),
            None,
        );
        assert!(registry.broker_allowed("broker-a"));
        assert!(!registry.broker_allowed("broker-b"));
    }

    #[test]
    fn empty_allowlist_keeps_plaintext_compatibility() {
        let registry = MuxRegistry::new(OwnershipLimits::default(), None, None);
        assert!(registry.broker_allowed("any"));
    }
}
