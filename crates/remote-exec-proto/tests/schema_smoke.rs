use std::path::Path;

#[test]
fn command_result_schema_has_no_original_command_metadata() {
    let schema = schemars::schema_for!(remote_exec_proto::public::CommandToolResult);
    let schema = serde_json::to_value(schema).unwrap();
    let properties = schema["properties"].as_object().unwrap();
    assert!(!properties.contains_key("session_command"));
    for name in ["target", "session_id", "output", "status"] {
        assert!(properties.contains_key(name));
    }
    for removed in ["next_offset", "total_bytes", "earliest_offset", "gap"] {
        assert!(!properties.contains_key(removed));
    }
}

#[test]
fn generated_tool_schemas_are_standalone_objects() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("schemas");
    let mut names = std::collections::BTreeSet::new();
    for entry in std::fs::read_dir(&dir).expect("schemas directory") {
        let path = entry.expect("schema entry").path();
        if path.extension().and_then(|ext| ext.to_str()) != Some("json") {
            continue;
        }
        let text = std::fs::read_to_string(&path).expect("read schema");
        let value: serde_json::Value = serde_json::from_str(&text).expect("schema json");
        assert_eq!(
            value.get("type").and_then(|value| value.as_str()),
            Some("object"),
            "{} must declare a top-level object",
            path.display()
        );
        assert!(
            !text.contains("\"$defs\""),
            "{} must not contain $defs",
            path.display()
        );
        names.insert(path.file_stem().unwrap().to_str().unwrap().to_owned());
    }
    let expected = [
        "apply_patch",
        "edit",
        "exec_command",
        "forward_ports",
        "list_targets",
        "read",
        "transfer_files",
        "view_image",
        "write",
        "write_stdin",
    ]
    .into_iter()
    .map(str::to_owned)
    .collect();
    assert_eq!(
        names, expected,
        "maintained MCP schema inventory must match"
    );
}
