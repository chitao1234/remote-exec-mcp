//! Per-broker current-connection fencing and object ownership state.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use tokio_util::sync::CancellationToken;

use crate::ownership::{BrokerOwner, Ownership, OwnershipLimits};

use super::forward::ForwardRegistry;

pub(crate) struct MuxRegistry {
    transcript_maintenance: tokio::sync::OnceCell<()>,
    connections: Mutex<HashMap<String, ConnectionEntry>>,
    ownership: Ownership,
    forwards: Arc<ForwardRegistry>,
    allowed_brokers: Option<Vec<String>>,
    expected_broker_id: Option<String>,
    pub(crate) liveness: remote_exec_mux::LivenessConfig,
    disconnect_ttl: Duration,
}

#[derive(Debug)]
enum ConnectionEntry {
    Connected {
        connection_id: String,
        cancel: CancellationToken,
        owner: Arc<BrokerOwner>,
    },
    Disconnected {
        connection_id: String,
        deadline: tokio::time::Instant,
        timer_cancel: CancellationToken,
        owner: Arc<BrokerOwner>,
    },
}

impl Default for MuxRegistry {
    fn default() -> Self {
        Self::new(
            OwnershipLimits::default(),
            None,
            None,
            Default::default(),
            Duration::from_secs(3600),
        )
    }
}

impl MuxRegistry {
    pub(crate) fn new(
        limits: OwnershipLimits,
        allowed_brokers: Option<Vec<String>>,
        expected_broker_id: Option<String>,
        liveness: remote_exec_mux::LivenessConfig,
        disconnect_ttl: Duration,
    ) -> Self {
        let ownership = Ownership::new(limits);
        Self {
            transcript_maintenance: tokio::sync::OnceCell::new(),
            connections: Mutex::new(HashMap::new()),
            forwards: ForwardRegistry::new(disconnect_ttl),
            ownership,
            allowed_brokers,
            expected_broker_id,
            liveness,
            disconnect_ttl,
        }
    }

    pub(crate) fn forwards(&self) -> Arc<ForwardRegistry> {
        self.forwards.clone()
    }

