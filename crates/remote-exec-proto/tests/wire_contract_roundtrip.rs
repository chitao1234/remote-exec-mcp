use remote_exec_proto::wire_contract::{
    EntryEnd, EntryStart, Error, ExecOpen, ExecOutputChunk, ExecReadFailure, ExecRelease,
    ForwardRegister, GapInfo, Hello, ImportOpen, InstanceId, ObjectId, ReplayInfo, SourceTerminal,
    TargetId, TranscriptAck, TranscriptOpenResult, TranscriptReadResult, TranscriptSeal,
    TransferAccept, Warning, Welcome,
};
use serde::{Serialize, de::DeserializeOwned};
use serde_json::Value;

fn roundtrip<T: DeserializeOwned + Serialize>(fixture: &str) {
    let expected: Value = serde_json::from_str(fixture).expect("fixture is valid json");
    let value: T = serde_json::from_str(fixture).expect("fixture decodes");
    let actual = serde_json::to_value(&value).expect("value encodes");
    assert_eq!(actual, expected);
}

#[test]
fn pilot_messages_round_trip() {
    roundtrip::<Error>(include_str!("fixtures/wire/error.json"));
    roundtrip::<Hello>(include_str!("fixtures/wire/hello.json"));
    roundtrip::<Welcome>(include_str!("fixtures/wire/welcome.json"));
    roundtrip::<remote_exec_proto::wire_contract::Activate>(include_str!(
        "fixtures/wire/activate.json"
    ));
    roundtrip::<remote_exec_proto::wire_contract::Activated>(include_str!(
        "fixtures/wire/activated.json"
    ));
    roundtrip::<ExecOutputChunk>(include_str!("fixtures/wire/output_chunk.json"));
    roundtrip::<SourceTerminal>(include_str!("fixtures/wire/exec_terminal.json"));
    roundtrip::<SourceTerminal>(include_str!("fixtures/wire/exec_terminal_signalled.json"));
    roundtrip::<SourceTerminal>(include_str!("fixtures/wire/exec_terminal_failed.json"));
    roundtrip::<ExecOpen>(include_str!("fixtures/wire/exec_open_start.json"));
    roundtrip::<ExecOpen>(include_str!("fixtures/wire/exec_open_resume.json"));
    roundtrip::<ExecRelease>(include_str!("fixtures/wire/exec_release_committed.json"));
    roundtrip::<ExecRelease>(include_str!("fixtures/wire/exec_release_abandon.json"));
    roundtrip::<ExecReadFailure>(include_str!("fixtures/wire/exec_read_failure.json"));
    roundtrip::<Warning>(include_str!("fixtures/wire/warning.json"));
    roundtrip::<Warning>(include_str!("fixtures/wire/warning_detail.json"));
    roundtrip::<ForwardRegister>(include_str!("fixtures/wire/forward_register.json"));
    roundtrip::<ForwardRegister>(include_str!("fixtures/wire/forward_register_udp.json"));
    roundtrip::<TranscriptSeal>(include_str!("fixtures/wire/transcript_seal.json"));
    roundtrip::<TranscriptSeal>(include_str!("fixtures/wire/transcript_seal_lost.json"));
    roundtrip::<GapInfo>(include_str!("fixtures/wire/transcript_gap.json"));
    roundtrip::<TranscriptAck>(include_str!("fixtures/wire/transcript_gap_ack.json"));
    roundtrip::<TranscriptReadResult>(include_str!("fixtures/wire/transcript_gap_read.json"));
    roundtrip::<ImportOpen>(include_str!("fixtures/wire/import_open.json"));
    roundtrip::<EntryStart>(include_str!("fixtures/wire/entry_start.json"));
    roundtrip::<EntryStart>(include_str!("fixtures/wire/entry_start_symlink.json"));
    roundtrip::<EntryEnd>(include_str!("fixtures/wire/entry_end.json"));
    roundtrip::<TranscriptOpenResult>(include_str!("fixtures/wire/transcript_open_result.json"));
    roundtrip::<ReplayInfo>(include_str!("fixtures/wire/replay_info.json"));
    roundtrip::<TransferAccept>(include_str!("fixtures/wire/transfer_accept.json"));
}

#[test]
fn ids_use_lowercase_hex() {
    let text = "\"00112233445566778899aabbccddeeff\"";
    let target: TargetId = serde_json::from_str(text).unwrap();
    let instance: InstanceId = serde_json::from_str(text).unwrap();
    let object: ObjectId = serde_json::from_str(text).unwrap();
    assert_eq!(serde_json::to_string(&target).unwrap(), text);
    assert_eq!(serde_json::to_string(&instance).unwrap(), text);
    assert_eq!(serde_json::to_string(&object).unwrap(), text);
    assert_eq!(target.0[0], 0x00);
    assert_eq!(target.0[15], 0xff);
    assert!(serde_json::from_str::<TargetId>("\"0011\"").is_err());
    assert!(serde_json::from_str::<TargetId>("\"00112233445566778899AABBCCDDEEFF\"").is_err());
}
