use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::wire;

/// A transfer operation failure keeps its cause separate from destination and
/// broker cleanup outcomes.
#[derive(Debug, Clone, PartialEq)]
pub struct TransferFailure {
    pub cause: crate::error::Error,
    pub destination: crate::wire_contract::TransferOutcome,
    /// Local failure while obtaining the destination result.
    pub cleanup_error: Option<crate::error::Error>,
}

#[derive(Debug)]
pub enum TransferReply {
    Error(crate::error::Error),
    Failure(TransferFailure),
}

impl TransferReply {
    pub fn decode(body: &[u8], minor: u16) -> Result<Self, crate::id_tlv::value::CodecError> {
        use crate::generated::messages::message;
        crate::message_codec::decode::<message::Error>(body, minor).map(Self::from_error_reply)
    }

    pub fn from_error_reply(reply: crate::wire_contract::ErrorReply) -> Self {
        let cause = crate::error::Error::from_wire(&reply);
        match reply.transfer_result {
            Some(result) => Self::Failure(TransferFailure {
                cause,
                destination: result.outcome,
                cleanup_error: None,
            }),
            None => Self::Error(cause),
        }
    }

    pub fn into_cause(self) -> crate::error::Error {
        match self {
            Self::Error(cause) => cause,
            Self::Failure(failure) => failure.cause,
        }
    }
}

impl TransferFailure {
    pub fn with_snapshot(
        cause: crate::error::Error,
        snapshot: crate::wire_contract::TransferComplete,
    ) -> Self {
        Self {
            cause,
            destination: crate::wire_contract::TransferOutcome::Snapshot(snapshot),
            cleanup_error: None,
        }
    }

    pub fn unconfirmed(
        cause: crate::error::Error,
        cleanup_error: Option<crate::error::Error>,
    ) -> Self {
        Self {
            cause,
            destination: crate::wire_contract::TransferOutcome::Unconfirmed(
                crate::wire_contract::TransferUnconfirmed {},
            ),
            cleanup_error,
        }
    }

    pub fn into_error_reply(self) -> crate::wire_contract::ErrorReply {
        let mut reply: crate::wire_contract::ErrorReply = self.cause.into();
        reply.transfer_result = Some(crate::wire_contract::TransferResult {
            outcome: self.destination,
        });
        reply
    }
}

impl std::fmt::Display for TransferFailure {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        self.cause.fmt(formatter)
    }
}

impl std::error::Error for TransferFailure {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        Some(&self.cause)
    }
}

mod warnings;
pub use warnings::WarningAccumulator;

pub const DEFAULT_TRANSFER_MAX_ARCHIVE_BYTES: u64 = 512 * 1024 * 1024;
pub const DEFAULT_TRANSFER_MAX_ENTRY_BYTES: u64 = 512 * 1024 * 1024;
pub const DEFAULT_TRANSFER_MAX_ENTRIES: u64 = 1_000_000;
pub const DEFAULT_TRANSFER_MAX_PATH_BYTES: u64 = 32_768;
/// Each compressed RawData message represents at most one exporter chunk.
pub const TRANSFER_CHUNK_BYTES: usize = 256 * 1024;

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

pub use crate::wire_contract::{
    TransferDestinationSymlinkMode, TransferOverwrite, TransferSymlinkMode,
};

/// First compatible protocol minor carrying destination symlink behavior.
pub const TRANSFER_DESTINATION_SYMLINK_MODE_MINOR: u16 = 1;

pub use crate::wire_contract::TransferCompression;

impl TransferCompression {
    pub fn is_none(&self) -> bool {
        matches!(self, Self::None)
    }
}
