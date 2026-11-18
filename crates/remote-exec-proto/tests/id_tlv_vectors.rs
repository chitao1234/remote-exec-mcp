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
