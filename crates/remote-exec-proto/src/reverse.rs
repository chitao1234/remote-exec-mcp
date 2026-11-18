use serde::{Deserialize, Serialize};

pub const MAX_REVERSE_REGISTRATION_BYTES: usize =
    crate::generated::contract::limits::MAX_REVERSE_REGISTRATION_BYTES as usize;

/// Bootstrap routing before the ordinary Hello/Welcome minor negotiation.
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ReverseRegistration {
    pub target: String,
    pub daemon_instance_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ReverseRegistrationAck {
    pub accepted: bool,
    pub message: String,
}

impl ReverseRegistration {
    pub fn new(target: String, daemon_instance_id: String) -> Self {
        Self {
            target,
            daemon_instance_id,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn registration_round_trips() {
        let registration =
            ReverseRegistration::new("builder-a".to_string(), "instance-a".to_string());
        let encoded = crate::id_tlv::value::encode(&registration, 0).unwrap();
        assert_eq!(
            crate::id_tlv::value::decode::<ReverseRegistration>(&encoded, 0).unwrap(),
            registration
        );
    }
}
