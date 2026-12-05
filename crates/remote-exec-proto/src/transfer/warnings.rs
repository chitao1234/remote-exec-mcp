use crate::rpc::WarningCode;
use crate::wire_contract::TransferWarning;

const MAX_WARNINGS: usize = 256;
const MESSAGE_BUDGET: usize = 64 * 1024;
const OMITTED: &str = WarningCode::TransferWarningsOmitted.wire_value();

/// Keep diagnostics small enough to publish the filesystem outcome. This is
/// local result formatting, not a negotiated transfer limit.
#[derive(Default)]
pub struct WarningAccumulator {
    warnings: Vec<TransferWarning>,
    bytes: usize,
    omitted: u64,
}

impl WarningAccumulator {
    pub fn push(&mut self, warning: TransferWarning) {
        if warning.code == OMITTED {
            let count = warning
                .message
                .split_whitespace()
                .nth(1)
                .and_then(|value| value.parse::<u64>().ok())
                .unwrap_or(1);
            self.omitted = self.omitted.saturating_add(count);
            return;
        }
        let bytes = warning.code.len().saturating_add(warning.message.len());
        if self.warnings.len() < MAX_WARNINGS && bytes <= MESSAGE_BUDGET.saturating_sub(self.bytes)
        {
            self.bytes += bytes;
            self.warnings.push(warning);
        } else {
            self.omitted = self.omitted.saturating_add(1);
        }
    }

    pub fn extend(&mut self, warnings: impl IntoIterator<Item = TransferWarning>) {
        for warning in warnings {
            self.push(warning);
        }
    }

    pub fn finish(mut self) -> Vec<TransferWarning> {
        if self.omitted != 0 {
            self.warnings.push(TransferWarning {
                code: OMITTED.into(),
                message: format!("Omitted {} additional transfer warnings.", self.omitted),
            });
        }
        self.warnings
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn diagnostics_remain_publishable_and_merged_omissions_are_counted() {
        let mut source = WarningAccumulator::default();
        for _ in 0..10_000 {
            source.push(TransferWarning {
                code: "skipped".into(),
                message: "\\\"".repeat(4096),
            });
        }
        let mut combined = WarningAccumulator::default();
        combined.extend(source.finish());
        combined.push(TransferWarning {
            code: "skipped".into(),
            message: "destination".into(),
        });
        let warnings = combined.finish();
        assert_eq!(
            warnings.last().unwrap().message,
            "Omitted 9993 additional transfer warnings."
        );
        assert_eq!(
            warnings
                .iter()
                .filter(|warning| warning.code == OMITTED)
                .count(),
            1
        );
        assert!(serde_json::to_vec(&warnings).unwrap().len() < 512 * 1024);
    }
}