    pub(crate) async fn start_transcript_maintenance(
        self: &Arc<Self>,
        state: &Arc<crate::AppState>,
    ) {
        self.transcript_maintenance
            .get_or_init(|| async {
                let runtime = Arc::downgrade(state);
                let shutdown = state.shutdown_token();
                state
                    .spawn_background_task("transcript-history", async move {
                        let mut diagnostics = remote_exec_util::reconnect_log::ReconnectLog::new(1);
                        loop {
                            tokio::select! {
                                _ = shutdown.cancelled() => return Ok(()),
                                _ = tokio::time::sleep(Duration::from_secs(60)) => {},
                            }
                            let Some(runtime) = runtime.upgrade() else {
                                return Ok(());
                            };
                            if let Some(store) = runtime.initialized_transcript_store() {
                                match store.maintain().await {
                                    Ok(_) => {
                                        let recovery = diagnostics.connected(0);
                                        if recovery.recovered {
                                            tracing::info!(suppressed_attempts = recovery.suppressed_attempts,
                                                "transcript history maintenance recovered");
                                        }
                                    }
                                    Err(error) => {
                                        let cause = format!("{error:#}");
                                        if diagnostics.failed(0, cause.clone(), false).visible {
                                            tracing::warn!(error = %cause, "transcript history maintenance failed");
                                        }
                                    }
                                }
                            }
                        }
                    })
                    .await;
            })
            .await;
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

    pub(crate) fn current_connection(&self, broker_id: &str) -> Option<String> {
        self.connections
            .lock()
            .expect("mux registry poisoned")
            .get(broker_id)
            .map(|entry| match entry {
                ConnectionEntry::Connected { connection_id, .. }
                | ConnectionEntry::Disconnected { connection_id, .. } => connection_id.clone(),
            })
    }

    pub(crate) async fn install(
        self: &Arc<Self>,
        broker_id: &str,
        connection_id: &str,
        observed: Option<&str>,
        cancel: CancellationToken,
        state: &Arc<crate::AppState>,
    ) -> Result<Ownership, remote_exec_proto::error::Error> {
        let (owner, expired) = {
            let mut connections = self.connections.lock().expect("mux registry poisoned");
            let current = connections.get(broker_id).map(|entry| match entry {
                ConnectionEntry::Connected { connection_id, .. }
                | ConnectionEntry::Disconnected { connection_id, .. } => connection_id.as_str(),
            });
            if current != observed {
                return Err(remote_exec_proto::error::Error::new(
                    remote_exec_proto::rpc::RpcErrorCode::DaemonBusy,
                    "connection changed while candidate was being validated; reconnect to retry",
                ));
            }
            let (owner, expired) = match connections.remove(broker_id) {
                Some(ConnectionEntry::Connected { cancel, owner, .. }) => {
                    // Invalidate queued work before publishing the replacement.
                    cancel.cancel();
                    (owner, None)
                }
                Some(ConnectionEntry::Disconnected {
                    deadline,
                    timer_cancel,
                    owner,
                    ..
                }) => {
                    timer_cancel.cancel();
                    if tokio::time::Instant::now() < deadline {
                        (owner, None)
                    } else {
                        self.ownership.expire(&owner);
                        (BrokerOwner::new(broker_id), Some(owner))
                    }
                }
                None => (BrokerOwner::new(broker_id), None),
            };
            connections.insert(
                broker_id.to_string(),
                ConnectionEntry::Connected {
                    connection_id: connection_id.to_string(),
                    cancel,
                    owner: owner.clone(),
                },
            );
            (owner, expired)
        };
        if let Some(expired) = expired {
            self.spawn_eviction(state, expired).await;
        }
        Ok(self.ownership.bind(owner))
    }

    pub(crate) async fn remove(
        self: &Arc<Self>,
        broker_id: &str,
        connection_id: &str,
        state: &Arc<crate::AppState>,
    ) {
        let pending = {
            let mut connections = self.connections.lock().expect("mux registry poisoned");
            let owner = match connections.get(broker_id) {
                Some(ConnectionEntry::Connected {
                    connection_id: current,
                    owner,
                    ..
                }) if current == connection_id => owner.clone(),
                _ => return,
            };
            let deadline = tokio::time::Instant::now() + self.disconnect_ttl;
            let timer_cancel = CancellationToken::new();
            connections.insert(
                broker_id.to_string(),
                ConnectionEntry::Disconnected {
                    connection_id: connection_id.to_string(),
                    deadline,
                    timer_cancel: timer_cancel.clone(),
                    owner: owner.clone(),
                },
            );
            (deadline, timer_cancel, owner)
        };
        let (deadline, timer_cancel, owner) = pending;
        let registry = self.clone();
        let runtime = state.clone();
        let shutdown = state.shutdown_token();
        state
            .spawn_background_task("broker-disconnect-retention", async move {
                tokio::select! {
                    biased;
                    _ = timer_cancel.cancelled() => return Ok(()),
                    _ = shutdown.cancelled() => {},
                    _ = tokio::time::sleep_until(deadline) => {},
                }
                let accepted = registry.accept_expiry(
                    &owner,
                    tokio::time::Instant::now(),
                    shutdown.is_cancelled(),
                );
                if accepted {
                    registry.evict_owner(&runtime, &owner).await;
                }
                Ok(())
            })
            .await;
    }

    fn accept_expiry(
        &self,
        owner: &Arc<BrokerOwner>,
        now: tokio::time::Instant,
        shutdown: bool,
    ) -> bool {
        let mut connections = self.connections.lock().expect("mux registry poisoned");
        let matches = matches!(connections.get(&owner.principal),
            Some(ConnectionEntry::Disconnected { deadline, owner: current, .. })
                if Arc::ptr_eq(current, owner) && (shutdown || now >= *deadline));
        if matches {
            self.ownership.expire(owner);
            connections.remove(&owner.principal);
        }
        matches
    }

    async fn spawn_eviction(
        self: &Arc<Self>,
        state: &Arc<crate::AppState>,
        owner: Arc<BrokerOwner>,
    ) {
        let registry = self.clone();
        let runtime = state.clone();
        state
            .spawn_background_task("expired-broker-resources", async move {
                registry.evict_owner(&runtime, &owner).await;
                Ok(())
            })
            .await;
    }

    async fn evict_owner(&self, state: &Arc<crate::AppState>, owner: &BrokerOwner) {
        tracing::info!(broker_id = %owner.principal, "broker disconnect retention expired; evicting resources");
        let sessions = async {
            let ids = state.exec_session_ids_for_owner(&owner.token).await;
            futures_util::future::join_all(ids.into_iter().map(|id| async move {
                let mut backoff = Duration::from_millis(100);
                let mut diagnostics = remote_exec_util::reconnect_log::ReconnectLog::new(1);
                loop {
                    match state.evict_exec_session(&id).await {
                        Ok(_) => {
                            let recovery = diagnostics.connected(0);
                            if recovery.recovered {
                                tracing::info!(session_id = %id, suppressed_attempts = recovery.suppressed_attempts,
                                    "expired broker session cleanup recovered");
                            }
                            break;
                        }
                        Err(error) => {
                            let cause = format!("{error:#}");
                            let report = diagnostics.failed(0, cause.clone(), false);
                            if report.visible {
                                tracing::warn!(error = %cause, session_id = %id, "expired broker session cleanup failed; retrying");
                            }
                            tokio::time::sleep(backoff).await;
                            backoff = (backoff * 2).min(Duration::from_secs(5));
                        }
                    }
                }
            })).await;
        };
        tokio::join!(self.forwards.evict_owner(&owner.token), sessions);
    }
}

#[cfg(test)]
mod tests {
    use super::{ConnectionEntry, MuxRegistry};
    use crate::ownership::BrokerOwner;
    use crate::ownership::OwnershipLimits;
    use std::sync::Arc;
    use std::time::Duration;
    use tokio_util::sync::CancellationToken;

