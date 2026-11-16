mod assets;
mod exec;
mod file;
mod forward_ports;
mod transfer;

pub use assets::{ApplyPatchInput, ViewImageInput, ViewImageResult};
pub use exec::{
    CommandToolResult, ExecCommandInput, ListTargetDaemonInfo, ListTargetEntry, ListTargetsInput,
    ListTargetsResult, TargetHealthStatus, WriteStdinInput,
};
pub use file::{EditInput, ReadInput, WriteInput};
pub use forward_ports::{
    ForwardPortEntry, ForwardPortPhase, ForwardPortProtocol, ForwardPortSpec, ForwardPortsAction,
    ForwardPortsInput, ForwardPortsResult,
};
pub use transfer::{
    TransferDestinationMode, TransferEndpoint, TransferFilesInput, TransferFilesResult,
};

#[cfg(test)]
mod tests {
    use super::*;
    use crate::port_forward::ForwardId;

    #[test]
    fn forward_ports_input_reports_matching_action() {
        assert_eq!(
            ForwardPortsInput::Open {
                listen_side: "local".to_string(),
                connect_side: "builder-a".to_string(),
                forwards: Vec::new(),
            }
            .action(),
            ForwardPortsAction::Open
        );
        assert_eq!(
            ForwardPortsInput::List {
                listen_side: None,
                connect_side: None,
                forward_ids: Vec::new(),
            }
            .action(),
            ForwardPortsAction::List
        );
        assert_eq!(
            ForwardPortsInput::Close {
                forward_ids: vec![ForwardId::new("fwd_123")],
            }
            .action(),
            ForwardPortsAction::Close
        );
    }

    #[test]
    fn forward_snapshot_exposes_one_phase_and_a_structured_error() {
        let error = crate::error::Error::new(
            crate::rpc::RpcErrorCode::DaemonUnavailable,
            "connector is reconnecting",
        )
        .with_details(serde_json::json!({"side": "builder-a"}));
        let entry = ForwardPortEntry {
            forward_id: ForwardId::new("fwd_test"),
            listen_side: "local".to_string(),
            listen_endpoint: "127.0.0.1:10000".to_string(),
            connect_side: "builder-a".to_string(),
            connect_endpoint: "127.0.0.1:10001".to_string(),
            protocol: ForwardPortProtocol::Tcp,
            phase: ForwardPortPhase::Reconnecting,
            error: Some(error),
            active_tcp_streams: 1,
        };
        let value = serde_json::to_value(&entry).unwrap();
        assert_eq!(value["phase"], "reconnecting");
        assert_eq!(value["error"]["code"], "unavailable");
        assert_eq!(value["error"]["details"]["side"], "builder-a");
        for obsolete in [
            "status",
            "listen_state",
            "connect_state",
            "last_error",
            "limits",
            "reconnect_attempts",
            "last_reconnect_at",
        ] {
            assert!(value.get(obsolete).is_none(), "obsolete field {obsolete}");
        }
        let schema = serde_json::to_value(schemars::schema_for!(ForwardPortEntry)).unwrap();
        assert!(schema["properties"]["error"].is_object());
        assert_eq!(
            schema["properties"]["phase"]["$ref"],
            "#/$defs/ForwardPortPhase"
        );
    }

    #[test]
    fn forward_ports_input_schema_has_type_object_without_top_level_combinators() {
        use schemars::generate::SchemaSettings;
        let generator = SchemaSettings::draft2020_12().into_generator();
        let schema = generator.into_root_schema_for::<ForwardPortsInput>();
        let value = serde_json::to_value(schema).unwrap();
        assert_eq!(
            value.get("type").and_then(|v| v.as_str()),
            Some("object"),
            "inputSchema must have top-level type=object for MCP client compatibility"
        );
        assert!(
            value.get("oneOf").is_none()
                && value.get("allOf").is_none()
                && value.get("anyOf").is_none(),
            "Anthropic API rejects oneOf/allOf/anyOf at the top level of tool input schemas"
        );
        assert!(
            value.get("properties").is_some(),
            "flat schema should have properties"
        );
    }
}
