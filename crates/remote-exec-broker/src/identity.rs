//! Broker identity derived from the configured stable broker id.

#[derive(Debug, Clone)]
pub struct BrokerIdentity {
    pub broker_id: String,
    pub local_daemon_id: String,
}

impl BrokerIdentity {
    pub fn derive(broker_id: &str) -> Self {
        Self {
            broker_id: broker_id.to_string(),
            local_daemon_id: uuid::Uuid::new_v5(&uuid::Uuid::NAMESPACE_OID, broker_id.as_bytes())
                .to_string(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::BrokerIdentity;

    #[test]
    fn embedded_local_identity_is_stable_and_distinct_from_the_broker() {
        let broker_id = "00000000-0000-4000-8000-000000000001";
        let first = BrokerIdentity::derive(broker_id);
        let second = BrokerIdentity::derive(broker_id);
        assert_eq!(first.broker_id, broker_id);
        assert_eq!(first.local_daemon_id, second.local_daemon_id);
        assert_ne!(first.local_daemon_id, broker_id);
    }
}
