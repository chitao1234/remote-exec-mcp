//! Daemon-owned object ownership and per-broker quota accounting.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use tokio_util::sync::CancellationToken;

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
struct TranscriptOwner {
    principal: String,
    token: String,
}

#[derive(Debug, Default)]
struct Inner {
    transcript_owners: HashMap<String, TranscriptOwner>,
    forward_counts: HashMap<String, usize>,
    transcript_bytes: HashMap<String, u64>,
    session_transcript_bytes: HashMap<String, u64>,
}

#[derive(Clone, Debug)]
pub(crate) struct Ownership {
    inner: Arc<Mutex<Inner>>,
    limits: OwnershipLimits,
    owner: Option<Arc<BrokerOwner>>,
}

/// Identity of the retained resources, independent of any single connection.
#[derive(Debug)]
pub(crate) struct BrokerOwner {
    pub(crate) principal: String,
    pub(crate) token: String,
    pub(crate) expired: CancellationToken,
}

impl BrokerOwner {
    pub(crate) fn new(principal: &str) -> Arc<Self> {
        Arc::new(Self {
            principal: principal.to_string(),
            token: uuid::Uuid::new_v4().to_string(),
            expired: CancellationToken::new(),
        })
    }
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
            owner: None,
        }
    }

    pub(crate) fn bind(&self, owner: Arc<BrokerOwner>) -> Self {
        Self {
            inner: self.inner.clone(),
            limits: self.limits,
            owner: Some(owner),
        }
    }

    pub(crate) fn expire(&self, owner: &BrokerOwner) {
        let _ledger = self.lock();
        owner.expired.cancel();
    }

    pub(crate) fn owner_token(&self, broker_id: &str) -> Result<String, DomainError> {
        match &self.owner {
            Some(owner)
                if !owner.expired.is_cancelled()
                    && (broker_id == owner.principal || broker_id == owner.token) =>
            {
                Ok(owner.token.clone())
            }
            Some(_) => Err(DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                "broker resource owner has expired",
            )),
            None => Ok(broker_id.to_string()),
        }
    }

    pub(crate) fn release_owner_transcripts(&self, owner_token: &str) {
        let mut inner = self.lock();
        let ids = inner
            .transcript_owners
            .iter()
            .filter(|(_, owner)| owner.token == owner_token)
            .map(|(id, _)| id.clone())
            .collect::<Vec<_>>();
        for id in ids {
            if let Some(owner) = inner.transcript_owners.get_mut(&id) {
                owner.token.clear();
            }
            inner.session_transcript_bytes.remove(&id);
        }
        inner.transcript_bytes.remove(owner_token);
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Inner> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    /// Pass the retained identity and its validity handle to the physical source owner.
    pub(crate) fn exec_owner(
        &self,
        broker_id: &str,
    ) -> Result<remote_exec_host::exec::store::ExecOwner, DomainError> {
        let token = self.owner_token(broker_id)?;
        let expired = self
            .owner
            .as_ref()
            .map(|owner| owner.expired.clone())
            .unwrap_or_default();
        Ok(remote_exec_host::exec::store::ExecOwner::new(
            token,
            expired,
            self.limits.max_sessions_per_broker,
        ))
    }

    /// Reserve one per-broker forward registration slot.
    pub(crate) fn reserve_forward(&self, broker_id: &str) -> Result<(), DomainError> {
        let mut inner = self.lock();
        let broker_id = self.owner_token(broker_id)?;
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
        let broker_id = self
            .owner
            .as_ref()
            .map_or(broker_id, |owner| owner.token.as_str());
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
        let token = self.owner_token(broker_id)?;
        match inner.transcript_owners.get_mut(public_session_id) {
            Some(owner) if owner.principal == broker_id => {
                owner.token = token;
                Ok(())
            }
            Some(_) => Err(DomainError::new(
                RpcErrorCode::Unauthorized,
                "transcript belongs to another broker",
            )),
            None => {
                inner.transcript_owners.insert(
                    public_session_id.to_string(),
                    TranscriptOwner {
                        principal: broker_id.to_string(),
                        token,
                    },
                );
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
        let principal = broker_id;
        let broker_id = self.owner_token(principal)?;
        if inner
            .transcript_owners
            .get(public_session_id)
            .is_some_and(|owner| owner.principal != principal || owner.token != broker_id)
        {
            return Err(DomainError::new(
                RpcErrorCode::Unauthorized,
                "transcript belongs to another broker owner",
            ));
        }
        let current = inner.transcript_bytes.get(&broker_id).copied().unwrap_or(0);
        if current.saturating_add(delta) > self.limits.max_transcript_bytes_per_broker {
            return Err(quota_error(
                "transcript_bytes",
                "broker transcript byte quota is exhausted",
            ));
        }
        inner
            .transcript_bytes
            .insert(broker_id.to_string(), current.saturating_add(delta));
        let session_bytes = inner
            .session_transcript_bytes
            .entry(public_session_id.to_string())
            .or_insert(0);
        *session_bytes = session_bytes.saturating_add(delta);
        // Keep the session association for cleanup of long-lived sessions.
        inner
            .transcript_owners
            .entry(public_session_id.to_string())
            .or_insert_with(|| TranscriptOwner {
                principal: principal.to_string(),
                token: broker_id.clone(),
            });
        Ok(())
    }

    pub(crate) fn subtract_transcript_bytes(
        &self,
        broker_id: &str,
        public_session_id: &str,
        delta: u64,
    ) {
        let broker_id = self
            .owner
            .as_ref()
            .map_or(broker_id, |owner| owner.token.as_str());
        let mut inner = self.lock();
        if inner
            .transcript_owners
            .get(public_session_id)
            .is_none_or(|owner| owner.token != broker_id)
        {
            return;
        }
        if let Some(current) = inner.transcript_bytes.get_mut(broker_id) {
            *current = current.saturating_sub(delta);
        }
        if let Some(current) = inner.session_transcript_bytes.get_mut(public_session_id) {
            *current = current.saturating_sub(delta);
        }
    }

    /// Release quota reclaimed by local transcript rotation for whichever
    /// broker owns the session. Rotation may affect a session other than the
    /// one being appended to, so the owner is looked up by session id.
    pub(crate) fn subtract_transcript_bytes_for_session(
        &self,
        public_session_id: &str,
        delta: u64,
    ) {
        let mut inner = self.lock();
        let Some(broker_id) = inner
            .transcript_owners
            .get(public_session_id)
            .map(|owner| owner.token.clone())
        else {
            return;
        };
        if let Some(current) = inner.transcript_bytes.get_mut(&broker_id) {
            *current = current.saturating_sub(delta);
            if *current == 0 {
                inner.transcript_bytes.remove(&broker_id);
            }
        }
        if let Some(current) = inner.session_transcript_bytes.get_mut(public_session_id) {
            *current = current.saturating_sub(delta);
        }
    }

    pub(crate) fn transcript_bytes_for_session(&self, public_session_id: &str) -> u64 {
        self.lock()
            .session_transcript_bytes
            .get(public_session_id)
            .copied()
            .unwrap_or(0)
    }

    pub(crate) fn transcript_tokens(&self) -> HashMap<String, String> {
        self.lock()
            .transcript_owners
            .iter()
            .map(|(id, owner)| (id.clone(), owner.token.clone()))
            .collect()
    }

    pub(crate) fn reconcile_transcript_history(
        &self,
        tokens: &HashMap<String, String>,
        rotations: &[remote_exec_host::exec::transcript_store::TranscriptRotation],
    ) {
        let mut inner = self.lock();
        for rotation in rotations {
            let Some(owner) = inner.transcript_owners.get(&rotation.session_id) else {
                continue;
            };
            if tokens.get(&rotation.session_id) != Some(&owner.token) {
                continue; // A later owner must not inherit an old maintenance result.
            }
            let token = owner.token.clone();
            let freed = if rotation.removed {
                inner.transcript_owners.remove(&rotation.session_id);
                inner
                    .session_transcript_bytes
                    .remove(&rotation.session_id)
                    .unwrap_or(0)
            } else {
                let bytes = inner
                    .session_transcript_bytes
                    .entry(rotation.session_id.clone())
                    .or_default();
                let freed = rotation.freed_bytes.min(*bytes);
                *bytes -= freed;
                freed
            };
            if let Some(bytes) = inner.transcript_bytes.get_mut(&token) {
                *bytes = bytes.saturating_sub(freed);
            }
        }
    }

    pub(crate) fn max_transcript_bytes_per_broker(&self) -> u64 {
        self.limits.max_transcript_bytes_per_broker
    }

    pub(crate) fn release_transcript(&self, public_session_id: &str) {
        let mut inner = self.lock();
        let Some(owner) = inner.transcript_owners.remove(public_session_id) else {
            return;
        };
        let broker_id = owner.token;
        let bytes = inner
            .session_transcript_bytes
            .remove(public_session_id)
            .unwrap_or(0);
        if let Some(current) = inner.transcript_bytes.get_mut(&broker_id) {
            *current = current.saturating_sub(bytes);
            if *current == 0 {
                inner.transcript_bytes.remove(&broker_id);
            }
        }
    }
}

fn quota_error(resource: &str, message: &str) -> DomainError {
    let code = match resource {
        "forward_streams" => RpcErrorCode::ForwardLimitExceeded,
        "transcript_bytes" => RpcErrorCode::TransferLimitExceeded,
        _ => RpcErrorCode::ExecSessionLimitExceeded,
    };
    DomainError::new(code, message)
        .with_details(serde_json::json!({ "limit": "broker", "resource": resource }))
}

#[cfg(test)]
mod tests {
    use super::{BrokerOwner, Ownership, OwnershipLimits};

    fn limits(max_sessions: usize) -> OwnershipLimits {
        OwnershipLimits {
            max_sessions_per_broker: max_sessions,
            max_forward_streams_per_broker: 1,
            max_transcript_bytes_per_broker: 8,
        }
    }

    #[test]
    fn expired_runtime_quota_keeps_archive_principal_isolation() {
        let ledger = Ownership::new(limits(1));
        let old_owner = BrokerOwner::new("broker-a");
        let old = ledger.bind(old_owner.clone());
        old.claim_transcript("broker-a", "archive").unwrap();
        old.add_transcript_bytes("broker-a", "archive", 8).unwrap();
        ledger.expire(&old_owner);
        ledger.release_owner_transcripts(&old_owner.token);
        let other = ledger.bind(BrokerOwner::new("broker-b"));
        assert!(other.claim_transcript("broker-b", "archive").is_err());
        let restored = ledger.bind(BrokerOwner::new("broker-a"));
        restored.claim_transcript("broker-a", "archive").unwrap();
        restored
            .add_transcript_bytes("broker-a", "archive", 8)
            .unwrap();
        old.subtract_transcript_bytes("broker-a", "archive", 8);
        assert_eq!(restored.transcript_bytes_for_session("archive"), 8);
        assert!(old.add_transcript_bytes("broker-a", "archive", 1).is_err());
    }

    #[test]
    fn transcript_bytes_are_released_with_the_transcript() {
        let ownership = Ownership::new(limits(4));
        ownership.claim_transcript("broker-a", "sess_a").unwrap();
        ownership
            .add_transcript_bytes("broker-a", "sess_a", 8)
            .unwrap();
        let error = ownership
            .add_transcript_bytes("broker-a", "sess_a", 1)
            .unwrap_err();
        assert_eq!(error.details.to_json()["limit"], "broker");
        ownership.release_transcript("sess_a");
        ownership
            .add_transcript_bytes("broker-a", "sess_a", 8)
            .unwrap();
    }

    #[test]
    fn old_history_maintenance_cannot_release_a_reconnected_owners_claim() {
        use remote_exec_host::exec::transcript_store::TranscriptRotation;
        let ownership = Ownership::new(limits(4));
        let old_owner = super::BrokerOwner::new("broker-a");
        let old = ownership.bind(old_owner.clone());
        old.claim_transcript("broker-a", "archive").unwrap();
        old.add_transcript_bytes("broker-a", "archive", 8).unwrap();
        let tokens = ownership.transcript_tokens();
        ownership.expire(&old_owner);
        ownership.release_owner_transcripts(&old_owner.token);
        let new = ownership.bind(super::BrokerOwner::new("broker-a"));
        new.claim_transcript("broker-a", "archive").unwrap();
        new.add_transcript_bytes("broker-a", "archive", 8).unwrap();
        ownership.reconcile_transcript_history(
            &tokens,
            &[TranscriptRotation {
                session_id: "archive".into(),
                freed_bytes: 8,
                removed: true,
            }],
        );
        assert_eq!(new.transcript_bytes_for_session("archive"), 8);
        assert!(new.claim_transcript("broker-a", "archive").is_ok());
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
