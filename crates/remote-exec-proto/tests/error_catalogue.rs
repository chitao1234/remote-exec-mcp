use remote_exec_proto::generated::contract::{ErrorKind, error_spec};

#[test]
fn contract_lookups_resolve() {
    assert_eq!(
        error_spec("internal_error").map(|spec| spec.kind),
        Some(ErrorKind::Internal)
    );
    assert!(error_spec("no_such_code").is_none());
}
