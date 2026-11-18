//! Read-only inspection of private store records for behavioral tests.
use remote_exec_proto::generated::store_layouts::broker_sessions::{DeliveryKind, Root};
use remote_exec_proto::id_tlv::store::{self, Record};
use remote_exec_proto::wire_contract::TranscriptSeal;

pub fn transcript_metadata(path: &std::path::Path) -> anyhow::Result<serde_json::Value> {
    let bytes = store::read_file(path)?;
    let magic = if bytes.starts_with(b"REXTRSC\0") {
        b"REXTRSC\0"
    } else {
        b"REXTRSR\0"
    };
    let (_, body) = store::decode_file(&bytes, magic, 1)?;
    let fields = Record::decode(body)?;
    Ok(serde_json::json!({
        "id": fields.required::<String>(1)?,
        "total_bytes": fields.required::<u64>(2)?,
        "earliest_offset": fields.required::<u64>(3)?,
        "seal": fields.optional::<TranscriptSeal>(4)?,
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
