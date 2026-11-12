use std::path::Path;

use crate::host_path;

pub(crate) fn host_path(
    raw: &str,
    windows_posix_root: Option<&Path>,
) -> anyhow::Result<host_path::ResolvedHostPath> {
    Ok(host_path::resolve_path_text_for_operation(
        raw,
        windows_posix_root,
    ))
}
