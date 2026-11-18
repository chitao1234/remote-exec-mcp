mod engine;
mod matcher;
pub mod parser;
mod verify;

use std::path::Path;
use std::sync::Arc;

use tokio::io::AsyncWriteExt;

use remote_exec_proto::rpc::{PatchApplyRequest, PatchApplyResponse, RpcErrorCode};

use crate::{
    AppState, HostRpcError,
    error::{PatchError, logged_bad_request},
    path_authority::{PathAuthority, PathAuthorizationCache},
};

const LF: &str = "\n";
const CRLF: &str = "\r\n";

pub const MAX_PATCH_INPUT_BYTES: usize = 4 * 1024 * 1024;
const MAX_PATCH_FILE_BYTES: u64 = 16 * 1024 * 1024;

#[derive(Debug)]
pub struct PatchApplyFailure {
    pub error: HostRpcError,
    pub updated_paths: Vec<String>,
}

pub async fn apply_patch_local(
    state: Arc<AppState>,
    req: PatchApplyRequest,
) -> Result<PatchApplyResponse, HostRpcError> {
    apply_patch_local_detailed(state, req)
        .await
        .map_err(|failure| {
            if failure.updated_paths.is_empty() {
                return failure.error;
            }
            let mut error = failure
                .error
                .with_details(serde_json::json!({"updated_paths": failure.updated_paths}));
            error
                .message
                .push_str("\nPartial success. Updated the following files:\n");
            error.message.push_str(&failure.updated_paths.join("\n"));
            error
        })
}

pub async fn apply_patch_local_detailed(
    state: Arc<AppState>,
    req: PatchApplyRequest,
) -> Result<PatchApplyResponse, PatchApplyFailure> {
    if !state.config.allow_apply_patch {
        return Err(PatchApplyFailure::without_updates(logged_bad_request(
            RpcErrorCode::PatchDisabled,
            "apply_patch is disabled by daemon config",
        )));
    }
    if req.patch.len() > MAX_PATCH_INPUT_BYTES {
        return Err(PatchApplyFailure::without_updates(
            PatchError::limit_exceeded(format!(
                "patch input exceeds the {MAX_PATCH_INPUT_BYTES}-byte limit"
            ))
            .into(),
        ));
    }
    tracing::info!(
        target = %state.config.target,
        patch_len = req.patch.len(),
        has_workdir = req.workdir.is_some(),
        "patch_apply received"
    );
    let parsed = parser::parse_patch(&req.patch)
        .map_err(|err| logged_bad_request(RpcErrorCode::PatchFailed, err.to_string()))
        .map_err(PatchApplyFailure::without_updates)?;
    let resolved_cwd = crate::exec::resolve_workdir_for_operation(&state, req.workdir.as_deref())
        .map_err(crate::exec::internal_error)
        .map_err(PatchApplyFailure::without_updates)?;
    let cwd = resolved_cwd.into_path_buf();
    let summary = execute_actions(&state, &cwd, parsed.actions)
        .await
        .map_err(|failure| PatchApplyFailure {
            error: failure.error.into(),
            updated_paths: failure.updated_paths,
        })?;
    tracing::info!(
        target = %state.config.target,
        updated_paths = summary.len(),
        "patch_apply completed"
    );

    Ok(PatchApplyResponse {
        output: format!(
            "Success. Updated the following files:\n{}\n",
            summary.join("\n")
        ),
        daemon_instance_id: Some(state.daemon_instance_id.clone()),
        updated_paths: summary,
        environment_id: parsed.environment_id,
    })
}

impl PatchApplyFailure {
    fn without_updates(error: HostRpcError) -> Self {
        Self {
            error,
            updated_paths: Vec::new(),
        }
    }
}

#[derive(Debug)]
struct ExecuteActionsFailure {
    error: PatchError,
    updated_paths: Vec<String>,
}

async fn execute_actions(
    state: &Arc<AppState>,
    cwd: &Path,
    actions: Vec<parser::PatchAction>,
) -> Result<Vec<String>, ExecuteActionsFailure> {
    let mut summary = Vec::with_capacity(actions.len());
    let mut auth_cache = PathAuthorizationCache::default();

    for action in actions {
        let description = action_description(&action);
        let result = execute_action(state, cwd, &mut auth_cache, action).await;

        match result {
            Ok(updated_path) => summary.push(updated_path),
            Err(error) => {
                return Err(ExecuteActionsFailure {
                    error: error.with_context(format!("failed to {description}")),
                    updated_paths: summary,
                });
            }
        }
    }

    Ok(summary)
}

fn action_description(action: &parser::PatchAction) -> String {
    match action {
        parser::PatchAction::Add { path, .. } => format!("add `{}`", path.display()),
        parser::PatchAction::Delete { path } => format!("delete `{}`", path.display()),
        parser::PatchAction::Update {
            path,
            move_to: Some(destination),
            ..
        } => format!("move `{}` to `{}`", path.display(), destination.display()),
        parser::PatchAction::Update { path, .. } => format!("update `{}`", path.display()),
    }
}

async fn execute_action(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    action: parser::PatchAction,
) -> Result<String, PatchError> {
    match action {
        parser::PatchAction::Add { path, lines } => {
            add_file(state, cwd, auth_cache, path, lines).await
        }
        parser::PatchAction::Delete { path } => delete_file(state, cwd, auth_cache, path).await,
        parser::PatchAction::Update {
            path,
            move_to,
            hunks,
        } => update_file(state, cwd, auth_cache, path, move_to, hunks).await,
    }
}

