use std::path::Path;

use serde_json::json;

use super::broker_process::BrokerProcess;

pub const CONFIG: &str = "\n[tools.file]\nread = true\nwrite = true\nedit = true\n";

pub async fn check_workflow(broker: &BrokerProcess, target_name: &str, workdir: &Path) {
    let targets = broker.call_tool("list_targets", &json!({})).await.unwrap();
    let target = targets.structured_content["targets"]
        .as_array()
        .unwrap()
        .iter()
        .find(|target| target["name"] == target_name)
        .unwrap();
    assert_eq!(target["daemon_info"]["supports_file_tools"], true);

    let path = "file-tools.txt";
    // More than one yamux window exercises streamed upload and receive credit.
    let original = format!("alpha\r\nbeta\r\nalpha\r\n{}", "x".repeat(300_000));
    let write = broker
        .call_tool(
            "write",
            &json!({"target":target_name,"file_path":path,"content":original}),
        )
        .await
        .unwrap();
    assert!(!write.is_error, "{}", write.text_output());
    assert_eq!(
        std::fs::read_to_string(workdir.join(path)).unwrap(),
        original
    );

    let read = broker
        .call_tool(
            "read",
            &json!({"target":target_name,"file_path":path,"offset":0,"limit":2}),
        )
        .await
        .unwrap();
    assert!(!read.is_error, "{}", read.text_output());
    assert!(read.text_output().contains("1: alpha\n2: beta"));
    assert!(read.text_output().contains("total lines unknown"));

    let ambiguous = broker
        .call_tool(
            "edit",
            &json!({"target":target_name,"file_path":path,"old_string":"alpha","new_string":"gamma"}),
        )
        .await
        .unwrap();
    assert!(ambiguous.is_error);
    assert_eq!(
        ambiguous.structured_content["error"]["code"],
        "file_old_string_ambiguous"
    );
    assert_eq!(
        std::fs::read_to_string(workdir.join(path)).unwrap(),
        original
    );

    let edit = broker
        .call_tool(
            "edit",
            &json!({"target":target_name,"file_path":path,"old_string":"alpha","new_string":"gamma","replace_all":true}),
        )
        .await
        .unwrap();
    assert!(!edit.is_error, "{}", edit.text_output());
    assert!(edit.text_output().contains("2 replacements"));
    assert_eq!(
        std::fs::read_to_string(workdir.join(path)).unwrap(),
        original.replace("alpha", "gamma")
    );

    let read = broker
        .call_tool(
            "read",
            &json!({"target":target_name,"file_path":path,"limit":10}),
        )
        .await
        .unwrap();
    assert!(!read.is_error, "{}", read.text_output());
    assert!(read.text_output().contains("1: gamma\n2: beta\n3: gamma"));
    assert!(read.text_output().contains("EOF reached, file has 4 lines"));

    let encoded = broker
        .call_tool(
            "write",
            &json!({"target":target_name,"file_path":"encoded.txt","content":"encoded\n","encoding":"UTF-8"}),
        )
        .await
        .unwrap();
    assert!(!encoded.is_error, "{}", encoded.text_output());

    let read_encoded = broker
        .call_tool(
            "read",
            &json!({"target":target_name,"file_path":"encoded.txt","encoding":"ascii"}),
        )
        .await
        .unwrap();
    assert!(!read_encoded.is_error, "{}", read_encoded.text_output());
    assert!(read_encoded.text_output().contains("1: encoded"));

    let unsupported = broker
        .call_tool(
            "write",
            &json!({"target":target_name,"file_path":"encoded.txt","content":"x","encoding":"no-such-codec"}),
        )
        .await
        .unwrap();
    assert!(unsupported.is_error);
    assert_eq!(
        unsupported.structured_content["error"]["code"],
        "bad_request"
    );
    assert_eq!(
        unsupported.structured_content["error"]["details"]["reason"],
        "unsupported_text_encoding"
    );
    assert_eq!(
        unsupported.structured_content["error"]["details"]["encoding"],
        "no-such-codec"
    );
    assert_eq!(
        std::fs::read_to_string(workdir.join("encoded.txt")).unwrap(),
        "encoded\n"
    );

    let encoded_path = "utf16.txt";
    let encoded_text = "中文😀\n";
    let encoded = broker
        .call_tool(
            "write",
            &json!({
                "target": target_name, "file_path": encoded_path,
                "content": encoded_text, "encoding": "utf-16le"
            }),
        )
        .await
        .unwrap();
    assert!(!encoded.is_error, "{}", encoded.text_output());
    let expected: Vec<u8> = encoded_text
        .encode_utf16()
        .flat_map(u16::to_le_bytes)
        .collect();
    assert_eq!(std::fs::read(workdir.join(encoded_path)).unwrap(), expected);
    let read = broker
        .call_tool(
            "read",
            &json!({
                "target": target_name, "file_path": encoded_path, "encoding": "utf-16le"
            }),
        )
        .await
        .unwrap();
    assert!(!read.is_error, "{}", read.text_output());
    assert!(read.text_output().contains("1: 中文😀"));
    let edit = broker
        .call_tool(
            "edit",
            &json!({
                "target": target_name, "file_path": encoded_path, "encoding": "utf-16le",
                "old_string": "中文", "new_string": "changed"
            }),
        )
        .await
        .unwrap();
    assert!(!edit.is_error, "{}", edit.text_output());
    let expected: Vec<u8> = "changed😀\n"
        .encode_utf16()
        .flat_map(u16::to_le_bytes)
        .collect();
    assert_eq!(std::fs::read(workdir.join(encoded_path)).unwrap(), expected);

    let missing = broker
        .call_tool(
            "read",
            &json!({"target":target_name,"file_path":"missing-file.txt"}),
        )
        .await
        .unwrap();
    assert!(missing.is_error);
    assert_eq!(missing.structured_content["error"]["code"], "file_missing");
}
