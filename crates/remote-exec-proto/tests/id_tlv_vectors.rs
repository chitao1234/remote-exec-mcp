use remote_exec_proto::id_tlv::{Error, Reader, Writer};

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
