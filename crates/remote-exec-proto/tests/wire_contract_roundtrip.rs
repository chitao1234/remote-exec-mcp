use remote_exec_proto::wire_contract::{
    EntryEnd, EntryStart, ErrorReply, ExecOpen, ExecOutputChunk, ExecReadFailure, ExecRelease,
    ForwardRegister, GapInfo, Hello, ImportOpen, InstanceId, ReplayInfo, SourceTerminal,
    TranscriptAck, TranscriptOpenResult, TranscriptReadResult, TranscriptSeal, TransferAccept,
    Welcome,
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
    roundtrip::<ErrorReply>(include_str!("fixtures/wire/error.json"));
    roundtrip::<Hello>(include_str!("fixtures/wire/hello.json"));
    roundtrip::<Welcome>(include_str!("fixtures/wire/welcome.json"));
    roundtrip::<remote_exec_proto::wire_contract::Activate>(include_str!(
        "fixtures/wire/activate.json"
    ));
    roundtrip::<remote_exec_proto::wire_contract::Activated>(include_str!(
        "fixtures/wire/activated.json"
    ));
    roundtrip::<remote_exec_proto::wire_contract::ExecWriteStart>(include_str!(
        "fixtures/wire/exec_write_start.json"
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
fn instance_id_matches_shared_codec_vectors() {
    let cases: Value =
        serde_json::from_str(include_str!("fixtures/wire/instance_id_cases.json")).unwrap();
    for case in cases["valid"].as_array().unwrap() {
        let instance: InstanceId = serde_json::from_value(case["wire"].clone()).unwrap();
        let bytes: [u8; 16] = serde_json::from_value(case["bytes"].clone()).unwrap();
        assert_eq!(instance.0, bytes);
        assert_eq!(serde_json::to_value(instance).unwrap(), case["wire"]);
    }
    for value in cases["invalid"].as_array().unwrap() {
        assert!(serde_json::from_value::<InstanceId>(value.clone()).is_err());
    }
}
