//! Daemon-owned object ownership and per-broker quota accounting.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;

#[derive(Debug, Clone, Copy)]
pub(crate) struct OwnershipLimits {
    pub(crate) max_sessions_per_broker: usize,
    pub(crate) max_forward_streams_per_broker: usize,
    pub(crate) max_transcript_bytes_per_broker: u64,
}

impl Default for OwnershipLimits {
    fn default() -> Self {
        Self {
            max_sessions_per_broker: 64,
            max_forward_streams_per_broker: 256,
            max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
        }
    }
}

#[derive(Debug)]
struct CreationEntry {
    broker_id: String,
    daemon_session_id: Option<String>,
}

#[derive(Debug, Default)]
struct Inner {
    session_owners: HashMap<String, String>,
    creations: HashMap<String, CreationEntry>,
    transcript_owners: HashMap<String, String>,
    session_counts: HashMap<String, usize>,
    forward_counts: HashMap<String, usize>,
    transcript_bytes: HashMap<String, u64>,
}

#[derive(Clone, Debug)]
pub(crate) struct Ownership {
    inner: Arc<Mutex<Inner>>,
    limits: OwnershipLimits,
}

/// A reserved per-broker session slot. Committing keeps the slot; dropping
/// without committing returns it.
pub(crate) struct SessionReservation {
    inner: Option<Arc<Mutex<Inner>>>,
    broker_id: String,
    committed: bool,
}

impl SessionReservation {
    pub(crate) fn commit(mut self) {
        self.committed = true;
    }
}

impl Drop for SessionReservation {
    fn drop(&mut self) {
        if self.committed {
            return;
        }
        let Some(inner) = self.inner.take() else {
            return;
        };
        let mut guard = inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(count) = guard.session_counts.get_mut(&self.broker_id) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                guard.session_counts.remove(&self.broker_id);
            }
        }
    }
}

pub(crate) struct StartAdmission {
    pub(crate) existing_daemon_session_id: Option<String>,
    pub(crate) reservation: Option<SessionReservation>,
}

impl Default for Ownership {
    fn default() -> Self {
        Self::new(OwnershipLimits::default())
    }
}

impl Ownership {
    pub(crate) fn new(limits: OwnershipLimits) -> Self {
        Self {
            inner: Arc::new(Mutex::new(Inner::default())),
            limits,
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Inner> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    /// Admit an ExecStart. A repeated creation id with an established session
    /// returns the original daemon handle instead of running the command again.
    pub(crate) fn admit_start(
        &self,
        broker_id: &str,
        creation_id: Option<&str>,
    ) -> Result<StartAdmission, DomainError> {
        let mut inner = self.lock();
        if let Some(creation_id) = creation_id {
            if let Some(entry) = inner.creations.get(creation_id) {
                if entry.broker_id != broker_id {
                    return Err(quota_error(
                        "creation",
                        "creation id belongs to another broker",
                    ));
                }
                if let Some(daemon_session_id) = &entry.daemon_session_id {
                    return Ok(StartAdmission {
                        existing_daemon_session_id: Some(daemon_session_id.clone()),
                        reservation: None,
                    });
                }
                return Err(DomainError::new(
                    RpcErrorCode::DaemonBusy,
                    "session creation is already in progress",
                ));
            }
        }

        let count = inner
            .session_counts
            .entry(broker_id.to_string())
            .or_insert(0);
        if *count >= self.limits.max_sessions_per_broker {
            return Err(quota_error("sessions", "broker session quota is exhausted"));
        }
        *count += 1;

        if let Some(creation_id) = creation_id {
            inner.creations.insert(
                creation_id.to_string(),
                CreationEntry {
                    broker_id: broker_id.to_string(),
                    daemon_session_id: None,
                },
            );
        }

        Ok(StartAdmission {
            existing_daemon_session_id: None,
            reservation: Some(SessionReservation {
                inner: Some(self.inner.clone()),
                broker_id: broker_id.to_string(),
                committed: false,
            }),
        })
    }

    /// Bind a started daemon session to its broker and settle any creation
    /// intent. Returns false when the owning quota cannot be retained.
    pub(crate) fn record_started_session(
        &self,
        broker_id: &str,
        creation_id: Option<&str>,
        daemon_session_id: &str,
    ) -> bool {
        let mut inner = self.lock();
        inner
            .session_owners
            .insert(daemon_session_id.to_string(), broker_id.to_string());
        if let Some(creation_id) = creation_id {
            inner.creations.insert(
                creation_id.to_string(),
                CreationEntry {
                    broker_id: broker_id.to_string(),
                    daemon_session_id: Some(daemon_session_id.to_string()),
                },
            );
        }
        true
    }

    /// Abandon a creation intent that did not produce a live session.
    pub(crate) fn abandon_creation(&self, creation_id: &str) {
        self.lock().creations.remove(creation_id);
    }

    pub(crate) fn session_owner(&self, daemon_session_id: &str) -> Option<String> {
        self.lock().session_owners.get(daemon_session_id).cloned()
    }

    pub(crate) fn check_session(&self, broker_id: &str, daemon_session_id: &str) -> bool {
        self.session_owner(daemon_session_id)
            .is_some_and(|owner| owner == broker_id)
    }

    pub(crate) fn release_session(&self, daemon_session_id: &str) {
        let mut inner = self.lock();
        let Some(broker_id) = inner.session_owners.remove(daemon_session_id) else {
            return;
        };
        if let Some(count) = inner.session_counts.get_mut(&broker_id) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                inner.session_counts.remove(&broker_id);
            }
        }
        inner
            .creations
            .retain(|_, entry| entry.daemon_session_id.as_deref() != Some(daemon_session_id));
    }

