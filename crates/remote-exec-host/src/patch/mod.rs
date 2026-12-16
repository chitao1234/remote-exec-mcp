mod engine;
mod lines;
mod matcher;
pub mod parser;
mod verify;

use encoding_rs::Encoding;
use std::path::Path;
use std::sync::Arc;

use crate::text_file::{TextEncoding, TextFileError, TextWriter};
use lines::{LineRange, LineSequence};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;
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
            let paths = failure
                .updated_paths
                .into_iter()
                .map(ExtensionValue::string)
                .collect::<Vec<_>>();
            failure.error.with_extension(
                "updated_paths",
                ExtensionValue::array(&paths).expect("patch paths are valid strings"),
            )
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
        .map_err(|err| {
            let reason = err.reason.wire_value();
            tracing::warn!(reason, path = ?err.path, "patch parsing failed");
            let mut error = HostRpcError::new(RpcErrorCode::PatchFailed, "")
                .with_extension("reason", ExtensionValue::string(reason));
            if let Some(path) = err.path {
                error =
                    error.with_extension("path", ExtensionValue::string(path.to_string_lossy()));
            }
            error
        })
        .map_err(PatchApplyFailure::without_updates)?;
    let explicit_encoding = crate::file::requested_text_encoding(req.encoding.as_deref())
        .map_err(HostRpcError::from)
        .map_err(PatchApplyFailure::without_updates)?;
    let resolved_cwd = crate::exec::resolve_workdir_for_operation(&state, req.workdir.as_deref())
        .map_err(crate::exec::internal_error)
        .map_err(PatchApplyFailure::without_updates)?;
    let cwd = resolved_cwd.into_path_buf();
    let summary = execute_actions(&state, &cwd, parsed.actions, explicit_encoding)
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
    actions: Vec<parser::PatchAction<'_>>,
    explicit_encoding: Option<&'static Encoding>,
) -> Result<Vec<String>, ExecuteActionsFailure> {
    let mut summary = Vec::with_capacity(actions.len());
    let mut auth_cache = PathAuthorizationCache::default();

    for action in actions {
        let description = action_description(&action);
        let result = execute_action(state, cwd, &mut auth_cache, action, explicit_encoding).await;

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

fn action_description(action: &parser::PatchAction<'_>) -> String {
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
    action: parser::PatchAction<'_>,
    explicit_encoding: Option<&'static Encoding>,
) -> Result<String, PatchError> {
    match action {
        parser::PatchAction::Add { path, lines } => {
            add_file(state, cwd, auth_cache, path, lines, explicit_encoding).await
        }
        parser::PatchAction::Delete { path } => delete_file(state, cwd, auth_cache, path).await,
        parser::PatchAction::Update {
            path,
            move_to,
            hunks,
        } => {
            update_file(
                state,
                cwd,
                auth_cache,
                path,
                move_to,
                hunks,
                explicit_encoding,
            )
            .await
        }
    }
}

async fn add_file(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    path: std::path::PathBuf,
    lines: LineRange<'_>,
    explicit_encoding: Option<&'static Encoding>,
) -> Result<String, PatchError> {
    let authority = PathAuthority::for_state(state);
    let resolved_path = verify::resolve_patch_path(&authority, auth_cache, cwd, &path)?;
    let path = resolved_path.path();
    let summary_path = verify::display_relative(cwd, path);
    let encoding = if let Some(encoding) = explicit_encoding {
        TextEncoding::from_encoding(encoding)
    } else {
        match authority.stat(&resolved_path).await {
            Ok(metadata) if metadata.is_file() => {
                if !state
                    .config
                    .experimental_apply_patch_target_encoding_autodetect
                {
                    // Add replaces the contents. Only encoding-preserving writes
                    // need to read or bound the old document.
                    TextEncoding::Utf8
                } else {
                    let mut original = authority.open_read(&resolved_path).await?;
                    crate::text_file::probe_file_encoding(&mut original, None).await?
                }
            }
            Ok(_) => {
                return Err(PatchError::failed(format!(
                    "`{summary_path}` is not a file"
                )));
            }
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => TextEncoding::Utf8,
            Err(error) => return Err(error.into()),
        }
    };
    encoding.validate_new_texts(lines.iter())?;
    write_patch_sequence(
        &authority,
        &resolved_path,
        true,
        &LineSequence::new(lines),
        LF,
        &encoding,
    )
    .await?;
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
    if let Err(error) = authority.remove(&resolved_path).await {
        // Windows can report access denied when the unlink target is a directory.
        let message = if tokio::fs::symlink_metadata(path)
            .await
            .is_ok_and(|metadata| metadata.is_dir())
        {
            format!("`{summary_path}` is not a file")
        } else {
            format!("unable to delete `{summary_path}`: {error}")
        };
        return Err(PatchError::failed(message).with_io(error));
    }
    Ok(format!("D {summary_path}"))
}

async fn update_file(
    state: &Arc<AppState>,
    cwd: &Path,
    auth_cache: &mut PathAuthorizationCache,
    path: std::path::PathBuf,
    move_to: Option<std::path::PathBuf>,
    hunks: Vec<parser::UpdateChunk<'_>>,
    explicit_encoding: Option<&'static Encoding>,
) -> Result<String, PatchError> {
    let authority = PathAuthority::for_state(state);
    let resolved_source_path = verify::resolve_patch_path(&authority, auth_cache, cwd, &path)?;
    let source_path = resolved_source_path.path().to_path_buf();
    let current =
        read_patch_text(state, &authority, &resolved_source_path, explicit_encoding).await?;
    let line_ending = detect_line_ending(&current.text);
    let lines =
        engine::apply_sequence(&current.text, &hunks).map_err(|error| error.at_path(&path))?;
    current
        .encoding
        .validate_new_texts(hunks.iter().flat_map(|hunk| hunk.introduced.iter()))?;

    let resolved_destination_path = match move_to.as_ref() {
        Some(destination) => verify::resolve_patch_path(&authority, auth_cache, cwd, destination)?,
        None => resolved_source_path.clone(),
    };
    let destination_path = resolved_destination_path.path().to_path_buf();
    let remove_source =
        move_to.is_some() && !crate::path_compare::path_eq(&source_path, &destination_path);
    let summary_path = verify::display_relative(cwd, &destination_path);

    if !remove_source {
        write_patch_sequence(
            &authority,
            &resolved_destination_path,
            false,
            &lines,
            line_ending,
            &current.encoding,
        )
        .await?;
        return Ok(format!("M {summary_path}"));
    }

    if lines
        .pieces(line_ending)
        .flat_map(str::bytes)
        .eq(current.text.bytes())
    {
        authority
            .rename(&resolved_source_path, &resolved_destination_path)
            .await?;
        return Ok(format!("M {summary_path}"));
    }

    write_patch_sequence(
        &authority,
        &resolved_destination_path,
        true,
        &lines,
        line_ending,
        &current.encoding,
    )
    .await?;
    authority.remove(&resolved_source_path).await?;
    Ok(format!("M {summary_path}"))
}

async fn read_patch_text(
    state: &Arc<AppState>,
    authority: &PathAuthority<'_>,
    path: &crate::host_path::ResolvedHostPath,
    explicit_encoding: Option<&'static Encoding>,
) -> Result<crate::text_file::TextFile, PatchError> {
    let mut file = authority.open_read(path).await?;
    crate::text_file::TextFile::read_file_with_encoding(
        &mut file,
        state
            .config
            .experimental_apply_patch_target_encoding_autodetect,
        explicit_encoding,
        MAX_PATCH_FILE_BYTES,
    )
    .await
    .map_err(|error| match error {
        TextFileError::TooLarge(_) => PatchError::limit_exceeded(format!(
            "patch file `{}` exceeds the {MAX_PATCH_FILE_BYTES}-byte limit",
            path.path().display()
        )),
        error => error.into(),
    })
}

async fn write_patch_sequence(
    authority: &PathAuthority<'_>,
    path: &crate::host_path::ResolvedHostPath,
    create_parent: bool,
    lines: &LineSequence<'_>,
    ending: &'static str,
    encoding: &TextEncoding,
) -> Result<(), PatchError> {
    if encoding.is_utf8() {
        enforce_patch_file_bytes(path.path(), lines.utf8_len(ending).unwrap_or(u64::MAX))?;
    }
    let file = authority.open_write(path, create_parent).await?;
    let map_error = |error| match error {
        TextFileError::TooLarge(_) => PatchError::limit_exceeded(format!(
            "patch file `{}` exceeds the {MAX_PATCH_FILE_BYTES}-byte limit",
            path.path().display()
        )),
        error => PatchError::from(error),
    };
    // Only introduced text was preflighted. Late retained-source conversion,
    // final encoder flush, byte limits and I/O can fail after this open.
    let mut writer = TextWriter::new(file, encoding, Some(MAX_PATCH_FILE_BYTES))
        .await
        .map_err(map_error)?;
    writer
        .write_pieces(lines.pieces(ending))
        .await
        .map_err(map_error)?;
    writer.finish().await.map_err(map_error)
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
