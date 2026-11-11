use remote_exec_proto::generated::contract::{
    ERROR_SPECS, ErrorKind, FRAME_SPECS, error_spec, frame_spec,
};
use remote_exec_proto::port_tunnel::FrameType;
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
        assert!(spec.kind.status() > 0);
    }
}

#[test]
fn frame_catalogue_matches_the_contract() {
    assert_eq!(FrameType::ALL.len(), FRAME_SPECS.len());
    for frame in FrameType::ALL {
        let spec = FRAME_SPECS
            .iter()
            .find(|spec| spec.id == frame.id())
            .unwrap_or_else(|| panic!("missing contract spec for frame {}", frame.id()));
        assert_eq!(spec.name, format!("{frame:?}"));
        assert_eq!(FrameType::from_id(spec.id), Some(*frame));
    }
}

#[test]
fn contract_lookups_resolve() {
    assert_eq!(
        error_spec("internal_error").map(|spec| spec.kind),
        Some(ErrorKind::Internal)
    );
    assert!(error_spec("no_such_code").is_none());
    assert_eq!(frame_spec(15).map(|spec| spec.name), Some("TcpData"));
    assert!(frame_spec(0).is_none());
}
