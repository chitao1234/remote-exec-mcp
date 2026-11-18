use remote_exec_proto::id_tlv::extensions::{ExtensionValue, Extensions};
use remote_exec_proto::id_tlv::value::{decode, encode};

fn hex(text: &str) -> Vec<u8> {
    text.split_whitespace()
        .map(|value| u8::from_str_radix(value, 16).unwrap())
        .collect()
}

#[test]
fn shared_binary_extension_vectors() {
    for line in include_str!("fixtures/extension_vectors.txt").lines() {
        if line.starts_with('#') {
            continue;
        }
        let parts: Vec<_> = line.split('|').map(str::trim).collect();
        let name = parts[0];
        let bytes = hex(parts[1]);
        if name.starts_with("invalid_") {
            assert!(decode::<Extensions>(&bytes, 0).is_err(), "{name}");
        } else {
            let decoded = decode::<Extensions>(&bytes, 0).unwrap();
            assert_eq!(encode(&decoded, 0).unwrap(), hex(parts[2]), "{name}");
        }
    }
}

#[test]
fn extension_key_order_uses_utf8_bytes() {
    let mut values = Extensions::new();
    for key in ["中", "é", "z", "", "a"] {
        values.insert(key, ExtensionValue::null());
    }
    assert_eq!(
        values.iter().map(|(key, _)| key).collect::<Vec<_>>(),
        ["", "a", "z", "é", "中"]
    );
}
