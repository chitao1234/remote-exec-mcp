use remote_exec_proto::id_tlv::{Error, Reader, Writer};

#[test]
fn shared_handshake_vectors_match_and_reject_malformed_fields() {
    use remote_exec_proto::handshake::{
        decode_hello, decode_welcome, encode_hello, encode_welcome,
    };
    for line in include_str!("fixtures/handshake_vectors.txt").lines() {
        let Some((name, hex)) = line.split_once(' ') else {
            continue;
        };
        if name.starts_with('#') {
            continue;
        }
        let bytes = decode_hex(hex);
        if name.starts_with("invalid_") {
            assert!(decode_hello(&bytes).is_err(), "{name}");
        } else if name == "welcome" {
            let expected =
                serde_json::from_str(include_str!("fixtures/wire/welcome.json")).unwrap();
            assert_eq!(decode_welcome(&bytes).unwrap(), expected);
            assert_eq!(encode_welcome(&expected).unwrap(), bytes);
        } else {
            let expected = serde_json::from_str(include_str!("fixtures/wire/hello.json")).unwrap();
            assert_eq!(decode_hello(&bytes).unwrap(), expected);
            if name == "hello" {
                assert_eq!(encode_hello(&expected).unwrap(), bytes);
            }
        }
    }
}

#[test]
fn transfer_capability_has_distinct_baseline_values_for_absent_false_and_true() {
    use remote_exec_proto::{id_tlv::value, rpc::TargetCapabilities};

    let baseline = b"\x01\x01\x01\x02\x01\x01\x03\x01\x00\x04\x01\x01";
    for (suffix, advertised, effective) in [
        (&b""[..], None, true),
        (&b"\x06\x01\x00"[..], Some(false), false),
        (&b"\x06\x01\x01"[..], Some(true), true),
    ] {
        let bytes = [baseline.as_slice(), suffix].concat();
        let caps = value::decode::<TargetCapabilities>(&bytes, 0).unwrap();
        assert_eq!(caps.supports_transfer, advertised);
        assert_eq!(caps.supports_compatible_transfer(), effective);
        assert_eq!(value::encode(&caps, 0).unwrap(), bytes);
    }
}

#[test]
fn transcript_open_vectors_keep_archive_modes_explicit() {
    use remote_exec_proto::generated::messages::message;
    use remote_exec_proto::{
        message_codec,
        wire_contract::{TranscriptOpen, TranscriptOpenMode},
    };

    // Field 1 has a 21-byte UTF-8 ID. Required field 3 selects the archive
    // operation; field 4 omits offset zero. These bytes do not use the writer.
    let resume_bytes = b"\x01\x15sess_0123456789abcdef\x03\x01\x02";
    let create_bytes = b"\x01\x15sess_0123456789abcdef\x03\x01\x01";
    let continue_bytes = b"\x01\x15sess_0123456789abcdef\x03\x01\x03\x04\x02\xac\x02";
    let resume = TranscriptOpen {
        public_session_id: "sess_0123456789abcdef".into(),
        mode: TranscriptOpenMode::Resume,
        from_offset: 0,
        gaps_from_offset: 0,
    };
    let create = TranscriptOpen {
        mode: TranscriptOpenMode::CreateNew,
        ..resume.clone()
    };
    let continued = TranscriptOpen {
        mode: TranscriptOpenMode::Continue,
        from_offset: 300,
        ..resume.clone()
    };
    for (expected, bytes) in [
        (&resume, resume_bytes.as_slice()),
        (&create, create_bytes.as_slice()),
        (&continued, continue_bytes.as_slice()),
    ] {
        assert_eq!(
            message_codec::encode::<message::TranscriptOpen>(expected, 0)
                .unwrap()
                .body(),
            bytes
        );
        assert_eq!(
            message_codec::decode::<message::TranscriptOpen>(bytes, 0).unwrap(),
            *expected
        );
    }
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x01\x02\x04\x01\x00",
            0
        )
        .unwrap(),
        resume
    );
}