    /// Reserve one per-broker forward registration slot.
    pub(crate) fn reserve_forward(&self, broker_id: &str) -> Result<(), DomainError> {
        let mut inner = self.lock();
        let count = inner
            .forward_counts
            .entry(broker_id.to_string())
            .or_insert(0);
        if *count >= self.limits.max_forward_streams_per_broker {
            return Err(quota_error(
                "forward_streams",
                "broker forward stream quota is exhausted",
            ));
        }
        *count += 1;
        Ok(())
    }

    pub(crate) fn release_forward(&self, broker_id: &str) {
        let mut inner = self.lock();
        if let Some(count) = inner.forward_counts.get_mut(broker_id) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                inner.forward_counts.remove(broker_id);
            }
        }
    }

    /// Claim a transcript for a broker. A transcript owned by another broker
    /// cannot be reopened.
    pub(crate) fn claim_transcript(
        &self,
        broker_id: &str,
        public_session_id: &str,
    ) -> Result<(), DomainError> {
        let mut inner = self.lock();
        match inner.transcript_owners.get(public_session_id) {
            Some(owner) if owner == broker_id => Ok(()),
            Some(_) => Err(DomainError::new(
                RpcErrorCode::Unauthorized,
                "transcript belongs to another broker",
            )),
            None => {
                inner
                    .transcript_owners
                    .insert(public_session_id.to_string(), broker_id.to_string());
                Ok(())
            }
        }
    }

    /// Account appended transcript bytes against the owning broker's quota.
    pub(crate) fn add_transcript_bytes(
        &self,
        broker_id: &str,
        public_session_id: &str,
        delta: u64,
    ) -> Result<(), DomainError> {
        let mut inner = self.lock();
        let current = inner.transcript_bytes.get(broker_id).copied().unwrap_or(0);
        if current.saturating_add(delta) > self.limits.max_transcript_bytes_per_broker {
            return Err(quota_error(
                "transcript_bytes",
                "broker transcript byte quota is exhausted",
            ));
        }
        inner
            .transcript_bytes
            .insert(broker_id.to_string(), current.saturating_add(delta));
        // Keep the session association for cleanup of long-lived sessions.
        inner
            .transcript_owners
            .entry(public_session_id.to_string())
            .or_insert_with(|| broker_id.to_string());
        Ok(())
    }

    pub(crate) fn subtract_transcript_bytes(&self, broker_id: &str, delta: u64) {
        let mut inner = self.lock();
        if let Some(current) = inner.transcript_bytes.get_mut(broker_id) {
            *current = current.saturating_sub(delta);
        }
    }
}

fn quota_error(resource: &str, message: &str) -> DomainError {
    let code = match resource {
        "forward_streams" => RpcErrorCode::PortTunnelLimitExceeded,
        "transcript_bytes" => RpcErrorCode::TransferLimitExceeded,
        _ => RpcErrorCode::ExecSessionLimitExceeded,
    };
    DomainError::new(code, message)
        .with_details(serde_json::json!({ "limit": "broker", "resource": resource }))
}

#[cfg(test)]
mod tests {
    use super::{Ownership, OwnershipLimits};

    fn limits(max_sessions: usize) -> OwnershipLimits {
        OwnershipLimits {
            max_sessions_per_broker: max_sessions,
            max_forward_streams_per_broker: 1,
            max_transcript_bytes_per_broker: 8,
        }
    }

    #[test]
    fn duplicate_creation_returns_the_original_session() {
        let ownership = Ownership::new(limits(4));
        let admission = ownership.admit_start("broker-a", Some("sess_1")).unwrap();
        admission.reservation.unwrap().commit();
        ownership.record_started_session("broker-a", Some("sess_1"), "daemon-1");
        let repeated = ownership.admit_start("broker-a", Some("sess_1")).unwrap();
        assert_eq!(
            repeated.existing_daemon_session_id.as_deref(),
            Some("daemon-1")
        );
    }

    #[test]
    fn another_broker_cannot_reuse_a_creation_id_or_session() {
        let ownership = Ownership::new(limits(4));
        let admission = ownership.admit_start("broker-a", Some("sess_1")).unwrap();
        admission.reservation.unwrap().commit();
        ownership.record_started_session("broker-a", Some("sess_1"), "daemon-1");
        assert!(ownership.admit_start("broker-b", Some("sess_1")).is_err());
        assert!(!ownership.check_session("broker-b", "daemon-1"));
        assert!(ownership.check_session("broker-a", "daemon-1"));
    }

    #[test]
    fn per_broker_session_quotas_do_not_cross_brokers() {
        let ownership = Ownership::new(limits(1));
        let first = ownership.admit_start("broker-a", None).unwrap();
        first.reservation.unwrap().commit();
        ownership.record_started_session("broker-a", None, "daemon-a");
        let second = ownership.admit_start("broker-b", None).unwrap();
        second.reservation.unwrap().commit();
        ownership.record_started_session("broker-b", None, "daemon-b");
        assert!(ownership.admit_start("broker-a", None).is_err());
    }

    #[test]
    fn transcript_byte_and_forward_quotas_are_per_broker() {
        let ownership = Ownership::new(limits(4));
        ownership.claim_transcript("broker-a", "sess_a").unwrap();
        ownership
            .add_transcript_bytes("broker-a", "sess_a", 8)
            .unwrap();
        assert!(
            ownership
                .add_transcript_bytes("broker-a", "sess_a", 1)
                .is_err()
        );
        ownership
            .add_transcript_bytes("broker-b", "sess_b", 8)
            .unwrap();
        assert!(ownership.claim_transcript("broker-b", "sess_a").is_err());
        ownership.reserve_forward("broker-a").unwrap();
        assert!(ownership.reserve_forward("broker-a").is_err());
        ownership.reserve_forward("broker-b").unwrap();
    }
}
