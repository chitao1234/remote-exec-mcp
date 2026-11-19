//! Inspection of private replay files for daemon behavior tests.

use std::path::{Path, PathBuf};

/// Discover files without depending on private identity/run directory names.
/// Tests may inspect the cache bytes, but public IDs never encode its path.
pub fn files(root: &Path) -> Vec<PathBuf> {
    let mut pending = vec![root.to_path_buf()];
    let mut files = Vec::new();
    while let Some(dir) = pending.pop() {
        for item in std::fs::read_dir(&dir).unwrap() {
            let item = item.unwrap();
            let kind = item.file_type().unwrap();
            if kind.is_dir() {
                pending.push(item.path());
            } else if kind.is_file()
                && item
                    .path()
                    .extension()
                    .is_some_and(|ext| ext.to_string_lossy().eq_ignore_ascii_case("bin"))
            {
                files.push(item.path());
            }
        }
    }
    files.sort();
    files
}

#[track_caller]
pub fn only_file(root: &Path) -> PathBuf {
    let mut files = files(root);
    assert_eq!(
        files.len(),
        1,
        "expected one replay file in {}: {files:?}",
        root.display()
    );
    files.pop().unwrap()
}
