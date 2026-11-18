use remote_exec_proto::generated::wire_tlv::{ExecOutputChunkView, ImageReadResponseView};
use remote_exec_proto::id_tlv;
use remote_exec_proto::id_tlv::value::{CodecError, Value, decode, encode};
use remote_exec_proto::message_codec::{self, OwnedPayload};
use remote_exec_proto::wire_contract::*;
use serde::de::DeserializeOwned;

#[path = "fixtures/generated_minor_tlv.rs"]
mod generated_minor_tlv;
#[path = "fixtures/minor_evolution_types.rs"]
mod minor_fixture;

#[test]
fn owned_hot_payloads_retain_the_original_allocation_and_wire_bytes() {
    let text = "output data ".repeat(8192);
    let original_text = text.as_ptr();
    let output = ExecOutputChunk {
        from_offset: 100,
        text,
    };
    let expected = encode(&output, 0).unwrap();
    let chunks = output.into_message_body(0).unwrap().into_chunks();
    assert!(chunks.iter().any(|part| part.as_ptr() == original_text));
    let encoded: Vec<u8> = chunks
        .iter()
        .flat_map(|part| part.iter().copied())
        .collect();
    assert_eq!(encoded, expected);

    let bytes = vec![0xff; 128 * 1024];
    let original_bytes = bytes.as_ptr();
    let image = remote_exec_proto::rpc::ImageReadResponse {
        mime_type: "image/x".into(),
        bytes: id_tlv::value::Binary(bytes),
        detail: Some("original".into()),
    };
    let expected = encode(&image, 0).unwrap();
    let chunks = image.into_message_body(0).unwrap().into_chunks();
    assert!(chunks.iter().any(|part| part.as_ptr() == original_bytes));
    assert_eq!(
        chunks
            .iter()
            .flat_map(|part| part.iter().copied())
            .collect::<Vec<_>>(),
        expected
    );
}

#[test]
fn hot_views_borrow_payloads_and_keep_optional_presence() {
    let output = bytes::Bytes::from(vector_bytes(
        include_str!("fixtures/typed_tlv_vectors.txt"),
        "output_chunk",
    ));
    let text = {
        let view = ExecOutputChunkView::decode(&output, 0).unwrap();
        assert_eq!(view.from_offset, 100);
        assert_eq!(view.text, "END");
        let text = output.slice_ref(view.text.as_bytes());
        assert_eq!(text.as_ptr(), view.text.as_ptr());
        text
    };
    drop(output);
    assert_eq!(text, b"END"[..]);
    let image = vector_bytes(
        include_str!("fixtures/borrowed_tlv_vectors.txt"),
        "image_optional_empty",
    );
    let view = ImageReadResponseView::decode(&image, 0).unwrap();
    assert_eq!(view.mime_type, "image/x");
    assert_eq!(view.detail, Some(""));
    assert_eq!(view.bytes, &[0, 255, b'"', b'\\']);
    assert!(view.bytes.as_ptr() >= image.as_ptr());
    assert!(view.bytes.as_ptr_range().end <= image.as_ptr_range().end);
    let owned = decode::<remote_exec_proto::rpc::ImageReadResponse>(&image, 0).unwrap();
    assert_eq!(encode(&owned, 0).unwrap(), image);
}

#[test]
fn borrowed_readers_match_owned_validation_and_unknown_field_rules() {
    let vectors = include_str!("fixtures/borrowed_tlv_vectors.txt");
    for name in [
        "output_missing_offset",
        "output_duplicate_text",
        "output_invalid_text",
        "output_truncated_text",
    ] {
        let bytes = vector_bytes(vectors, name);
        let owned = decode::<ExecOutputChunk>(&bytes, 0).map(|_| ());
        let borrowed = ExecOutputChunkView::decode(&bytes, 0).map(|_| ());
        assert!(owned.is_err(), "{name}");
        assert_eq!(owned, borrowed, "{name}");
    }
    for name in [
        "image_missing_bytes",
        "image_duplicate_bytes",
        "image_invalid_mime",
    ] {
        let bytes = vector_bytes(vectors, name);
        let owned = decode::<remote_exec_proto::rpc::ImageReadResponse>(&bytes, 0).map(|_| ());
        let borrowed = ImageReadResponseView::decode(&bytes, 0).map(|_| ());
        assert!(owned.is_err(), "{name}");
        assert_eq!(owned, borrowed, "{name}");
    }
    for name in ["output_unknown", "output_empty"] {
        let bytes = vector_bytes(vectors, name);
        let view = ExecOutputChunkView::decode(&bytes, 0).unwrap();
        let owned = decode::<ExecOutputChunk>(&bytes, 0).unwrap();
        assert_eq!(view.from_offset, owned.from_offset);
        assert_eq!(view.text, owned.text);
    }
}

