//! Read-only inspection of private store records for behavioral tests.
use remote_exec_proto::generated::store_layouts::broker_sessions::{DeliveryKind, Root};
use remote_exec_proto::generated::store_layouts::{cpp_transcript, rust_transcript};
use remote_exec_proto::id_tlv::store;

pub fn transcript_metadata(path: &std::path::Path) -> anyhow::Result<serde_json::Value> {
    let bytes = store::read_file(path)?;
    let (id, total_bytes, earliest_offset, seal) = if bytes.starts_with(cpp_transcript::MAGIC) {
        let (_, metadata) = cpp_transcript::Root::decode_file(&bytes)?;
        (
            metadata.id,
            metadata.total_bytes,
            metadata.earliest_offset,
            metadata.seal,
        )
    } else {
        let (_, metadata) = rust_transcript::Root::decode_file(&bytes)?;
        (
            metadata.id,
            metadata.total_bytes,
            metadata.earliest_offset,
            metadata.seal,
        )
    };
    Ok(serde_json::json!({
        "id": id,
        "total_bytes": total_bytes,
        "earliest_offset": earliest_offset,
        "seal": seal,
    }))
}

pub fn sessions(bytes: &[u8]) -> anyhow::Result<serde_json::Value> {
    let (_, root) = Root::decode_file(bytes)?;
    let sessions = root
        .sessions
        .into_iter()
        .map(|record| {
            let delivery = match record.delivery_kind {
                DeliveryKind::Pending => "pending",
                DeliveryKind::TerminalDelivered => "terminal_delivered",
            };
            (
                record.session_id.clone(),
                serde_json::json!({
                    "session_id": record.session_id,
                    "target": record.target,
                    "daemon_id": record.daemon_id,
                    "daemon_session_id": record.daemon_session_id,
                    "daemon_instance_id": record.daemon_instance_id,
                    "captured_through": record.captured_through,
                    "completion": record.completion,
                    "delivery": { "kind": delivery, "through_offset": record.delivered_through },
                    "intent": record.intent,
                }),
            )
        })
        .collect::<serde_json::Map<_, _>>();
    Ok(serde_json::json!({"broker_id": root.broker_id, "sessions": sessions}))
}
