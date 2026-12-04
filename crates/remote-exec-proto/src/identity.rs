//! Canonical text representation for stable broker and daemon identities.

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
    use super::is_canonical_uuid;

    #[test]
    fn stable_identity_requires_lowercase_hyphenated_uuid_without_restricting_version() {
        assert!(is_canonical_uuid("00000000-0000-4000-8000-000000000001"));
        assert!(is_canonical_uuid("00000000-0000-5000-8000-000000000001"));
        assert!(!is_canonical_uuid("00000000-0000-4000-8000-00000000000A"));
        assert!(!is_canonical_uuid("00000000000040008000000000000001"));
        assert!(!is_canonical_uuid("not-a-uuid"));
    }
}
