//! Read-only inspection of private store records for behavioral tests.
use remote_exec_proto::id_tlv::{
    store::{self, Record},
    value::Binary,
};
use remote_exec_proto::wire_contract::{BrokerCompletion, ExecCloseCause, TranscriptSeal};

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
    let (_, body) = store::decode_file(bytes, b"REXSESS\0", 1)?;
    let fields = Record::decode(body)?;
    let mut sessions = serde_json::Map::new();
    for bytes in fields.required::<Vec<Binary>>(2)? {
        let record = Record::decode(&bytes.0)?;
        let id: String = record.required(1)?;
        let delivery = match record.required::<u8>(9)? {
            1 => "pending",
            2 => "terminal_delivered",
            _ => anyhow::bail!("invalid fixture delivery"),
        };
        sessions.insert(
            id.clone(),
            serde_json::json!({
                "session_id": id,
                "target": record.required::<String>(2)?,
                "daemon_id": record.required::<String>(3)?,
                "daemon_session_id": record.required::<String>(4)?,
                "daemon_instance_id": record.required::<String>(5)?,
                "captured_through": record.required::<u64>(7)?,
                "completion": record.optional::<BrokerCompletion>(8)?,
                "delivery": { "kind": delivery, "through_offset": record.required::<u64>(10)? },
                "intent": record.optional::<ExecCloseCause>(11)?,
            }),
        );
    }
    Ok(serde_json::json!({"broker_id": fields.required::<String>(1)?, "sessions": sessions}))
}
