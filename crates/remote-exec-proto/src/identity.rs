//! Canonical text representation for stable broker and daemon identities.

/// Authentication supplied by the selected transport. Plaintext identities are
/// claims; TLS identities must also match the certificate-authenticated peer.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PeerAuthentication {
    Plaintext,
    MutualTls { peer_id: String },
}

impl PeerAuthentication {
    pub fn verify_peer_id(&self, claimed_id: &str) -> anyhow::Result<()> {
        validate_canonical_uuid(claimed_id, "peer identity")?;
        if let Self::MutualTls { peer_id } = self {
            anyhow::ensure!(
                peer_id == claimed_id,
                "protocol peer identity does not match the TLS certificate principal"
            );
        }
        Ok(())
    }
}

/// Stable identities use the lowercase, hyphenated UUID spelling.
///
/// This deliberately validates the textual representation without imposing a
/// UUID version: broker-local daemon identities may use UUID v5.
pub fn is_canonical_uuid(value: &str) -> bool {
    uuid::Uuid::parse_str(value).is_ok_and(|parsed| parsed.hyphenated().to_string() == value)
}

/// Require a canonical stable identity and include its configuration field in
/// the diagnostic.
pub fn validate_canonical_uuid(value: &str, field: &str) -> anyhow::Result<()> {
    anyhow::ensure!(
        is_canonical_uuid(value),
        "{field} must be a lowercase, hyphenated UUID"
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{PeerAuthentication, is_canonical_uuid};

    #[test]
    fn plaintext_identity_is_a_canonical_claim() {
        let authentication = PeerAuthentication::Plaintext;
        authentication
            .verify_peer_id("00000000-0000-4000-8000-000000000001")
            .unwrap();
        assert!(authentication.verify_peer_id("broker-a").is_err());
    }

    #[test]
    fn tls_identity_must_match_the_authenticated_principal() {
        let authentication = PeerAuthentication::MutualTls {
            peer_id: "00000000-0000-4000-8000-000000000001".into(),
        };
        authentication
            .verify_peer_id("00000000-0000-4000-8000-000000000001")
            .unwrap();
        assert!(
            authentication
                .verify_peer_id("00000000-0000-4000-8000-000000000002")
                .is_err()
        );
    }

    #[test]
    fn stable_identity_requires_lowercase_hyphenated_uuid_without_restricting_version() {
        assert!(is_canonical_uuid("00000000-0000-4000-8000-000000000001"));
        assert!(is_canonical_uuid("00000000-0000-5000-8000-000000000001"));
        assert!(!is_canonical_uuid("00000000-0000-4000-8000-00000000000A"));
        assert!(!is_canonical_uuid("00000000000040008000000000000001"));
        assert!(!is_canonical_uuid("not-a-uuid"));
    }
}