    #[test]
    fn one_hour_retention_expires_only_the_disconnected_owner_identity() {
        let registry = MuxRegistry::default();
        assert_eq!(registry.disconnect_ttl, Duration::from_secs(3600));
        let owner = BrokerOwner::new("broker");
        let start = tokio::time::Instant::now();
        registry.connections.lock().unwrap().insert(
            "broker".into(),
            ConnectionEntry::Disconnected {
                connection_id: "old".into(),
                deadline: start + registry.disconnect_ttl,
                timer_cancel: CancellationToken::new(),
                owner: owner.clone(),
            },
        );
        assert!(!registry.accept_expiry(&owner, start + Duration::from_secs(3599), false));
        assert!(!owner.expired.is_cancelled());
        assert!(registry.accept_expiry(&owner, start + Duration::from_secs(3600), false));
        assert!(owner.expired.is_cancelled());
        let replacement = BrokerOwner::new("broker");
        registry.connections.lock().unwrap().insert(
            "broker".into(),
            ConnectionEntry::Connected {
                connection_id: "replacement".into(),
                cancel: CancellationToken::new(),
                owner: replacement.clone(),
            },
        );
        assert!(!registry.accept_expiry(&owner, start + Duration::from_secs(7200), false));
        assert!(!replacement.expired.is_cancelled());
        assert!(!Arc::ptr_eq(&replacement, &owner));
    }

    #[test]
    fn broker_allowlist_rejects_unlisted_principals() {
        let registry = MuxRegistry::new(
            OwnershipLimits::default(),
            Some(vec!["broker-a".to_string()]),
            None,
            Default::default(),
            Duration::from_secs(3600),
        );
        assert!(registry.broker_allowed("broker-a"));
        assert!(!registry.broker_allowed("broker-b"));
    }

    #[test]
    fn empty_allowlist_keeps_plaintext_compatibility() {
        let registry = MuxRegistry::default();
        assert!(registry.broker_allowed("any"));
    }
}
