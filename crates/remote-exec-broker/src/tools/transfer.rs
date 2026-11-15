mod stream;

use remote_exec_proto::public::{
    TransferDestinationMode, TransferEndpoint, TransferFilesInput, TransferFilesResult,
};
use remote_exec_proto::transfer::{TransferOverwrite, TransferSourceType, TransferSymlinkMode};

use crate::mcp_server::ToolCallOutput;

pub(super) struct TransferPlanRequest {
    pub(super) sources: Vec<TransferEndpoint>,
    pub(super) requested_destination: TransferEndpoint,
    pub(super) overwrite: TransferOverwrite,
    pub(super) destination_mode: TransferDestinationMode,
    pub(super) exclude: Vec<String>,
    pub(super) symlink_mode: TransferSymlinkMode,
    pub(super) create_parent: bool,
}

impl TransferPlanRequest {
    fn from_input(input: TransferFilesInput) -> anyhow::Result<Self> {
        let sources = input.resolved_sources()?;
        for source in &sources {
            crate::tools::validate_path(&source.path, "source.path")?;
        }
        crate::tools::validate_path(&input.destination.path, "destination.path")?;
        Ok(Self {
            sources,
            requested_destination: input.destination,
            overwrite: input.overwrite,
            destination_mode: input.destination_mode,
            exclude: input.exclude,
            symlink_mode: input.symlink_mode,
            create_parent: input.create_parent,
        })
    }

    fn input_targets(&self) -> Vec<&str> {
        let mut targets = Vec::with_capacity(self.sources.len() + 1);
        targets.extend(self.sources.iter().map(|source| source.target.as_str()));
        targets.push(self.requested_destination.target.as_str());
        targets
    }
}

pub async fn transfer_files(
    state: &crate::BrokerState,
    input: TransferFilesInput,
) -> anyhow::Result<ToolCallOutput> {
    let _transfer = state.begin_non_resumable_operation();
    let request = TransferPlanRequest::from_input(input)?;
    crate::request_context::set_current_targets(request.input_targets());

    let outcome = stream::execute_stream_transfer(state, &request).await?;
    let result = TransferFilesResult {
        source: (request.sources.len() == 1).then(|| request.sources[0].clone()),
        sources: request.sources.clone(),
        destination: request.requested_destination.clone(),
        resolved_destination: outcome.resolved_destination,
        destination_mode: request.destination_mode,
        symlink_mode: request.symlink_mode,
        source_type: outcome.source_type,
        bytes_copied: outcome.summary.bytes_copied,
        files_copied: outcome.summary.files_copied,
        directories_copied: outcome.summary.directories_copied,
        replaced: outcome.summary.replaced,
        warnings: outcome.summary.warnings,
    };

    tracing::info!(
        tool = "transfer_files",
        source_count = result.sources.len(),
        destination_target = %result.resolved_destination.target,
        destination_path = %result.resolved_destination.path,
        "transfer completed"
    );
    Ok(ToolCallOutput::text_and_structured(
        format_transfer_text(&result),
        serde_json::to_value(result)?,
    ))
}

fn format_transfer_text(result: &TransferFilesResult) -> String {
    let source_summary = match (&result.source, &result.source_type) {
        (Some(source), TransferSourceType::File) => {
            format!("file `{}` on `{}`", source.path, source.target)
        }
        (Some(source), TransferSourceType::Directory) => {
            format!("directory `{}` on `{}`", source.path, source.target)
        }
        _ => format!("{} sources", result.sources.len()),
    };

    let summary = format!(
        "Transfer complete.\nSource: {source_summary}\nDestination: `{}` on `{}`\nFiles copied: {}\nDirectories copied: {}\nBytes copied: {}\nReplaced existing destination: {}",
        result.resolved_destination.path,
        result.resolved_destination.target,
        result.files_copied,
        result.directories_copied,
        result.bytes_copied,
        if result.replaced { "yes" } else { "no" }
    );

    if result.warnings.is_empty() {
        return summary;
    }

    let warning_text = if result.warnings.len() == 1 {
        format!("Warning: {}", result.warnings[0].message)
    } else {
        format!(
            "Warnings:\n{}",
            result
                .warnings
                .iter()
                .map(|warning| format!("- {}", warning.message))
                .collect::<Vec<_>>()
                .join("\n")
        )
    };

    format!("{warning_text}\n\n{summary}")
}
