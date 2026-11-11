use remote_exec_proto::envelope::{decode_frame, encode_frame};
use remote_exec_proto::generated::contract::MessageKind;
use serde::Deserialize;

#[derive(Deserialize)]
struct Vector {
    kind: u8,
    body_hex: String,
    frame_hex: String,
}

#[test]
fn frame_vectors_match() {
    let vectors: Vec<Vector> =
        serde_json::from_str(include_str!("fixtures/frame/vectors.json")).unwrap();
    for vector in vectors {
        let kind = MessageKind::from_id(vector.kind).expect("known kind");
        let body = hex_decode(&vector.body_hex);
        let expected = hex_decode(&vector.frame_hex);
        assert_eq!(encode_frame(kind, &body).unwrap(), expected);
        let (decoded_kind, decoded_body, consumed) = decode_frame(&expected).unwrap();
        assert_eq!(decoded_kind, kind);
        assert_eq!(decoded_body, body.as_slice());
        assert_eq!(consumed, expected.len());
    }
}

fn hex_decode(text: &str) -> Vec<u8> {
    assert_eq!(text.len() % 2, 0);
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(text.len() / 2);
    for index in 0..bytes.len() / 2 {
        let high = digit(bytes[index * 2]);
        let low = digit(bytes[index * 2 + 1]);
        out.push((high << 4) | low);
    }
    out
}

fn digit(value: u8) -> u8 {
    match value {
        b'0'..=b'9' => value - b'0',
        b'a'..=b'f' => 10 + value - b'a',
        _ => panic!("invalid hex"),
    }
}
