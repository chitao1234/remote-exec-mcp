//! Resource-owner fencing and per-broker forward admission.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use tokio_util::sync::CancellationToken;

#[derive(Debug, Clone, Copy)]
pub(crate) struct OwnershipLimits {
    pub(crate) max_sessions_per_broker: usize,
    pub(crate) max_forward_streams_per_broker: usize,
}

impl Default for OwnershipLimits {
    fn default() -> Self {
        Self {
            max_sessions_per_broker: 64,
            max_forward_streams_per_broker: 256,
        }
    }
}

#[derive(Clone, Debug)]
pub(crate) struct Ownership {
    forward_counts: Arc<Mutex<HashMap<String, usize>>>,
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
            forward_counts: Default::default(),
            limits,
            owner: None,
        }
    }

    pub(crate) fn bind(&self, owner: Arc<BrokerOwner>) -> Self {
        Self {
            forward_counts: self.forward_counts.clone(),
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

    #[cfg(any(feature = "transcript-sink", test))]
    pub(crate) async fn owner_expired(&self) {
        match &self.owner {
            Some(owner) => owner.expired.cancelled().await,
            None => std::future::pending().await,
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, HashMap<String, usize>> {
        self.forward_counts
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
        let count = inner.entry(broker_id.to_string()).or_insert(0);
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
        if let Some(count) = inner.get_mut(broker_id) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                inner.remove(broker_id);
            }
        }
    }
}

fn quota_error(resource: &str, message: &str) -> DomainError {
    DomainError::new(RpcErrorCode::ForwardLimitExceeded, message)
        .with_quota("broker", resource, None)
}

#[cfg(test)]
mod tests {
    use super::{BrokerOwner, Ownership, OwnershipLimits};

    fn ownership() -> Ownership {
        Ownership::new(OwnershipLimits {
            max_sessions_per_broker: 1,
            max_forward_streams_per_broker: 1,
        })
    }

    #[test]
    fn forward_quotas_are_per_broker() {
        let ownership = ownership();
        ownership.reserve_forward("broker-a").unwrap();
        let error = ownership.reserve_forward("broker-a").unwrap_err();
        assert_eq!(error.code.as_str(), "forward_limit_exceeded");
        assert_eq!(error.public_details()["limit"], "broker");
        ownership.reserve_forward("broker-b").unwrap();
        ownership.release_forward("broker-a");
        ownership.reserve_forward("broker-a").unwrap();
    }

    #[tokio::test]
    async fn expired_owner_cannot_act_as_a_later_owner_with_the_same_principal() {
        let ledger = ownership();
        let old_owner = BrokerOwner::new("broker-a");
        let old = ledger.bind(old_owner.clone());
        old.reserve_forward("broker-a").unwrap();
        ledger.expire(&old_owner);
        old.owner_expired().await;
        assert!(old.owner_token("broker-a").is_err());
        assert!(old.reserve_forward("broker-a").is_err());
        let restored = ledger.bind(BrokerOwner::new("broker-a"));
        assert!(restored.owner_token("broker-a").is_ok());
        restored.reserve_forward("broker-a").unwrap();
        old.release_forward("broker-a");
        assert!(restored.reserve_forward("broker-a").is_err());
    }
}
