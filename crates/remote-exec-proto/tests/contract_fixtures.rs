use std::{collections::BTreeMap, sync::OnceLock};

use remote_exec_proto::generated::contract::{
    ERROR_SPECS, INSTANCE_ID_BYTES, OBJECT_ID_BYTES, TARGET_ID_BYTES,
};
use remote_exec_proto::port_tunnel::{
    FrameType, HEADER_LEN, MAX_DATA_LEN, MAX_META_LEN, PREFACE, TUNNEL_PROTOCOL_VERSION,
    TUNNEL_PROTOCOL_VERSION_HEADER, UPGRADE_TOKEN,
};
use serde::Deserialize;

#[derive(Debug, Deserialize)]
struct PortTunnelContract {
    preface_ascii: String,
    header_length: usize,
    max_meta_length: usize,
    max_data_length: usize,
    protocol_version_header: String,
    protocol_version_value: String,
    upgrade_token: String,
    frame_types: BTreeMap<String, u8>,
}

fn port_tunnel_contract() -> &'static PortTunnelContract {
    static CONTRACT: OnceLock<PortTunnelContract> = OnceLock::new();
    CONTRACT.get_or_init(|| {
        serde_json::from_str(include_str!(
            "../../../tests/contracts/port_tunnel/contract.json"
        ))
        .expect("valid port tunnel contract fixture")
    })
}

#[test]
fn port_tunnel_constants_match_shared_contract_fixture() {
    let contract = port_tunnel_contract();

    assert_eq!(PREFACE, contract.preface_ascii.as_bytes());
    assert_eq!(HEADER_LEN, contract.header_length);
    assert_eq!(MAX_META_LEN, contract.max_meta_length);
    assert_eq!(MAX_DATA_LEN, contract.max_data_length);
    assert_eq!(
        TUNNEL_PROTOCOL_VERSION_HEADER,
        contract.protocol_version_header
    );
    assert_eq!(TUNNEL_PROTOCOL_VERSION, contract.protocol_version_value);
    assert_eq!(UPGRADE_TOKEN, contract.upgrade_token);
}

#[test]
fn port_tunnel_frame_type_mapping_matches_shared_contract_fixture() {
    let expected = BTreeMap::from([
        ("Close".to_string(), FrameType::Close as u8),
        ("Error".to_string(), FrameType::Error as u8),
        ("ForwardDrop".to_string(), FrameType::ForwardDrop as u8),
        (
            "ForwardRecovered".to_string(),
            FrameType::ForwardRecovered as u8,
        ),
        (
            "ForwardRecovering".to_string(),
            FrameType::ForwardRecovering as u8,
        ),
        ("SessionOpen".to_string(), FrameType::SessionOpen as u8),
        ("SessionReady".to_string(), FrameType::SessionReady as u8),
        ("SessionResume".to_string(), FrameType::SessionResume as u8),
        (
            "SessionResumed".to_string(),
            FrameType::SessionResumed as u8,
        ),
        ("TcpAccept".to_string(), FrameType::TcpAccept as u8),
        ("TcpConnect".to_string(), FrameType::TcpConnect as u8),
        ("TcpConnectOk".to_string(), FrameType::TcpConnectOk as u8),
        ("TcpData".to_string(), FrameType::TcpData as u8),
        ("TcpEof".to_string(), FrameType::TcpEof as u8),
        ("TcpListen".to_string(), FrameType::TcpListen as u8),
        ("TcpListenOk".to_string(), FrameType::TcpListenOk as u8),
        ("TunnelClose".to_string(), FrameType::TunnelClose as u8),
        ("TunnelClosed".to_string(), FrameType::TunnelClosed as u8),
        (
            "TunnelHeartbeat".to_string(),
            FrameType::TunnelHeartbeat as u8,
        ),
        (
            "TunnelHeartbeatAck".to_string(),
            FrameType::TunnelHeartbeatAck as u8,
        ),
        ("TunnelOpen".to_string(), FrameType::TunnelOpen as u8),
        ("TunnelReady".to_string(), FrameType::TunnelReady as u8),
        ("UdpBind".to_string(), FrameType::UdpBind as u8),
        ("UdpBindOk".to_string(), FrameType::UdpBindOk as u8),
        ("UdpDatagram".to_string(), FrameType::UdpDatagram as u8),
    ]);

    assert_eq!(port_tunnel_contract().frame_types, expected);
}

#[test]
fn ids_fixture_matches_generated_id_sizes() {
    let fixture: serde_json::Value =
        serde_json::from_str(include_str!("fixtures/contract/ids.json")).unwrap();
    assert_eq!(fixture["target_id_bytes"], TARGET_ID_BYTES);
    assert_eq!(fixture["instance_id_bytes"], INSTANCE_ID_BYTES);
    assert_eq!(fixture["object_id_bytes"], OBJECT_ID_BYTES);
    for key in ["target_id", "instance_id", "object_id"] {
        let value = fixture[key].as_str().unwrap();
        assert_eq!(value.len(), 32);
        assert!(value.chars().all(|ch| ch.is_ascii_hexdigit()));
        let expected = (0..TARGET_ID_BYTES).fold(String::new(), |mut text, byte| {
            use std::fmt::Write;
            write!(&mut text, "{byte:02x}").unwrap();
            text
        });
        assert_eq!(value, expected);
    }
}

#[test]
fn error_catalogue_fixture_matches_generated_catalogue() {
    let fixture: serde_json::Value =
        serde_json::from_str(include_str!("fixtures/contract/errors.json")).unwrap();
    let errors = fixture["errors"].as_array().unwrap();
    assert_eq!(errors.len(), ERROR_SPECS.len());
    for (expected, actual) in errors.iter().zip(ERROR_SPECS) {
        assert_eq!(expected["variant"], actual.variant);
        assert_eq!(expected["wire"], actual.wire);
        assert_eq!(expected["kind"], actual.kind.as_str());
        assert_eq!(expected["retryable"], actual.retryable);
    }
}
