use std::{
    fs::{self, OpenOptions},
    io::Write,
    os::unix::fs::OpenOptionsExt,
    path::Path,
};

use anyhow::Context;

pub(super) fn write_text_file(
    path: &Path,
    tmp_path: &Path,
    contents: &str,
    mode: u32,
) -> anyhow::Result<()> {
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(mode)
        .open(tmp_path)
        .with_context(|| format!("creating {}", tmp_path.display()))?;
    if let Err(error) = file.write_all(contents.as_bytes()) {
        drop(file);
        let _ = fs::remove_file(tmp_path);
        return Err(error).with_context(|| format!("writing {}", tmp_path.display()));
    }
    drop(file);
    if let Err(error) = fs::rename(tmp_path, path) {
        let _ = fs::remove_file(tmp_path);
        return Err(error)
            .with_context(|| format!("renaming {} -> {}", tmp_path.display(), path.display()));
    }
    Ok(())
}
