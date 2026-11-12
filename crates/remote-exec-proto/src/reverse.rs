use serde::{Deserialize, Serialize};

pub const REVERSE_PROTOCOL_MAGIC: &[u8; 8] = b"REXREV1\n";
pub const REVERSE_PROTOCOL_VERSION: u16 = 1;
pub const MAX_REVERSE_REGISTRATION_BYTES: usize = 16 * 1024;

#[derive(Debug, Clone, Copy, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ReverseConnectionProtocol {
    #[default]
    Mux,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(deny_unknown_fields)]
pub struct ReverseRegistration {
    pub protocol_version: u16,
    pub target: String,
    pub daemon_instance_id: String,
    #[serde(default)]
    pub protocol: ReverseConnectionProtocol,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(deny_unknown_fields)]
pub struct ReverseRegistrationAck {
    pub accepted: bool,
    pub message: String,
}

impl ReverseRegistration {
    pub fn new(target: String, daemon_instance_id: String) -> Self {
        Self {
            protocol_version: REVERSE_PROTOCOL_VERSION,
            target,
            daemon_instance_id,
            protocol: ReverseConnectionProtocol::Mux,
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
        let encoded = serde_json::to_vec(&registration).unwrap();
        assert_eq!(
            serde_json::from_slice::<ReverseRegistration>(&encoded).unwrap(),
            registration
        );
    }
}