async fn add_file(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    path: std::path::PathBuf,
    lines: Vec<String>,
) -> Result<String, PatchError> {
    let authority = PathAuthority::for_state(state);
    let resolved_path = verify::resolve_patch_path(&authority, auth_cache, cwd, &path)?;
    let path = resolved_path.path();
    let summary_path = verify::display_relative(cwd, path);
    let text = ensure_trailing_newline(lines.join("\n"), LF);
    let content = match authority.stat(&resolved_path).await {
        Ok(metadata) if metadata.is_file() => {
            let existing = read_patch_text(state, &authority, &resolved_path).await?;
            existing.encode(&text)?
        }
        Ok(_) => {
            return Err(PatchError::failed(format!(
                "`{summary_path}` is not a file"
            )));
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => text.into_bytes(),
        Err(error) => return Err(error.into()),
    };

    write_patch_file(&authority, &resolved_path, true, &content).await?;
    Ok(format!("A {summary_path}"))
}

async fn delete_file(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    path: std::path::PathBuf,
) -> Result<String, PatchError> {
    let authority = PathAuthority::for_state(state);
    let resolved_path = verify::resolve_patch_path(&authority, auth_cache, cwd, &path)?;
    let path = resolved_path.path();
    let summary_path = verify::display_relative(cwd, path);
    authority.remove(&resolved_path).await?;
    Ok(format!("D {summary_path}"))
}

async fn update_file(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    path: std::path::PathBuf,
    move_to: Option<std::path::PathBuf>,
    hunks: Vec<parser::UpdateChunk>,
) -> Result<String, PatchError> {
    let authority = PathAuthority::for_state(state);
    let resolved_source_path = verify::resolve_patch_path(&authority, auth_cache, cwd, &path)?;
    let source_path = resolved_source_path.path().to_path_buf();
    let current = read_patch_text(state, &authority, &resolved_source_path).await?;
    let line_ending = detect_line_ending(&current.text);
    let text = ensure_trailing_newline(
        engine::apply_hunks(&current.text, &hunks, line_ending)?,
        line_ending,
    );
    let content = current.encode(&text)?;

    let resolved_destination_path = match move_to.as_ref() {
        Some(destination) => verify::resolve_patch_path(&authority, auth_cache, cwd, destination)?,
        None => resolved_source_path.clone(),
    };
    let destination_path = resolved_destination_path.path().to_path_buf();
    let remove_source =
        move_to.is_some() && !crate::path_compare::path_eq(&source_path, &destination_path);
    let summary_path = verify::display_relative(cwd, &destination_path);

    if !remove_source {
        write_patch_file(&authority, &resolved_destination_path, false, &content).await?;
        return Ok(format!("M {summary_path}"));
    }

    if content == current.encode(&current.text)? {
        authority
            .rename(&resolved_source_path, &resolved_destination_path)
            .await?;
        return Ok(format!("M {summary_path}"));
    }

    write_patch_file(&authority, &resolved_destination_path, true, &content).await?;
    authority.remove(&resolved_source_path).await?;
    Ok(format!("M {summary_path}"))
}

async fn read_patch_text(
    state: &Arc<AppState>,
    authority: &PathAuthority<'_>,
    path: &crate::host_path::ResolvedHostPath,
) -> Result<crate::text_file::TextFile, PatchError> {
    let mut file = authority.open_read(path).await?;
    enforce_patch_file_bytes(path.path(), file.metadata().await?.len())?;
    let bytes = crate::bounded_read::read_up_to(&mut file, MAX_PATCH_FILE_BYTES + 1).await?;
    enforce_patch_file_bytes(path.path(), bytes.len() as u64)?;
    Ok(crate::text_file::TextFile::from_bytes(
        bytes,
        state
            .config
            .experimental_apply_patch_target_encoding_autodetect,
    )?)
}

async fn write_patch_file(
    authority: &PathAuthority<'_>,
    path: &crate::host_path::ResolvedHostPath,
    create_parent: bool,
    content: &[u8],
) -> Result<(), PatchError> {
    // Reject the final encoded bytes before opening a target for truncation.
    enforce_patch_file_bytes(path.path(), content.len() as u64)?;
    let mut file = authority.open_write(path, create_parent).await?;
    file.write_all(content).await?;
    file.flush().await?;
    Ok(())
}

fn enforce_patch_file_bytes(path: &Path, bytes: u64) -> Result<(), PatchError> {
    if bytes > MAX_PATCH_FILE_BYTES {
        return Err(PatchError::limit_exceeded(format!(
            "patch file `{}` exceeds the {MAX_PATCH_FILE_BYTES}-byte limit",
            path.display()
        )));
    }
    Ok(())
}

fn detect_line_ending(text: &str) -> &'static str {
    let bytes = text.as_bytes();
    for idx in 0..bytes.len() {
        if bytes[idx] != b'\n' {
            continue;
        }
        return if idx > 0 && bytes[idx - 1] == b'\r' {
            CRLF
        } else {
            LF
        };
    }

    LF
}

pub(super) fn ensure_trailing_newline(mut text: String, line_ending: &str) -> String {
    if !text.ends_with('\n') {
        text.push_str(line_ending);
    }
    text
}
