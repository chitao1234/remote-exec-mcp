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
}

/// Roots returned by an export.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Roots {
    /// Source endpoint identity.
    pub source_endpoint_id: String,
    /// Source roots.
    pub roots: Vec<Root>,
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
    /// Source roots.
    pub roots: Vec<Root>,
    /// Source endpoint identity.
    pub source_endpoint_id: String,
}

/// Compression chosen for a transfer.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TransferCompression {
    /// No compression.
    None,
    /// Zstandard.
    Zstd,
}

/// Destination acceptance.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferAccept {
    /// Resolved destination interpretation.
    pub destination_mode: TransferMode,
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
    /// Size in bytes.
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
    /// The destination did not exist.
    Created,
    /// Entries were merged into an existing destination.
    Merged,
    /// The destination roots were replaced.
    Replaced,
    /// The transfer failed after writing something.
    Partial,
}

/// Transfer completion summary.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferComplete {
    /// Number of entries written.
    pub entries: u64,
    /// Number of bytes written.
    pub bytes: u64,
    /// Final destination state.
    pub destination_state: DestinationState,
}
