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
