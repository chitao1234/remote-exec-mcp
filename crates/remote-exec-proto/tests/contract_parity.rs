use remote_exec_proto::generated::contract::{ERROR_SPECS, ErrorKind, error_spec};
use remote_exec_proto::rpc::RpcErrorCode;

#[test]
fn error_catalogue_matches_the_contract() {
    assert_eq!(RpcErrorCode::ALL.len(), ERROR_SPECS.len());
    for code in RpcErrorCode::ALL {
        let spec = ERROR_SPECS
            .iter()
            .find(|spec| spec.wire == code.wire_value())
            .unwrap_or_else(|| panic!("missing contract spec for {}", code.wire_value()));
        assert_eq!(spec.variant, format!("{code:?}"));
        assert_eq!(RpcErrorCode::from_wire_value(spec.wire), Some(*code));
    }
}

#[test]
fn contract_lookups_resolve() {
    assert_eq!(
        error_spec("internal_error").map(|spec| spec.kind),
        Some(ErrorKind::Internal)
    );
    assert!(error_spec("no_such_code").is_none());
}