#[test]
fn transcript_open_rejects_missing_unknown_or_malformed_archive_modes() {
    use remote_exec_proto::generated::messages::message;
    use remote_exec_proto::id_tlv::value::CodecError;
    use remote_exec_proto::message_codec;

    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x00",
            0
        ),
        Err(CodecError::Framing(Error::Truncated))
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x02\x01\x00",
            0
        ),
        Err(CodecError::InvalidValue)
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x01\x01\x03\x01\x02",
            0
        ),
        Err(CodecError::DuplicateField(3))
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x01",
            0
        ),
        Err(CodecError::Framing(Error::Truncated))
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(b"\x03\x01\x01", 0),
        Err(CodecError::MissingField(1))
    );
    for legacy in [
        b"\x01\x15sess_0123456789abcdef".as_slice(),
        b"\x01\x15sess_0123456789abcdef\x02\x01\x01".as_slice(),
    ] {
        assert_eq!(
            message_codec::decode::<message::TranscriptOpen>(legacy, 0),
            Err(CodecError::MissingField(3))
        );
    }
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x03\x01\x04",
            0
        ),
        Err(CodecError::UnknownVariant(4))
    );
}

#[test]
fn transcript_retention_results_include_the_authoritative_earliest_offset() {
    use remote_exec_proto::id_tlv::value::{self, Value};
    use remote_exec_proto::wire_contract::{TranscriptAck, TranscriptReadResult, TranscriptSealed};

    fn vector<T: Value + std::fmt::Debug + PartialEq>(expected: T, bytes: &[u8]) {
        assert_eq!(value::encode(&expected, 0).unwrap(), bytes);
        assert_eq!(value::decode::<T>(bytes, 0).unwrap(), expected);
    }

    vector(
        TranscriptAck {
            earliest_offset: 300,
            through_offset: 305,
        },
        b"\x01\x02\xb1\x02\x02\x02\xac\x02",
    );
    vector(
        TranscriptReadResult {
            earliest_offset: 300,
            from_offset: 300,
            file_offset: 0,
            length: 5,
            total_bytes: 305,
        },
        b"\x01\x02\xac\x02\x02\x01\x00\x03\x01\x05\x04\x02\xb1\x02\x05\x02\xac\x02",
    );
    vector(
        TranscriptSealed {
            earliest_offset: 300,
        },
        b"\x01\x02\xac\x02",
    );
}

#[test]
fn transcript_owner_store_matches_its_private_file_vector() {
    use remote_exec_proto::generated::store_layouts::transcript_owner::Root;
    use remote_exec_proto::id_tlv::store::Record;

    // Eight-byte magic, little-endian major 1/minor 0, then field 1's
    // eight-byte broker identity. This fixture does not use the store writer.
    let bytes = b"REXTOWN\0\x01\x00\x00\x00\x01\x08broker-a";
    let owner = Root {
        broker_id: "broker-a".into(),
        persistent_fields: Record::default(),
    };
    assert_eq!(owner.encode_file(0).unwrap(), bytes);
    assert_eq!(Root::decode_file(bytes).unwrap(), (0, owner));

    let wrong_major = b"REXTOWN\0\x02\x00\x00\x00\x01\x08broker-a";
    let error = Root::decode_file(wrong_major).unwrap_err();
    assert_eq!(error.kind(), std::io::ErrorKind::InvalidData);
    assert!(error.to_string().contains("major 2"));
}

fn decode_hex(text: &str) -> Vec<u8> {
    text.split_whitespace()
        .map(|byte| u8::from_str_radix(byte, 16).unwrap())
        .collect()
}

#[test]
fn shared_valid_field_vectors_round_trip() {
    for line in include_str!("fixtures/id_tlv_vectors.txt").lines() {
        let mut parts = line.split_whitespace();
        let Some(name) = parts.next() else { continue };
        if name.starts_with('#') || name.starts_with("invalid_") {
            continue;
        }
        let expected = if parts.clone().next() == Some("-") {
            Vec::new()
        } else {
            decode_hex(&parts.collect::<Vec<_>>().join(" "))
        };
        let mut reader = Reader::new(&expected);
        let mut writer = Writer::new();
        while let Some(field) = reader.next_field().unwrap() {
            writer.field(field.id, field.payload).unwrap();
        }
        assert_eq!(writer.as_slice(), expected, "vector {name}");
    }
}

#[test]
fn shared_invalid_field_vectors_are_rejected() {
    for line in include_str!("fixtures/id_tlv_vectors.txt").lines() {
        let mut parts = line.split_whitespace();
        let Some(name) = parts.next() else { continue };
        if !name.starts_with("invalid_") {
            continue;
        }
        let bytes = decode_hex(&parts.collect::<Vec<_>>().join(" "));
        let mut reader = Reader::new(&bytes);
        assert!(
            matches!(
                reader.next_field(),
                Err(Error::FieldIdZero
                    | Error::FieldIdOutOfRange
                    | Error::Truncated
                    | Error::NonCanonicalVarint)
            ),
            "vector {name}"
        );
    }
}
