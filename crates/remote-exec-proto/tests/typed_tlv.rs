use remote_exec_proto::id_tlv;
use remote_exec_proto::id_tlv::value::{CodecError, Value, decode, encode};
use remote_exec_proto::wire_contract::*;
use serde::de::DeserializeOwned;

#[path = "fixtures/generated_minor_tlv.rs"]
mod generated_minor_tlv;
#[path = "fixtures/minor_evolution_types.rs"]
mod minor_fixture;

fn vector_bytes(vectors: &str, name: &str) -> Vec<u8> {
    vectors
        .lines()
        .find(|line| line.split_whitespace().next() == Some(name))
        .unwrap()
        .split_whitespace()
        .skip(1)
        .map(|byte| u8::from_str_radix(byte, 16).unwrap())
        .collect()
}

fn check<T: Value + DeserializeOwned + PartialEq + std::fmt::Debug>(name: &str, fixture: &str) {
    let value: T = serde_json::from_str(fixture).unwrap();
    let bytes = vector_bytes(include_str!("fixtures/typed_tlv_vectors.txt"), name);
    assert_eq!(decode::<T>(&bytes, 0).unwrap(), value);
    assert_eq!(encode(&value, 0).unwrap(), bytes);
}

#[test]
fn shared_typed_vectors() {
    macro_rules! sample {
        ($ty:ty, $name:literal) => {
            check::<$ty>(
                $name,
                include_str!(concat!("fixtures/wire/", $name, ".json")),
            );
        };
    }
    sample!(Hello, "hello");
    sample!(remote_exec_proto::rpc::ImageReadResponse, "image_read");
    sample!(Welcome, "welcome");
    sample!(Activate, "activate");
    sample!(Activated, "activated");
    sample!(ExecOutputChunk, "output_chunk");
    sample!(ExecOpen, "exec_open_start");
    sample!(ExecOpen, "exec_open_resume");
    sample!(ExecRelease, "exec_release_committed");
    sample!(ExecRelease, "exec_release_abandon");
    sample!(GapInfo, "transcript_gap");
    sample!(TranscriptAck, "transcript_gap_ack");
    sample!(TranscriptReadResult, "transcript_gap_read");
    sample!(ImportOpen, "import_open");
    sample!(EntryStart, "entry_start");
    sample!(EntryStart, "entry_start_symlink");
    sample!(EntryEnd, "entry_end");

    sample!(ReplayInfo, "replay_info");
    sample!(TransferAccept, "transfer_accept");
}

#[test]
fn required_optional_defaulted_and_closed_values_are_distinct() {
    assert_eq!(decode::<Activate>(&[], 0), Err(CodecError::MissingField(1)));
    assert_eq!(
        decode::<Activate>(&[1, 0, 1, 0], 0),
        Err(CodecError::DuplicateField(1))
    );
    assert_eq!(
        decode::<ForwardRole>(&[99], 0),
        Err(CodecError::UnknownVariant(99))
    );
    assert!(decode::<ProcessExit>(&[1, 1, 0, 2, 1, 0], 0).is_err());
    let value = decode::<ExecControlResponse>(&[1, 1, b'x', 2, 0, 99, 1, 0], 0).unwrap();
    assert_eq!(value.daemon_session_id, "x");
    assert!(value.warnings.is_empty());
    assert_eq!(encode(&value, 0).unwrap(), [1, 1, b'x', 2, 0]);
}

#[test]
fn generated_minor_fields_omit_old_additions_and_preserve_new_presence() {
    use minor_fixture::{MinorMode, MinorRecord};
    let vectors = include_str!("fixtures/minor_evolution_vectors.txt");
    let baseline = MinorRecord {
        required: 17,
        mode: MinorMode::Existing,
        label: None,
        enabled: false,
    };
    let baseline_bytes = vector_bytes(vectors, "baseline");
    assert_eq!(encode(&baseline, 0).unwrap(), baseline_bytes);
    assert_eq!(encode(&baseline, 1).unwrap(), baseline_bytes);
    for (name, enabled) in [("additions", true), ("optional_empty", false)] {
        let current = MinorRecord {
            label: Some(String::new()),
            enabled,
            ..baseline.clone()
        };
        let bytes = vector_bytes(vectors, name);
        assert_eq!(encode(&current, 1).unwrap(), bytes);
        assert_eq!(decode::<MinorRecord>(&bytes, 1).unwrap(), current);
        assert_eq!(encode(&current, 0).unwrap(), baseline_bytes);
        assert_eq!(decode::<MinorRecord>(&bytes, 0).unwrap(), baseline);
    }
    for (name, id) in [("duplicate_label", 3), ("duplicate_enabled", 4)] {
        let bytes = vector_bytes(vectors, name);
        assert_eq!(
            decode::<MinorRecord>(&bytes, 1),
            Err(CodecError::DuplicateField(id))
        );
        // Fields from later minors remain skippable for the old reader.
        assert_eq!(decode::<MinorRecord>(&bytes, 0).unwrap(), baseline);
    }
}

#[test]
fn generated_closed_enum_minor_gate_applies_to_direct_and_nested_values() {
    use minor_fixture::{MinorMode, MinorRecord};
    assert_eq!(MinorMode::Added.wire_value(), "Added");
    assert_eq!(MinorMode::from_wire_value("Added"), Some(MinorMode::Added));
    let vectors = include_str!("fixtures/minor_evolution_vectors.txt");
    let bytes = vector_bytes(vectors, "enum_added");
    assert_eq!(
        encode(&MinorMode::Added, 0),
        Err(CodecError::UnsupportedMinor(0))
    );
    assert_eq!(
        decode::<MinorMode>(&bytes, 0),
        Err(CodecError::UnknownVariant(2))
    );
    assert_eq!(encode(&MinorMode::Added, 1).unwrap(), bytes);
    assert_eq!(decode::<MinorMode>(&bytes, 1).unwrap(), MinorMode::Added);
    let record = MinorRecord {
        required: 17,
        mode: MinorMode::Added,
        label: None,
        enabled: false,
    };
    let bytes = vector_bytes(vectors, "record_added_mode");
    assert_eq!(encode(&record, 0), Err(CodecError::UnsupportedMinor(0)));
    assert_eq!(
        decode::<MinorRecord>(&bytes, 0),
        Err(CodecError::UnknownVariant(2))
    );
    assert_eq!(encode(&record, 1).unwrap(), bytes);
    assert_eq!(decode::<MinorRecord>(&bytes, 1).unwrap(), record);
}
