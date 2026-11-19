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
fn transcript_open_vectors_keep_creation_explicit_and_default_to_resume() {
    use remote_exec_proto::generated::messages::message;
    use remote_exec_proto::{message_codec, wire_contract::TranscriptOpen};

    // Field 1 has a 21-byte UTF-8 ID. Field 2 is a one-byte boolean,
    // omitted when false. These bytes are independent of the generated writer.
    let resume_bytes = b"\x01\x15sess_0123456789abcdef";
    let create_bytes = b"\x01\x15sess_0123456789abcdef\x02\x01\x01";
    let resume = TranscriptOpen {
        public_session_id: "sess_0123456789abcdef".into(),
        create_new: false,
    };
    let create = TranscriptOpen {
        create_new: true,
        ..resume.clone()
    };
    for (expected, bytes) in [
        (&resume, resume_bytes.as_slice()),
        (&create, create_bytes.as_slice()),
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
            b"\x01\x15sess_0123456789abcdef\x02\x01\x00",
            0
        )
        .unwrap(),
        resume
    );
}

#[test]
fn transcript_open_rejects_malformed_or_duplicate_creation_flags() {
    use remote_exec_proto::generated::messages::message;
    use remote_exec_proto::id_tlv::value::CodecError;
    use remote_exec_proto::message_codec;

    for bytes in [
        b"\x01\x15sess_0123456789abcdef\x02\x00".as_slice(),
        b"\x01\x15sess_0123456789abcdef\x02\x01\x02".as_slice(),
        b"\x01\x15sess_0123456789abcdef\x02\x02\x01\x00".as_slice(),
    ] {
        assert_eq!(
            message_codec::decode::<message::TranscriptOpen>(bytes, 0),
            Err(CodecError::InvalidValue)
        );
    }
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x02\x01\x00\x02\x01\x01",
            0
        ),
        Err(CodecError::DuplicateField(2))
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(
            b"\x01\x15sess_0123456789abcdef\x02\x01",
            0
        ),
        Err(CodecError::Framing(Error::Truncated))
    );
    assert_eq!(
        message_codec::decode::<message::TranscriptOpen>(b"\x02\x01\x01", 0),
        Err(CodecError::MissingField(1))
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
