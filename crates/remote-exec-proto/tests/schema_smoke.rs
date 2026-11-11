use std::path::Path;

#[test]
fn generated_tool_schemas_are_standalone_objects() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("schemas");
    let mut count = 0;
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
        count += 1;
    }
    assert!(count >= 10, "expected all tool schemas, found {count}");
}
