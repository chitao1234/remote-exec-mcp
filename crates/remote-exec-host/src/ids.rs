use remote_exec_proto::port_forward::ForwardId;

fn new_id(prefix: &str) -> String {
    format!("{prefix}_{}", uuid::Uuid::new_v4().simple())
}

pub fn new_instance_id() -> String {
    new_id("inst")
}

pub fn new_exec_session_id() -> String {
    new_id("sess")
}

pub fn new_public_session_id() -> String {
    let uuid = uuid::Uuid::new_v4();
    let bytes = uuid.as_bytes();
    // UUID bytes 6 and 8 contain fixed version/variant bits. Select eight
    // untouched bytes so the compact public ID keeps 64 random bits.
    let random = u64::from_be_bytes([
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[10], bytes[11],
    ]);
    format!("sess_{random:016x}")
}

pub fn new_forward_id() -> ForwardId {
    ForwardId::new(new_id("fwd"))
}

#[cfg(test)]
mod tests {
    #[test]
    fn generated_ids_keep_expected_prefixes() {
        assert!(super::new_instance_id().starts_with("inst_"));
        assert!(super::new_exec_session_id().starts_with("sess_"));
        assert!(super::new_public_session_id().starts_with("sess_"));
        assert!(super::new_forward_id().as_str().starts_with("fwd_"));
    }
}

#[cfg(test)]
mod format_tests {
    #[test]
    fn public_session_ids_are_21_byte_lowercase_hex_keys() {
        let id = super::new_public_session_id();
        assert_eq!(id.len(), 21);
        assert!(id.starts_with("sess_"));
        let random = &id[5..];
        assert!(
            random
                .chars()
                .all(|ch| ch.is_ascii_hexdigit() && !ch.is_ascii_uppercase())
        );
        u64::from_str_radix(random, 16).unwrap();
    }

    #[test]
    fn public_forward_ids_are_36_byte_lowercase_uuid4_keys() {
        let id = super::new_forward_id();
        assert_eq!(id.as_str().len(), 36);
        assert!(id.as_str().starts_with("fwd_"));
        let uuid = &id.as_str()[4..];
        assert!(
            uuid.chars()
                .all(|ch| ch.is_ascii_hexdigit() && !ch.is_ascii_uppercase())
        );
        assert_eq!(uuid::Uuid::parse_str(uuid).unwrap().get_version_num(), 4);
    }
}
