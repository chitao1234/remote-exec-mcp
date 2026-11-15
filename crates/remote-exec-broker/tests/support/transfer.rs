use std::path::Path;

/// One root at an exact destination, using each endpoint's own path syntax.
pub fn exact_transfer(
    source_target: &str,
    source: &Path,
    destination_target: &str,
    destination: &Path,
    overwrite: &str,
    create_parent: bool,
) -> serde_json::Value {
    serde_json::json!({
        "source": {"target": source_target, "path": source.display().to_string()},
        "destination": {"target": destination_target, "path": destination.display().to_string()},
        "destination_mode": "exact", "overwrite": overwrite, "create_parent": create_parent,
    })
}
