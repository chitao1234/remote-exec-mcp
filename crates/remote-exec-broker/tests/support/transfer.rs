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

#[cfg(unix)]
pub fn make_directory_readonly(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o555)).unwrap();
}

#[cfg(unix)]
pub fn assert_readonly_directory(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    assert_eq!(
        std::fs::metadata(path).unwrap().permissions().mode() & 0o777,
        0o555
    );
}

#[cfg(unix)]
pub fn restore_writable_directory(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o755)).unwrap();
}
