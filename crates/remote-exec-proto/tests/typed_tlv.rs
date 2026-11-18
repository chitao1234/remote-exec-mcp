use remote_exec_proto::id_tlv::value::{CodecError, Value, decode, encode};
use remote_exec_proto::wire_contract::*;
use serde::de::DeserializeOwned;

fn check<T: Value + DeserializeOwned + PartialEq + std::fmt::Debug>(name: &str, fixture: &str) {
    let value: T = serde_json::from_str(fixture).unwrap();
    let vector = include_str!("fixtures/typed_tlv_vectors.txt")
        .lines()
        .find(|line| line.split_whitespace().next() == Some(name))
        .unwrap();
    let bytes: Vec<u8> = vector
        .split_whitespace()
        .skip(1)
        .map(|byte| u8::from_str_radix(byte, 16).unwrap())
        .collect();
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