#[test]
fn generated_borrowed_minor_rules_match_owned_readers_and_writers() {
    use generated_minor_tlv::BorrowRecordView;
    use minor_fixture::BorrowRecord;
    let vectors = include_str!("fixtures/borrowed_tlv_vectors.txt");
    let baseline = vector_bytes(vectors, "borrow_baseline");
    for name in [
        "borrow_baseline",
        "borrow_additions",
        "borrow_invalid_later_text",
        "borrow_duplicate_later_text",
        "borrow_invalid_later_bool",
        "borrow_unknown_payload",
    ] {
        let bytes = vector_bytes(vectors, name);
        for minor in [0, 1] {
            let owned = decode::<BorrowRecord>(&bytes, minor);
            let view = BorrowRecordView::decode(&bytes, minor);
            match (owned, view) {
                (Ok(owned), Ok(view)) => {
                    assert_eq!(view.text, owned.text);
                    assert_eq!(view.label, owned.label.as_deref());
                    assert_eq!(view.enabled, owned.enabled);
                    let expected = encode(&owned, minor).unwrap();
                    let chunks = owned.into_message_body(minor).unwrap().into_chunks();
                    assert_eq!(chunks.into_iter().flatten().collect::<Vec<_>>(), expected);
                    if minor == 0 {
                        assert_eq!(expected, baseline);
                    }
                }
                (Err(owned), Err(view)) => assert_eq!(owned, view, "{name} minor {minor}"),
                result => panic!("borrowed/owned mismatch: {name} minor {minor}: {result:?}"),
            }
        }
    }
}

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
    sample!(FileReadComplete, "file_read_complete");
    sample!(FileWriteStart, "file_write_start");
    sample!(ExecWriteStart, "exec_write_start");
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
fn stdin_start_rejects_old_full_text_and_malformed_metadata() {
    let vectors = include_str!("fixtures/stdin_start_vectors.txt");
    for line in vectors
        .lines()
        .filter(|line| !line.is_empty() && !line.starts_with('#'))
    {
        let name = line.split_whitespace().next().unwrap();
        let bytes = vector_bytes(vectors, name);
        let result = decode::<ExecWriteStart>(&bytes, 0);
        if name.starts_with("valid_") {
            let start = result.unwrap();
            assert_eq!(start.daemon_session_id, "s");
            assert_eq!(start.content_bytes, 0);
            assert_eq!(start.pty_size, None);
        } else {
            assert!(result.is_err(), "{name}");
        }
    }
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

#[test]
fn generated_minor_rules_propagate_through_collection_elements() {
    use minor_fixture::{MinorMode, MinorRecord};
    let vectors = include_str!("fixtures/minor_evolution_vectors.txt");
    let baseline = vec![MinorRecord {
        required: 17,
        mode: MinorMode::Existing,
        label: None,
        enabled: false,
    }];
    let current = vec![MinorRecord {
        label: Some(String::new()),
        enabled: true,
        ..baseline[0].clone()
    }];
    let old_bytes = vector_bytes(vectors, "array_baseline");
    let bytes = vector_bytes(vectors, "array_additions");
    assert_eq!(encode(&baseline, 0).unwrap(), old_bytes);
    assert_eq!(encode(&current, 0).unwrap(), old_bytes);
    assert_eq!(encode(&current, 1).unwrap(), bytes);
    assert_eq!(decode::<Vec<MinorRecord>>(&bytes, 0).unwrap(), baseline);
    assert_eq!(decode::<Vec<MinorRecord>>(&bytes, 1).unwrap(), current);

    let added = vec![MinorRecord {
        mode: MinorMode::Added,
        ..baseline[0].clone()
    }];
    let bytes = vector_bytes(vectors, "array_added_mode");
    assert_eq!(encode(&added, 0), Err(CodecError::UnsupportedMinor(0)));
    assert_eq!(
        decode::<Vec<MinorRecord>>(&bytes, 0),
        Err(CodecError::UnknownVariant(2))
    );
    assert_eq!(encode(&added, 1).unwrap(), bytes);
    assert_eq!(decode::<Vec<MinorRecord>>(&bytes, 1).unwrap(), added);
}

#[test]
fn generated_readers_validate_only_fields_visible_at_the_selected_minor() {
    use minor_fixture::{MinorMode, MinorRecord};
    let vectors = include_str!("fixtures/minor_evolution_vectors.txt");
    let baseline = MinorRecord {
        required: 17,
        mode: MinorMode::Existing,
        label: None,
        enabled: false,
    };
    let bytes = vector_bytes(vectors, "invalid_later_bool");
    assert_eq!(decode::<MinorRecord>(&bytes, 0).unwrap(), baseline);
    assert_eq!(
        decode::<MinorRecord>(&bytes, 1),
        Err(CodecError::InvalidValue)
    );

    // Unknown fields have opaque payloads. They still require valid TLV framing,
    // but neither reader may interpret these bytes as a known scalar value.
    let bytes = vector_bytes(vectors, "unknown_payload");
    for minor in [0, 1] {
        let decoded = decode::<MinorRecord>(&bytes, minor).unwrap();
        assert_eq!(decoded, baseline);
        assert_eq!(
            encode(&decoded, minor).unwrap(),
            vector_bytes(vectors, "baseline")
        );
    }
}
