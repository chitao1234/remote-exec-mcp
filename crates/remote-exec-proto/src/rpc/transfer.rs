use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::rpc::WarningCode;

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct TransferWarning {
    code: String,
    pub message: String,
}

impl TransferWarning {
    pub fn wire_code(&self) -> &str {
        &self.code
    }

    pub fn from_wire(code: impl Into<String>, message: impl Into<String>) -> Self {
        Self {
            code: code.into(),
            message: message.into(),
        }
    }

    pub fn skipped_unsupported_entry(path: impl std::fmt::Display) -> Self {
        Self {
            code: WarningCode::TransferSkippedUnsupportedEntry
                .wire_value()
                .to_string(),
            message: format!("Skipped unsupported transfer source entry `{path}`."),
        }
    }

    pub fn skipped_symlink(path: impl std::fmt::Display) -> Self {
        Self {
            code: WarningCode::TransferSkippedSymlink.wire_value().to_string(),
            message: format!("Skipped symlink transfer source entry `{path}`."),
        }
    }
}
