mod stream;

use remote_exec_proto::public::{
    TransferDestinationMode, TransferEndpoint, TransferFilesInput, TransferFilesResult,
};
use remote_exec_proto::transfer::{
    TransferDestinationSymlinkMode, TransferOverwrite, TransferSourceType, TransferSymlinkMode,
};

use crate::mcp_server::ToolCallOutput;

#[derive(Clone)]
pub(super) struct TransferPlanRequest {
    pub(super) sources: Vec<TransferEndpoint>,
    pub(super) requested_destination: TransferEndpoint,
    pub(super) overwrite: TransferOverwrite,
    pub(super) destination_mode: TransferDestinationMode,
    pub(super) exclude: Vec<String>,
    pub(super) symlink_mode: TransferSymlinkMode,
    pub(super) destination_symlink_mode: TransferDestinationSymlinkMode,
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
            destination_symlink_mode: input.destination_symlink_mode,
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
    let request = TransferPlanRequest::from_input(input)?;
    crate::request_context::set_current_targets(request.input_targets());

    let cancel = tokio_util::sync::CancellationToken::new();
    let _interest = cancel.clone().drop_guard();
    let owner_state = state.owned_worker_state();
    let owner_request = request.clone();
    let outcome = state
        .run_owned_work(async move {
            let _transfer = owner_state.begin_non_resumable_operation();
            stream::execute_stream_transfer(&owner_state, &owner_request, cancel).await
        })
        .await;
    if let Err(error) = &outcome {
        tracing::warn!(
            sources = ?request.sources,
            destination = %request.requested_destination.path,
            destination_target = %request.requested_destination.target,
            error = %format_args!("{error:#}"),
            "transfer request failed"
        );
    }
    let outcome = outcome?;
    let result = TransferFilesResult {
        source: (request.sources.len() == 1).then(|| request.sources[0].clone()),
        sources: request.sources.clone(),
        destination: request.requested_destination.clone(),
        resolved_destination: TransferEndpoint {
            target: request.requested_destination.target.clone(),
            path: outcome.accept.resolved_destination,
        },
        destination_mode: request.destination_mode,
        resolved_destination_mode: match outcome.accept.destination_mode {
            remote_exec_proto::wire_contract::TransferMode::Auto => TransferDestinationMode::Auto,
            remote_exec_proto::wire_contract::TransferMode::Exact => TransferDestinationMode::Exact,
            remote_exec_proto::wire_contract::TransferMode::IntoDirectory => {
                TransferDestinationMode::IntoDirectory
            }
        },
        destination_state: outcome.complete.destination_state,
        committed_paths: outcome.complete.committed_roots,
        symlink_mode: request.symlink_mode,
        destination_symlink_mode: request.destination_symlink_mode,
        source_type: outcome.source_type,
        bytes_copied: outcome.complete.bytes,
        files_copied: outcome.complete.files,
        directories_copied: outcome.complete.directories,
        replaced: outcome.complete.destination_state
            == remote_exec_proto::wire_contract::DestinationState::Replaced,
        warnings: outcome
            .complete
            .warnings
            .into_iter()
            .map(|warning| {
                remote_exec_proto::rpc::TransferWarning::from_wire(warning.code, warning.message)
            })
            .collect(),
    };

    tracing::info!(
        tool = "transfer_files",
        source_count = result.sources.len(),
        destination_target = %result.resolved_destination.target,
        destination_path = %result.resolved_destination.path,
        "transfer completed"
    );
    ToolCallOutput::text_result(
        format_transfer_text(&result),
        result,
        !state.disable_structured_content,
    )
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

    let state = match result.destination_state {
        remote_exec_proto::wire_contract::DestinationState::Unchanged => "unchanged",
        remote_exec_proto::wire_contract::DestinationState::Created => "created",
        remote_exec_proto::wire_contract::DestinationState::Merged => "merged",
        remote_exec_proto::wire_contract::DestinationState::Replaced => "replaced",
        remote_exec_proto::wire_contract::DestinationState::Partial => "partial",
    };
    let mode = match result.resolved_destination_mode {
        TransferDestinationMode::Auto => "auto",
        TransferDestinationMode::Exact => "exact",
        TransferDestinationMode::IntoDirectory => "into_directory",
    };
    let destination_symlink_mode = match result.destination_symlink_mode {
        remote_exec_proto::transfer::TransferDestinationSymlinkMode::Follow => "follow",
        remote_exec_proto::transfer::TransferDestinationSymlinkMode::Replace => "replace",
    };
    let summary = format!(
        "Transfer complete.\nSource: {source_summary}\nDestination: `{}` on `{}`\nDestination state: {state}\nResolved destination mode: {mode}\nDestination symlink mode: {destination_symlink_mode}\nCommitted paths: {}\nFiles copied: {}\nDirectories copied: {}\nBytes copied: {}",
        result.resolved_destination.path,
        result.resolved_destination.target,
        result.committed_paths.join(", "),
        result.files_copied,
        result.directories_copied,
        result.bytes_copied,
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
