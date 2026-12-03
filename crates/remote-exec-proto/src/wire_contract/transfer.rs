//! Transfer control messages.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// Open an export on the source daemon.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExportOpen {
    /// Opaque transfer identifier.
    pub transfer_id: String,
    /// Source paths.
    pub sources: Vec<String>,
    /// Whether the source follows, preserves, or skips symlinks.
    pub symlink_mode: TransferSymlinkMode,
    /// Source-relative paths to exclude.
    pub exclude: Vec<String>,
    /// Compression requested by the broker.
    pub compression: TransferCompression,
}

/// Kind of a source or entry root.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum RootKind {
    /// A regular file.
    File,
    /// A directory.
    Directory,
    /// A symbolic link.
    Symlink,
    /// Multiple sources sharing a destination root.
    Multiple,
}

/// One source root.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Root {
    /// Root name.
    pub name: String,
    /// Root kind.
    pub kind: RootKind,
    /// Source-owned root location, used only by the same daemon instance.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub source_path: Option<String>,
}

/// Roots returned by an export.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Roots {
    /// Source endpoint identity.
    pub source_endpoint_id: String,
    /// Source roots.
    pub roots: Vec<Root>,
    /// Compression the source will apply.
    pub compression: TransferCompression,
}

/// How the destination interprets its path.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferMode {
    /// Destination is the target path.
    Exact,
    /// Destination is a directory that receives one child per root.
    IntoDirectory,
    /// Choose based on the destination.
    Auto,
}

/// Open an import on the destination daemon.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ImportOpen {
    /// Opaque transfer identifier.
    pub transfer_id: String,
    /// Destination path.
    pub destination: String,
    /// Destination interpretation.
    pub mode: TransferMode,
    /// Existing-entry behavior.
    pub overwrite: TransferOverwrite,
    /// Whether missing destination parents may be created.
    pub create_parent: bool,
    /// Source roots.
    pub roots: Vec<Root>,
    /// Source endpoint identity.
    pub source_endpoint_id: String,
    /// Compression the source will apply.
    pub compression: TransferCompression,
    /// How a destination root symlink is handled. Missing on protocol minor 0.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub destination_symlink_mode: Option<TransferDestinationSymlinkMode>,
}

/// Compression chosen for a transfer.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferCompression {
    /// No compression.
    #[default]
    None,
    /// Zstandard.
    Zstd,
}

/// Existing-entry behavior for a transfer.
#[derive(Debug, Clone, Copy, Default, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferOverwrite {
    /// Stop at the first collision.
    Fail,
    /// Keep destination-only entries and overwrite matching ones.
    #[default]
    Merge,
    /// Merge, then remove destination entries absent from the source.
    Replace,
}

/// How source symlinks are handled.
#[derive(Debug, Clone, Copy, Default, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferSymlinkMode {
    /// Preserve symlinks as symlinks.
    #[default]
    Preserve,
    /// Follow symlinks.
    Follow,
    /// Skip symlinks.
    Skip,
}

/// How a destination root symlink is handled during import.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferDestinationSymlinkMode {
    /// Follow the root symlink and operate on its target.
    #[default]
    Follow,
    /// Replace the root symlink itself.
    Replace,
}

/// Destination acceptance.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferAccept {
    /// Resolved destination interpretation.
    pub destination_mode: TransferMode,
    /// Destination path after resolution.
    pub resolved_destination: String,
    /// Destination names for each source root.
    pub root_plan: Vec<String>,
    /// Negotiated compression.
    pub compression: TransferCompression,
}

/// Start a source root.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct RootStart {
    /// Index into `root_plan`.
    pub root_index: u32,
    /// Destination name.
    pub name: String,
}

/// Kind of a transferred entry.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum EntryKind {
    /// A regular file.
    File,
    /// A directory.
    Directory,
    /// A symbolic link.
    Symlink,
}

/// Start one entry.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct EntryStart {
    /// Index into `root_plan`.
    pub root_index: u32,
    /// Path relative to the root.
    pub rel_path: String,
    /// Entry kind.
    pub kind: EntryKind,
    /// Initial source size in bytes. The actual byte count ends at `EntryEnd`.
    pub size: u64,
    /// Unix mode, when known.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub mode: Option<u32>,
    /// Symlink target, when the entry is a symlink.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub symlink_target: Option<String>,
}

/// End one entry.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct EntryEnd {}

/// Final destination state.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum DestinationState {
    /// The transfer made no destination changes.
    Unchanged,
    /// The destination did not exist.
    Created,
    /// Entries were merged into an existing destination.
    Merged,
    /// The destination roots were replaced.
    Replaced,
    /// The transfer failed after writing something.
    Partial,
}

/// One non-fatal transfer warning.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferWarning {
    /// Stable warning code.
    pub code: String,
    /// Human-readable message.
    pub message: String,
}

/// Transfer completion summary.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferComplete {
    /// Number of entries written.
    pub entries: u64,
    /// Number of files written.
    pub files: u64,
    /// Number of directories written.
    pub directories: u64,
    /// Number of bytes written.
    pub bytes: u64,
    /// Final destination state.
    pub destination_state: DestinationState,
    /// Destination roots that were fully committed.
    pub committed_roots: Vec<String>,
    /// Non-fatal warnings raised while streaming.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub warnings: Vec<TransferWarning>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum TransferOutcome {
    Snapshot(TransferComplete),
    Unconfirmed(TransferUnconfirmed),
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferUnconfirmed {}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferResult {
    pub outcome: TransferOutcome,
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::id_tlv::value::{decode, encode};

    fn import_open(destination_symlink_mode: Option<TransferDestinationSymlinkMode>) -> ImportOpen {
        ImportOpen {
            transfer_id: "transfer".into(),
            destination: "/destination".into(),
            mode: TransferMode::Auto,
            overwrite: TransferOverwrite::Merge,
            create_parent: false,
            roots: vec![Root {
                name: "source".into(),
                kind: RootKind::File,
                source_path: None,
            }],
            source_endpoint_id: "source/instance".into(),
            compression: TransferCompression::None,
            destination_symlink_mode,
        }
    }

    #[test]
    fn destination_symlink_mode_is_an_optional_minor_one_field() {
        let old_minor = encode(
            &import_open(Some(TransferDestinationSymlinkMode::Follow)),
            0,
        )
        .unwrap();
        let old_decoded: ImportOpen = decode(&old_minor, 0).unwrap();
        assert_eq!(old_decoded.destination_symlink_mode, None);

        let current_minor = encode(
            &import_open(Some(TransferDestinationSymlinkMode::Follow)),
            1,
        )
        .unwrap();
        let current_decoded: ImportOpen = decode(&current_minor, 1).unwrap();
        assert_eq!(
            current_decoded.destination_symlink_mode,
            Some(TransferDestinationSymlinkMode::Follow)
        );
    }
}
