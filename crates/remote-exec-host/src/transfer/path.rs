use std::path::Path;

use crate::error::TransferError;
use crate::host_path;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;

pub(crate) fn source_path_text(path: &Path) -> Result<&str, TransferError> {
    path.to_str().ok_or_else(|| {
        TransferError::source_unsupported(
            "transfer source path or symlink target is not valid UTF-8",
        )
        .with_fact("reason", ExtensionValue::string("non_utf8_path"))
        .with_fact(
            "path",
            ExtensionValue::string(host_path::display_path(path)),
        )
    })
}

pub(crate) fn destination_path_text(path: &Path) -> Result<&str, TransferError> {
    path.to_str().ok_or_else(|| {
        TransferError::destination_unsupported("transfer destination path is not valid UTF-8")
            .with_fact("reason", ExtensionValue::string("non_utf8_path"))
            .with_fact(
                "path",
                ExtensionValue::string(host_path::display_path(path)),
            )
    })
}

pub(crate) fn host_path(
    raw: &str,
    windows_posix_root: Option<&Path>,
) -> anyhow::Result<host_path::ResolvedHostPath> {
    Ok(host_path::resolve_path_text_for_operation(
        raw,
        windows_posix_root,
    ))
}
