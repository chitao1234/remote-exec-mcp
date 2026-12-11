use std::env;
use std::ffi::OsString;
use std::io::{self, Read, Write};
use std::path::PathBuf;
use std::process::ExitCode;
use std::sync::Arc;

use remote_exec_host::{
    HostPortForwardLimits, HostRuntimeConfig, ProcessEnvironment, PtyMode, YieldTimeConfig,
    build_runtime_state,
    patch::{MAX_PATCH_INPUT_BYTES, PatchApplyFailure},
};
use remote_exec_proto::rpc::PatchApplyRequest;
use remote_exec_proto::transfer::TransferLimits;

const HELP: &str = "\
Apply a Codex-style patch read from standard input.

Usage: apply_patch [OPTIONS]

Options:
  -h, --help              Print this help text
      --help-file <PATH>  With --help, print help text from PATH instead
";

#[tokio::main]
async fn main() -> ExitCode {
    match run(env::args_os().skip(1).collect()).await {
        Ok(()) => ExitCode::SUCCESS,
        Err(CliError::Failure(error)) => {
            let _ = writeln!(io::stderr(), "apply_patch: {error}");
            ExitCode::FAILURE
        }
        Err(CliError::PartialFailure(failure)) => {
            print_partial_success(&failure.updated_paths);
            let _ = writeln!(io::stderr(), "apply_patch: {}", failure.error.message);
            ExitCode::FAILURE
        }
    }
}

#[derive(Debug)]
enum CliError {
    Failure(anyhow::Error),
    PartialFailure(PatchApplyFailure),
}

impl From<anyhow::Error> for CliError {
    fn from(error: anyhow::Error) -> Self {
        Self::Failure(error)
    }
}

async fn run(args: Vec<OsString>) -> Result<(), CliError> {
    if let Some(help_path) = parse_help_request(&args)? {
        let help = match help_path {
            Some(path) => std::fs::read_to_string(&path).map_err(|error| {
                anyhow::anyhow!("reading help file `{}`: {error}", path.display())
            })?,
            None => HELP.to_string(),
        };
        print!("{help}");
        return Ok(());
    }

    let mut patch = Vec::new();
    io::stdin()
        .take(MAX_PATCH_INPUT_BYTES as u64 + 1)
        .read_to_end(&mut patch)
        .map_err(|error| anyhow::anyhow!("reading patch from standard input: {error}"))?;
    if patch.len() > MAX_PATCH_INPUT_BYTES {
        return Err(
            anyhow::anyhow!("patch input exceeds the {MAX_PATCH_INPUT_BYTES}-byte limit").into(),
        );
    }
    let patch = String::from_utf8(patch)
        .map_err(|error| anyhow::anyhow!("decoding patch from standard input: {error}"))?;

    let workdir = env::current_dir().map_err(anyhow::Error::from)?;
    let state = Arc::new(build_runtime_state(local_config(workdir))?);
    let response = remote_exec_host::patch::apply_patch_local_detailed(
        state,
        PatchApplyRequest {
            patch,
            workdir: None,
            encoding: None,
        },
    )
    .await
    .map_err(|failure| {
        if failure.updated_paths.is_empty() {
            CliError::Failure(anyhow::anyhow!(failure.error.message))
        } else {
            CliError::PartialFailure(failure)
        }
    })?;
    print!("{}", response.output);
    Ok(())
}

fn print_partial_success(updated_paths: &[String]) {
    print!(
        "Partial success. Updated the following files:\n{}\n",
        updated_paths.join("\n")
    );
}

fn parse_help_request(args: &[OsString]) -> anyhow::Result<Option<Option<PathBuf>>> {
    match args {
        [] => Ok(None),
        [arg] if arg == "--help" || arg == "-h" => Ok(Some(None)),
        [help, flag, path]
            if is_help_argument(help) && flag == "--help-file"
                || is_help_argument(path) && help == "--help-file" =>
        {
            let help_path = if is_help_argument(help) { path } else { flag };
            Ok(Some(Some(PathBuf::from(help_path))))
        }
        [help, flag] if is_help_argument(help) && is_help_file_argument(flag) => {
            Ok(Some(Some(inline_help_file_path(flag)?)))
        }
        [flag, help] if is_help_file_argument(flag) && is_help_argument(help) => {
            Ok(Some(Some(inline_help_file_path(flag)?)))
        }
        [flag, _path] if flag == "--help-file" => Ok(None),
        [flag] if is_help_file_argument(flag) => Ok(None),
        [arg] if arg == "--help-file" => anyhow::bail!("--help-file requires a path"),
        _ => anyhow::bail!("unexpected argument; run `apply_patch --help` for usage"),
    }
}

fn is_help_argument(arg: &OsString) -> bool {
    arg == "--help" || arg == "-h"
}

fn is_help_file_argument(arg: &OsString) -> bool {
    arg.to_string_lossy().starts_with("--help-file=")
}

fn inline_help_file_path(arg: &OsString) -> anyhow::Result<PathBuf> {
    let value = arg.to_string_lossy();
    let Some(path) = value.strip_prefix("--help-file=") else {
        unreachable!("prefix was checked before parsing the path");
    };
    if path.is_empty() {
        anyhow::bail!("--help-file requires a path");
    }
    Ok(PathBuf::from(path))
}

fn local_config(default_workdir: PathBuf) -> HostRuntimeConfig {
    HostRuntimeConfig {
        target: "local".to_string(),
        daemon_id: "local".to_string(),
        default_workdir,
        windows_posix_root: None,
        sandbox: None,
        enable_transfer_compression: false,
        transfer_limits: TransferLimits::default(),
        max_open_sessions: remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
        allow_login_shell: false,
        allow_exec: false,
        allow_apply_patch: true,
        pty: PtyMode::None,
        default_shell: None,
        yield_time: YieldTimeConfig::default(),
        exec_replay: Default::default(),
        port_forward_limits: HostPortForwardLimits::default(),
        experimental_apply_patch_target_encoding_autodetect: false,
        process_environment: ProcessEnvironment::capture_current(),
    }
}
