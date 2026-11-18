use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::wire;

mod warnings;
pub use warnings::WarningAccumulator;

/// Transfer relays preserve the endpoint's classification, including new codes.
pub fn error_from_wire(wire: &crate::wire_contract::Error) -> crate::error::Error {
    let mut error = crate::error::Error::from_wire(wire);
    if let Ok(kind) = serde_json::from_value(serde_json::Value::String(wire.kind.clone())) {
        error.kind = kind;
    }
    error
}

/// Attach an authoritative destination snapshot without replacing the cause.
pub fn with_partial(
    mut error: crate::error::Error,
    partial: &crate::wire_contract::TransferComplete,
) -> crate::error::Error {
    use crate::id_tlv::extensions::ExtensionValue;
    error.details.insert(
        "partial",
        ExtensionValue::from_json(&serde_json::json!(partial))
            .expect("typed transfer partial fits binary error context"),
    );
    // Public compatibility aliases are formed once by the error adapter later.
    error.details.insert(
        "destination_state",
        ExtensionValue::from_json(&serde_json::json!(partial.destination_state)).unwrap(),
    );
    error.details.insert(
        "committed_paths",
        ExtensionValue::from_json(&serde_json::json!(partial.committed_roots)).unwrap(),
    );
    error
        .details
        .insert("bytes_copied", ExtensionValue::uint(partial.bytes));
    error
        .details
        .insert("files_copied", ExtensionValue::uint(partial.files));
    error.details.insert(
        "directories_copied",
        ExtensionValue::uint(partial.directories),
    );
    error
}

pub const DEFAULT_TRANSFER_MAX_ARCHIVE_BYTES: u64 = 512 * 1024 * 1024;
pub const DEFAULT_TRANSFER_MAX_ENTRY_BYTES: u64 = 512 * 1024 * 1024;
pub const DEFAULT_TRANSFER_MAX_ENTRIES: u64 = 1_000_000;
pub const DEFAULT_TRANSFER_MAX_PATH_BYTES: u64 = 32_768;
/// Each compressed RawData message represents at most one exporter chunk.
pub const TRANSFER_CHUNK_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(default)]
pub struct TransferLimits {
    pub max_archive_bytes: u64,
    pub max_entry_bytes: u64,
    pub max_entries: u64,
    pub max_path_bytes: u64,
}

impl Default for TransferLimits {
    fn default() -> Self {
        Self {
            max_archive_bytes: DEFAULT_TRANSFER_MAX_ARCHIVE_BYTES,
            max_entry_bytes: DEFAULT_TRANSFER_MAX_ENTRY_BYTES,
            max_entries: DEFAULT_TRANSFER_MAX_ENTRIES,
            max_path_bytes: DEFAULT_TRANSFER_MAX_PATH_BYTES,
        }
    }
}

impl TransferLimits {
    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.max_entries > 0,
            "transfer_limits.max_entries must be greater than zero"
        );
        anyhow::ensure!(
            self.max_path_bytes > 0,
            "transfer_limits.max_path_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.max_archive_bytes > 0,
            "transfer_limits.max_archive_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.max_entry_bytes > 0,
            "transfer_limits.max_entry_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.max_entry_bytes <= self.max_archive_bytes,
            "transfer_limits.max_entry_bytes must be less than or equal to transfer_limits.max_archive_bytes"
        );
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum TransferSourceType {
    File,
    Directory,
    Multiple,
}

wire::wire_value_mappings!(TransferSourceType {
    File => "file",
    Directory => "directory",
    Multiple => "multiple",
});

pub use crate::wire_contract::{TransferOverwrite, TransferSymlinkMode};

pub use crate::wire_contract::TransferCompression;

wire::wire_value_mappings!(TransferCompression {
    None => "none",
    Zstd => "zstd",
});

wire::wire_value_mappings!(TransferOverwrite {
    Fail => "fail",
    Merge => "merge",
    Replace => "replace",
});

wire::wire_value_mappings!(TransferSymlinkMode {
    Preserve => "preserve",
    Follow => "follow",
    Skip => "skip",
});

impl TransferCompression {
    pub fn is_none(&self) -> bool {
        matches!(self, Self::None)
    }
}
