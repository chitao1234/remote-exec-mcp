use std::collections::BTreeSet;
use std::path::Path;
use std::path::PathBuf;
use std::process::ExitCode;

use anyhow::Context;
use clap::{ArgGroup, Args, Parser, Subcommand, ValueEnum};
use remote_exec_broker::cli::{
    WriteStdinCliInput, build_apply_patch_input, build_edit_input, build_forward_ports_close_input,
    build_forward_ports_list_input, build_forward_ports_open_input, build_read_input,
    build_view_image_input, build_write_input, build_write_stdin_input, emit_response,
    emit_view_image_response, parse_transfer_endpoint, resolve_login_flag, split_transfer_endpoint,
    write_image_output,
};
use remote_exec_broker::{Connection, RemoteExecClient, ToolResponse};
use remote_exec_proto::public::{ForwardPortsInput, ListTargetsInput, TransferDestinationMode};
use remote_exec_proto::transfer::{
    TransferDestinationSymlinkMode, TransferOverwrite, TransferSymlinkMode,
};
use serde::Serialize;

const CLI_AFTER_HELP: &str = "\
Connection modes:
  --broker-config PATH   Load a broker config and call tools in-process.
  --broker-url URL       Connect to a running broker over streamable HTTP.

Admin authentication:
  --broker-url reads REMOTE_EXEC_ADMIN_PASSWORD when a broker password is set.
  If [admin].password is omitted or empty, authentication is disabled.
  A stdio MCP client sends the custom request over its existing session.

Exit codes:
  0 success, 2 usage/input, 3 config, 4 connection/transport, 5 tool error.
  Streaming exec and write-stdin return the remote process exit status.

Examples:
  remote-exec --broker-config configs/broker.example.toml list-targets
  remote-exec --broker-url http://127.0.0.1:8787/mcp admin sessions list
  remote-exec --broker-url http://127.0.0.1:8787/mcp admin targets list
  remote-exec --broker-url http://127.0.0.1:8787/mcp admin forwards list
  remote-exec --broker-url http://127.0.0.1:8787/mcp exec builder-a \"uname -a\"
";

const TRANSFER_AFTER_HELP: &str = "\
Usage with the cp alias: cp [OPTIONS] SOURCE... DESTINATION
Use a path for local, or <target>:<absolute-path> for a configured target.
Use local: explicitly to disambiguate paths that begin with a target name.
Relative local paths are resolved against the CLI working directory.
All sources must be on the same target. Multiple sources require a directory destination.
";

const WRITE_STDIN_AFTER_HELP: &str = "\
Positional forms:
  write-stdin <SESSION_ID> [CHARS]
  write-stdin <TARGET> <SESSION_ID> [CHARS]

Use a full session ID or a unique hexadecimal prefix, with or without `sess_`.
With a hexadecimal target name and no inline input, use `sess_` on the second argument.
Use `sess_` on the first argument when inline input itself looks like a `sess_` reference.
Use --chars-file to read CHARS from a file or `-` instead of passing it inline.
";

const EXIT_SUCCESS: u8 = 0;
const EXIT_USAGE: u8 = 2;
const EXIT_CONFIG: u8 = 3;
const EXIT_CONNECTION: u8 = 4;
const EXIT_TOOL: u8 = 5;

type CliResult<T> = Result<T, CliError>;

#[derive(Debug)]
struct CliError {
    exit_code: u8,
    error: anyhow::Error,
}

impl CliError {
    fn usage(error: anyhow::Error) -> Self {
        Self {
            exit_code: EXIT_USAGE,
            error,
        }
    }

    fn config(error: anyhow::Error) -> Self {
        Self {
            exit_code: EXIT_CONFIG,
            error,
        }
    }

    fn connection(error: anyhow::Error) -> Self {
        Self {
            exit_code: EXIT_CONNECTION,
            error,
        }
    }

    fn tool(error: anyhow::Error) -> Self {
        Self {
            exit_code: EXIT_TOOL,
            error,
        }
    }
}

#[derive(Parser, Debug)]
#[command(name = "remote-exec", version = env!("REMOTE_EXEC_BUILD_VERSION"))]
#[command(
    about = "CLI client for a remote-exec-mcp broker",
    long_about = "Connect to a remote-exec broker over a config or streamable HTTP to call its execution tools.",
    after_help = CLI_AFTER_HELP
)]
struct Cli {
    #[command(flatten)]
    connection: ConnectionArgs,

    #[arg(
        short = 'j',
        long,
        default_value_t = false,
        help = "Print the response object as JSON."
    )]
    json: bool,

    #[command(subcommand)]
    command: Command,
}

#[derive(Args, Debug)]
#[command(group(
    ArgGroup::new("connection")
        .required(true)
        .args(["broker_config", "broker_url"])
))]
struct ConnectionArgs {
    #[arg(
        short = 'c',
        long,
        help = "Load this broker config and call tools in-process."
    )]
    broker_config: Option<PathBuf>,

    #[arg(
        short = 'u',
        long,
        help = "Connect to a running broker over streamable HTTP."
    )]
    broker_url: Option<String>,
}

#[derive(Subcommand, Debug)]
enum Command {
    #[command(
        about = "List configured targets using cached broker metadata.",
        alias = "list_targets",
        visible_aliases = ["list", "ls"]
    )]
    ListTargets,
    #[command(
        name = "exec-command",
        visible_alias = "exec",
        alias = "exec_command",
        about = "Run a command on a configured target machine."
    )]
    Exec(ExecCommandArgs),
    #[command(
        about = "Write to or poll an existing exec session.",
        alias = "write_stdin",
        after_help = WRITE_STDIN_AFTER_HELP
    )]
    WriteStdin(WriteStdinArgs),
    #[command(
        about = "Apply a patch on a configured target machine.",
        alias = "apply_patch"
    )]
    ApplyPatch(ApplyPatchArgs),
    #[command(
        about = "Read an image from a configured target machine.",
        alias = "view_image"
    )]
    ViewImage(ViewImageArgs),
    #[command(
        about = "Transfer files or directory trees between local or configured targets.",
        alias = "transfer_files",
        visible_alias = "cp",
        after_help = TRANSFER_AFTER_HELP
    )]
    TransferFiles(TransferFilesArgs),
    #[command(about = "Read a text file from a configured target machine.")]
    Read(ReadArgs),
    #[command(about = "Overwrite or create a text file on a configured target machine.")]
    Write(WriteArgs),
    #[command(about = "Replace text in a file on a configured target machine.")]
    Edit(EditArgs),
    #[command(
        name = "forward-ports",
        alias = "forward_ports",
        about = "Open, list, or close broker-mediated TCP/UDP port forwards."
    )]
    ForwardPorts(ForwardPortsArgs),
    #[command(about = "Inspect broker status and manage exec sessions.")]
    Admin {
        #[command(subcommand)]
        command: AdminCommandArgs,
    },
}

#[derive(Subcommand, Debug)]
enum AdminCommandArgs {
    #[command(about = "Show broker identity, uptime, and resource counts.")]
    Status,
    #[command(about = "Inspect or control broker target connections.")]
    Targets {
        #[command(subcommand)]
        command: AdminTargetsCommandArgs,
    },
    #[command(about = "Inspect or stop exec sessions.")]
    Sessions {
        #[command(subcommand)]
        command: AdminSessionsCommandArgs,
    },
    #[command(about = "Inspect or close broker port forwards.")]
    Forwards {
        #[command(subcommand)]
        command: AdminForwardsCommandArgs,
    },
}

#[derive(Subcommand, Debug)]
enum AdminTargetsCommandArgs {
    #[command(about = "List configured and dynamically registered targets.")]
    List,
    #[command(about = "Show one target's cached connection and daemon state.")]
    Show { target: String },
    #[command(about = "Close a target link and let its supervisor reconnect.")]
    Reconnect { target: String },
    #[command(about = "Evict a disconnected dynamic target without active work.")]
    Evict { target: String },
}

#[derive(Subcommand, Debug)]
enum AdminForwardsCommandArgs {
    #[command(about = "List all retained broker forward records.")]
    List,
    #[command(about = "Close one or more forwards and wait for cleanup.")]
    Close {
        #[arg(short = 'f', long = "forward-id", value_name = "ID")]
        forward_ids: Vec<String>,
    },
}

#[derive(Subcommand, Debug)]
enum AdminSessionsCommandArgs {
    #[command(about = "List retained exec session records.")]
    List {
        #[arg(short = 't', long, help = "Filter by logical target name.")]
        target: Option<String>,
    },
    #[command(about = "Show one exec session record.")]
    Show {
        #[arg(help = "Broker session ID or unique prefix, with or without sess_.")]
        session_id: String,
    },
    #[command(about = "Stop a running exec session.")]
    Stop {
        #[arg(help = "Broker session ID or unique prefix, with or without sess_.")]
        session_id: String,
    },
}

#[derive(Args, Debug)]
struct ExecCommandArgs {
    #[arg(help = "Logical target name to run the command on.")]
    target: String,

    #[arg(help = "Shell command text to execute.")]
    cmd: String,

    #[arg(short = 'S', long, conflicts_with_all = ["yield_time_ms", "max_output_tokens"], help = "Stream output until exit (requires MCP 2026-07-28 support from the broker).")]
    stream: bool,

    #[arg(short = 'w', long, help = "Working directory to start the command in.")]
    workdir: Option<String>,

    #[arg(
        short = 's',
        long,
        help = "Override the shell used to launch the command."
    )]
    shell: Option<String>,

    #[arg(
        short = 't',
        long,
        default_value_t = false,
        help = "Request a PTY session."
    )]
    tty: bool,

    #[arg(
        short = 'y',
        long,
        help = "Milliseconds to wait for initial output before returning."
    )]
    yield_time_ms: Option<u64>,

    #[arg(short = 'm', long, help = "Maximum number of output tokens to return.")]
    max_output_tokens: Option<u32>,

    #[arg(
        short = 'l',
        long,
        default_value_t = false,
        overrides_with = "no_login",
        help = "Force login shell semantics."
    )]
    login: bool,

    #[arg(
        short = 'L',
        long,
        default_value_t = false,
        overrides_with = "login",
        help = "Disable login shell semantics."
    )]
    no_login: bool,
}

#[derive(Args, Debug)]
struct WriteStdinArgs {
    #[arg(help = "Public session id, or the target when followed by a session id.")]
    first: String,

    #[arg(short = 'S', long, conflicts_with_all = ["chars_file", "yield_time_ms", "max_output_tokens", "pty_rows", "pty_cols"], help = "Stream output from the session (requires MCP 2026-07-28 support from the broker).")]
    stream: bool,

    #[arg(help = "Public session id or inline chars, after the first positional argument.")]
    second: Option<String>,

    #[arg(help = "Inline chars to write when a target and session id were provided.")]
    chars: Option<String>,

    #[arg(
        short = 'f',
        long,
        help = "Read stdin payload from a file, or use `-` to read from stdin."
    )]
    chars_file: Option<PathBuf>,

    #[arg(
        short = 'y',
        long,
        help = "Milliseconds to wait before returning output while the session is running, subject to the target's configured bounds."
    )]
    yield_time_ms: Option<u64>,

    #[arg(short = 'm', long, help = "Maximum number of output tokens to return.")]
    max_output_tokens: Option<u32>,

    #[arg(
        short = 'r',
        long,
        help = "Resize PTY rows for this live session; requires --pty-cols."
    )]
    pty_rows: Option<u16>,

    #[arg(
        short = 'c',
        long,
        help = "Resize PTY columns for this live session; requires --pty-rows."
    )]
    pty_cols: Option<u16>,
}

#[derive(Args, Debug)]
#[command(group(
    ArgGroup::new("patch_input").args(["input", "input_file"])
))]
struct ApplyPatchArgs {
    #[arg(help = "Logical target name to apply the patch on.")]
    target: String,

    #[arg(help = "Inline patch text to apply. Omit to read from stdin.")]
    input: Option<String>,

    #[arg(
        short = 'w',
        long,
        help = "Working directory used to resolve patch paths."
    )]
    workdir: Option<String>,

    #[arg(
        short = 'f',
        long,
        help = "Read patch text from a file, or use `-` to read from stdin."
    )]
    input_file: Option<PathBuf>,

    #[arg(long, help = "Explicit encoding for files modified by this patch.")]
    encoding: Option<String>,
}

#[derive(Args, Debug)]
struct ViewImageArgs {
    #[arg(help = "Logical target name to read the image from.")]
    target: String,

    #[arg(help = "Absolute image path on the selected target.")]
    path: String,

    #[arg(
        short = 'w',
        long,
        help = "Working directory used to resolve relative paths if supported."
    )]
    workdir: Option<String>,

    #[arg(
        short = 'd',
        long,
        help = "Image detail level. Use `original` for full fidelity when supported."
    )]
    detail: Option<String>,

    #[arg(
        short = 'o',
        long,
        help = "Write the decoded image bytes to this local output path."
    )]
    out: Option<PathBuf>,
}

#[derive(Args, Debug)]
struct ReadArgs {
    #[arg(help = "Logical target name to read the file from.")]
    target: String,

    #[arg(help = "File path on the selected target.")]
    path: String,

    #[arg(
        short = 'o',
        long,
        help = "Zero-based line offset to start reading from."
    )]
    offset: Option<u64>,

    #[arg(short = 'l', long, help = "Maximum number of lines to return.")]
    limit: Option<u64>,

    #[arg(long, help = "Explicit source text encoding.")]
    encoding: Option<String>,
}

#[derive(Args, Debug)]
#[command(group(
    ArgGroup::new("content_source").args(["content", "content_file"])
))]
struct WriteArgs {
    #[arg(help = "Logical target name to write the file on.")]
    target: String,

    #[arg(help = "File path on the selected target.")]
    path: String,

    #[arg(help = "Inline text content to write. Omit to read from stdin.")]
    content: Option<String>,

    #[arg(
        short = 'f',
        long,
        help = "Read content from a file, or use `-` to read from stdin."
    )]
    content_file: Option<PathBuf>,

    #[arg(long, help = "Explicit output text encoding.")]
    encoding: Option<String>,
}

#[derive(Args, Debug)]
#[command(group(
    ArgGroup::new("old_source")
        .required(true)
        .args(["old_string", "old_string_file"])
))]
#[command(group(
    ArgGroup::new("new_source")
        .args(["new_string", "new_string_file"])
))]
struct EditArgs {
    #[arg(help = "Logical target name to edit the file on.")]
    target: String,

    #[arg(help = "File path on the selected target.")]
    path: String,

    #[arg(help = "Inline text to replace. Omit when using --old-string-file.")]
    old_string: Option<String>,

    #[arg(help = "Inline replacement text. Omit to delete the matched text.")]
    new_string: Option<String>,

    #[arg(
        short = 'o',
        long,
        help = "Read the text to replace from a file, or use `-` to read from stdin."
    )]
    old_string_file: Option<PathBuf>,

    #[arg(
        short = 'n',
        long,
        help = "Read replacement text from a file, or use `-` to read from stdin."
    )]
    new_string_file: Option<PathBuf>,

    #[arg(
        short = 'a',
        long,
        default_value_t = false,
        help = "Replace every match instead of requiring a unique match."
    )]
    replace_all: bool,

    #[arg(long, help = "Explicit source and output text encoding.")]
    encoding: Option<String>,
}

#[derive(Args, Debug)]
struct TransferFilesArgs {
    #[arg(
        value_name = "ENDPOINT",
        num_args = 2..,
        required = true,
        help = "One or more source endpoints, followed by the destination endpoint."
    )]
    endpoints: Vec<String>,

    #[arg(
        short = 'x',
        long = "exclude",
        value_name = "GLOB",
        help = "Glob pattern to exclude during export. Repeat for multiple patterns."
    )]
    exclude: Vec<String>,

    #[arg(
        short = 'o',
        long,
        value_enum,
        default_value_t = CliTransferOverwrite::Merge,
        help = "How to handle an existing destination."
    )]
    overwrite: CliTransferOverwrite,

    #[arg(
        short = 'm',
        long,
        value_enum,
        default_value_t = CliTransferDestinationMode::Auto,
        help = "How to resolve the destination path."
    )]
    destination_mode: CliTransferDestinationMode,

    #[arg(
        short = 's',
        long,
        value_enum,
        default_value_t = CliTransferSymlinkMode::Preserve,
        help = "How to handle symlinks while exporting."
    )]
    symlink_mode: CliTransferSymlinkMode,

    #[arg(
        short = 'S',
        long = "destination-symlink-mode",
        value_enum,
        default_value_t = CliTransferDestinationSymlinkMode::Follow,
        help = "How to handle a symlink at the destination root."
    )]
    destination_symlink_mode: CliTransferDestinationSymlinkMode,

    #[arg(
        short = 'p',
        long,
        default_value_t = false,
        help = "Create missing parent directories for the destination path."
    )]
    create_parent: bool,
}

#[derive(Args, Debug)]
struct ForwardPortsArgs {
    #[command(subcommand)]
    action: ForwardPortsActionArgs,
}

#[derive(Subcommand, Debug)]
enum ForwardPortsActionArgs {
    #[command(about = "Open one or more broker-mediated TCP/UDP port forwards.")]
    Open(ForwardPortsOpenArgs),
    #[command(
        about = "List managed port forwards and retained outcomes, optionally filtered by side or id."
    )]
    List(ForwardPortsListArgs),
    #[command(about = "Close one or more existing port forwards by id.")]
    Close(ForwardPortsCloseArgs),
}

#[derive(Args, Debug)]
struct ForwardPortsOpenArgs {
    #[arg(short = 'l', long, help = "Side that binds the listen endpoint.")]
    listen_side: String,

    #[arg(
        short = 'c',
        long,
        help = "Side that connects to the destination endpoint."
    )]
    connect_side: String,

    #[arg(
        short = 'f',
        long = "forward",
        required = true,
        help = "Forward spec in the form <protocol>:<listen>=<connect>, for example tcp:127.0.0.1:0=127.0.0.1:5432"
    )]
    forwards: Vec<String>,
}

#[derive(Args, Debug)]
struct ForwardPortsListArgs {
    #[arg(short = 'l', long, help = "Filter by listen side.")]
    listen_side: Option<String>,

    #[arg(short = 'c', long, help = "Filter by connect side.")]
    connect_side: Option<String>,

    #[arg(
        short = 'i',
        long = "forward-id",
        help = "Filter by forward id. Repeatable."
    )]
    forward_ids: Vec<String>,
}

#[derive(Args, Debug)]
struct ForwardPortsCloseArgs {
    #[arg(
        short = 'i',
        long = "forward-id",
        required = true,
        help = "Forward id to close. Repeatable."
    )]
    forward_ids: Vec<String>,
}

#[derive(Copy, Clone, Debug, ValueEnum)]
enum CliTransferOverwrite {
    Fail,
    Merge,
    Replace,
}

impl From<CliTransferOverwrite> for TransferOverwrite {
    fn from(value: CliTransferOverwrite) -> Self {
        match value {
            CliTransferOverwrite::Fail => Self::Fail,
            CliTransferOverwrite::Merge => Self::Merge,
            CliTransferOverwrite::Replace => Self::Replace,
        }
    }
}

#[derive(Copy, Clone, Debug, ValueEnum)]
enum CliTransferDestinationMode {
    Auto,
    Exact,
    IntoDirectory,
}

impl From<CliTransferDestinationMode> for TransferDestinationMode {
    fn from(value: CliTransferDestinationMode) -> Self {
        match value {
            CliTransferDestinationMode::Auto => Self::Auto,
            CliTransferDestinationMode::Exact => Self::Exact,
            CliTransferDestinationMode::IntoDirectory => Self::IntoDirectory,
        }
    }
}

#[derive(Copy, Clone, Debug, ValueEnum)]
enum CliTransferSymlinkMode {
    Preserve,
    Follow,
    Skip,
}

#[derive(Copy, Clone, Debug, ValueEnum)]
enum CliTransferDestinationSymlinkMode {
    Follow,
    Replace,
}

impl From<CliTransferDestinationSymlinkMode> for TransferDestinationSymlinkMode {
    fn from(value: CliTransferDestinationSymlinkMode) -> Self {
        match value {
            CliTransferDestinationSymlinkMode::Follow => Self::Follow,
            CliTransferDestinationSymlinkMode::Replace => Self::Replace,
        }
    }
}

impl From<CliTransferSymlinkMode> for TransferSymlinkMode {
    fn from(value: CliTransferSymlinkMode) -> Self {
        match value {
            CliTransferSymlinkMode::Preserve => Self::Preserve,
            CliTransferSymlinkMode::Follow => Self::Follow,
            CliTransferSymlinkMode::Skip => Self::Skip,
        }
    }
}

fn main() -> ExitCode {
    remote_exec_util::init_process_error_mode();
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()
        .expect("build remote-exec runtime");
    runtime.block_on(run())
}

async fn run() -> ExitCode {
    let exit_code = match try_main().await {
        Ok(exit_code) => exit_code,
        Err(err) => {
            eprintln!("{:#}", err.error);
            err.exit_code
        }
    };
    ExitCode::from(exit_code)
}

async fn try_main() -> CliResult<u8> {
    let cli = Cli::parse();
    let connection = cli.connection.resolve().map_err(CliError::usage)?;
    match cli.command {
        Command::Admin { command } => run_admin(connection, command, cli.json).await,
        Command::Exec(args) if args.stream => {
            check_stream_format(cli.json)?;
            let input = exec_command_input(args);
            run_stream(
                connection,
                remote_exec_broker::StreamExec::Start {
                    target: input.target,
                    request: remote_exec_proto::rpc::ExecStartRequest {
                        cmd: input.cmd,
                        workdir: input.workdir,
                        shell: input.shell,
                        tty: input.tty,
                        login: input.login,
                    },
                },
            )
            .await
        }
        Command::WriteStdin(args) if args.stream => {
            check_stream_format(cli.json)?;
            let input = write_stdin_input(args).await.map_err(CliError::usage)?;
            if input.chars.is_some() {
                return Err(CliError::usage(anyhow::anyhow!(
                    "--stream does not accept inline input"
                )));
            }
            run_stream(
                connection,
                remote_exec_broker::StreamExec::Attach {
                    target: input.target,
                    session_id: input.session_id,
                },
            )
            .await
        }
        command => {
            let client = RemoteExecClient::connect(connection.clone())
                .await
                .map_err(|err| match connection {
                    Connection::Config { .. } => CliError::config(err),
                    Connection::StreamableHttp { .. } => CliError::connection(err),
                })?;
            run_command(&client, command, cli.json).await
        }
    }
}

fn check_stream_format(json: bool) -> CliResult<()> {
    if json {
        return Err(CliError::usage(anyhow::anyhow!(
            "--stream cannot be combined with --json"
        )));
    }
    Ok(())
}

async fn run_stream(
    connection: Connection,
    request: remote_exec_broker::StreamExec,
) -> CliResult<u8> {
    let code = remote_exec_broker::stream_exec(connection, request)
        .await
        .map_err(CliError::tool)?;
    Ok(code as u8)
}

async fn run_command(client: &RemoteExecClient, command: Command, json: bool) -> CliResult<u8> {
    match command {
        Command::ListTargets => run_list_targets(client, json).await,
        Command::Exec(args) => run_exec(client, args, json).await,
        Command::WriteStdin(args) => run_write_stdin(client, args, json).await,
        Command::ApplyPatch(args) => run_apply_patch(client, args, json).await,
        Command::ViewImage(args) => run_view_image(client, args, json).await,
        Command::Read(args) => run_read(client, args, json).await,
        Command::Write(args) => run_write(client, args, json).await,
        Command::Edit(args) => run_edit(client, args, json).await,
        Command::TransferFiles(args) => run_transfer_files(client, args, json).await,
        Command::ForwardPorts(args) => run_forward_ports(client, args, json).await,
        Command::Admin { .. } => unreachable!("admin commands are dispatched before MCP connect"),
    }
}

async fn run_admin(connection: Connection, args: AdminCommandArgs, json: bool) -> CliResult<u8> {
    use remote_exec_broker::admin::{AdminCommand, PASSWORD_ENV};

    let Connection::StreamableHttp { url } = connection else {
        return Err(CliError::usage(anyhow::anyhow!(
            "admin commands over the CLI require --broker-url; send the admin custom request through an active stdio MCP session"
        )));
    };

    let command = match args {
        AdminCommandArgs::Status => AdminCommand::Status,
        AdminCommandArgs::Targets { command } => match command {
            AdminTargetsCommandArgs::List => AdminCommand::TargetsList,
            AdminTargetsCommandArgs::Show { target } => AdminCommand::TargetsShow { target },
            AdminTargetsCommandArgs::Reconnect { target } => {
                AdminCommand::TargetsReconnect { target }
            }
            AdminTargetsCommandArgs::Evict { target } => AdminCommand::TargetsEvict { target },
        },
        AdminCommandArgs::Sessions { command } => match command {
            AdminSessionsCommandArgs::List { target } => AdminCommand::SessionsList { target },
            AdminSessionsCommandArgs::Show { session_id } => {
                AdminCommand::SessionsShow { session_id }
            }
            AdminSessionsCommandArgs::Stop { session_id } => {
                AdminCommand::SessionsStop { session_id }
            }
        },
        AdminCommandArgs::Forwards { command } => match command {
            AdminForwardsCommandArgs::List => AdminCommand::ForwardsList,
            AdminForwardsCommandArgs::Close { forward_ids } => {
                AdminCommand::ForwardsClose { forward_ids }
            }
        },
    };
    let password = std::env::var(PASSWORD_ENV).ok();
    let response = RemoteExecClient::admin(&url, password.as_deref(), command)
        .await
        .map_err(CliError::connection)?;
    emit_admin_response(&response, json).map_err(CliError::usage)?;
    Ok(EXIT_SUCCESS)
}

fn emit_admin_response(
    response: &remote_exec_broker::admin::AdminResponse,
    json: bool,
) -> anyhow::Result<()> {
    use remote_exec_broker::admin::AdminResponse;

    if json {
        println!("{}", serde_json::to_string_pretty(response)?);
        return Ok(());
    }

    match response {
        AdminResponse::Status(status) => {
            println!("Broker {}", status.broker_id);
            println!("Version: {}", status.version);
            println!("Uptime: {} seconds", status.uptime_seconds);
            println!(
                "Targets: {} configured, {} connected",
                status.configured_targets, status.connected_targets
            );
            println!("Exec sessions: {}", status.sessions);
            println!("Port forwards: {}", status.forwards);
        }
        AdminResponse::Targets(targets) => {
            println!("TARGET\tKIND\tTRANSPORT\tCONNECTED\tHEALTH\tDAEMON");
            for target in targets {
                print_admin_target(target);
            }
        }
        AdminResponse::Target(target) => print_admin_target_details(target),
        AdminResponse::TargetAction(result) => {
            println!("Target {}: {:?}", result.target, result.action);
        }
        AdminResponse::Sessions(sessions) => {
            println!("SESSION\tTARGET\tSTATE\tEXIT\tCAPTURED\tDELIVERED");
            for session in sessions {
                print_admin_session(session);
            }
        }
        AdminResponse::Session(session) => print_admin_session_details(session),
        AdminResponse::Stop(result) => {
            println!("Session {}: {:?}", result.session_id, result.status);
        }
        AdminResponse::Forwards(forwards) | AdminResponse::ForwardClose(forwards) => {
            println!("FORWARD\tLISTEN\tCONNECT\tPROTOCOL\tPHASE\tSTREAMS");
            for forward in forwards {
                println!(
                    "{}\t{}:{}\t{}:{}\t{:?}\t{:?}\t{}",
                    forward.forward_id,
                    forward.listen_side,
                    forward.listen_endpoint,
                    forward.connect_side,
                    forward.connect_endpoint,
                    forward.protocol,
                    forward.phase,
                    forward.active_tcp_streams,
                );
            }
        }
    }
    Ok(())
}

fn print_admin_target(target: &remote_exec_broker::admin::AdminTarget) {
    let daemon = target
        .daemon
        .as_ref()
        .map_or("-", |daemon| daemon.daemon_id.as_str());
    println!(
        "{}\t{:?}\t{}\t{}\t{:?}\t{}",
        target.name,
        target.kind,
        target
            .transport
            .map_or_else(|| "-".to_owned(), |transport| format!("{transport:?}")),
        target.connected,
        target.health,
        daemon,
    );
}

fn print_admin_target_details(target: &remote_exec_broker::admin::AdminTarget) {
    println!("Target {}", target.name);
    println!("Kind: {:?}", target.kind);
    println!("Transport: {:?}", target.transport);
    println!("Connected: {}", target.connected);
    println!("Health: {:?}", target.health);
    if let Some(seconds) = target.disconnected_for_seconds {
        println!("Disconnected for: {seconds} seconds");
    }
    if let Some(daemon) = &target.daemon {
        println!("Daemon: {}", daemon.daemon_id);
        println!("Daemon instance: {}", daemon.daemon_instance_id);
        println!("Version: {}", daemon.daemon_version);
        println!("Host: {}", daemon.hostname);
        println!("Platform: {}/{}", daemon.platform, daemon.arch);
    }
}

fn print_admin_session(session: &remote_exec_broker::admin::AdminSession) {
    let exit = session
        .exit_code
        .map_or_else(|| "-".to_string(), |code| code.to_string());
    println!(
        "{}\t{}\t{}\t{}\t{}\t{}",
        session.session_id,
        session.target,
        admin_session_state_name(session.state),
        exit,
        session.captured_through,
        session.delivered_through,
    );
}

fn print_admin_session_details(session: &remote_exec_broker::admin::AdminSession) {
    println!("Session {}", session.session_id);
    println!("Target: {}", session.target);
    println!("Daemon: {}", session.daemon_id);
    println!("State: {}", admin_session_state_name(session.state));
    println!("Captured through: {}", session.captured_through);
    println!("Delivered through: {}", session.delivered_through);
    println!(
        "Exit code: {}",
        session
            .exit_code
            .map_or_else(|| "-".to_string(), |code| code.to_string())
    );
    println!("Close cause: {:?}", session.close_cause);
}

fn admin_session_state_name(state: remote_exec_broker::admin::AdminSessionState) -> &'static str {
    match state {
        remote_exec_broker::admin::AdminSessionState::ActiveOrUnconfirmed => {
            "active_or_unconfirmed"
        }
        remote_exec_broker::admin::AdminSessionState::Stopping => "stopping",
        remote_exec_broker::admin::AdminSessionState::Exited => "exited",
        remote_exec_broker::admin::AdminSessionState::Lost => "lost",
    }
}

async fn run_list_targets(client: &RemoteExecClient, json: bool) -> CliResult<u8> {
    call_and_emit(client, "list_targets", &ListTargetsInput::default(), json).await
}

async fn run_exec(client: &RemoteExecClient, args: ExecCommandArgs, json: bool) -> CliResult<u8> {
    call_and_emit(client, "exec_command", &exec_command_input(args), json).await
}

async fn run_write_stdin(
    client: &RemoteExecClient,
    args: WriteStdinArgs,
    json: bool,
) -> CliResult<u8> {
    let input = write_stdin_input(args).await.map_err(CliError::usage)?;
    call_and_emit(client, "write_stdin", &input, json).await
}

async fn run_apply_patch(
    client: &RemoteExecClient,
    args: ApplyPatchArgs,
    json: bool,
) -> CliResult<u8> {
    let input = build_apply_patch_input(
        args.target,
        args.input,
        args.input_file,
        args.workdir,
        args.encoding,
    )
    .await
    .map_err(CliError::usage)?;
    call_and_emit(client, "apply_patch", &input, json).await
}

async fn run_view_image(
    client: &RemoteExecClient,
    args: ViewImageArgs,
    json: bool,
) -> CliResult<u8> {
    let output_path = args.out;
    let input = build_view_image_input(args.target, args.path, args.workdir, args.detail);
    client
        .ensure_tool_available("view_image")
        .map_err(CliError::tool)?;
    let response = client
        .call_tool("view_image", &input)
        .await
        .map_err(CliError::connection)?;
    if !response.is_error {
        if let Some(out) = &output_path {
            write_image_output(&response, out)
                .await
                .map_err(CliError::usage)?;
        }
    }
    emit_view_image_response(&response, json, output_path.as_deref()).map_err(CliError::usage)?;
    Ok(status_code(&response))
}

async fn run_read(client: &RemoteExecClient, args: ReadArgs, json: bool) -> CliResult<u8> {
    let input = build_read_input(
        args.target,
        args.path,
        args.offset,
        args.limit,
        args.encoding,
    );
    call_and_emit(client, "read", &input, json).await
}

async fn run_write(client: &RemoteExecClient, args: WriteArgs, json: bool) -> CliResult<u8> {
    let input = build_write_input(
        args.target,
        args.path,
        args.content,
        args.content_file,
        args.encoding,
    )
    .await
    .map_err(CliError::usage)?;
    call_and_emit(client, "write", &input, json).await
}

async fn run_edit(client: &RemoteExecClient, args: EditArgs, json: bool) -> CliResult<u8> {
    let input = build_edit_input(
        args.target,
        args.path,
        args.old_string,
        args.old_string_file,
        args.new_string,
        args.new_string_file,
        args.replace_all,
        args.encoding,
    )
    .await
    .map_err(CliError::usage)?;
    call_and_emit(client, "edit", &input, json).await
}

async fn run_transfer_files(
    client: &RemoteExecClient,
    args: TransferFilesArgs,
    json: bool,
) -> CliResult<u8> {
    client
        .ensure_tool_available("transfer_files")
        .map_err(CliError::tool)?;
    let targets = if args.endpoints.iter().any(|endpoint| {
        split_transfer_endpoint(endpoint).is_some_and(|(prefix, _)| prefix != "local")
    }) {
        client.target_names().await.map_err(CliError::connection)?
    } else {
        BTreeSet::new()
    };
    let local_cwd = std::env::current_dir()
        .context("resolving the current directory for local transfer paths")
        .map_err(CliError::usage)?;
    let input = transfer_files_input(args, &targets, Some(&local_cwd)).map_err(CliError::usage)?;
    let response = client
        .call_tool("transfer_files", &input)
        .await
        .map_err(CliError::connection)?;
    emit_and_status(&response, json)
}

async fn run_forward_ports(
    client: &RemoteExecClient,
    args: ForwardPortsArgs,
    json: bool,
) -> CliResult<u8> {
    let input = forward_ports_input(args).map_err(CliError::usage)?;
    call_and_emit(client, "forward_ports", &input, json).await
}

fn exec_command_input(args: ExecCommandArgs) -> remote_exec_proto::public::ExecCommandInput {
    remote_exec_proto::public::ExecCommandInput {
        target: args.target,
        cmd: args.cmd,
        workdir: args.workdir,
        shell: args.shell,
        tty: args.tty,
        yield_time_ms: args.yield_time_ms,
        max_output_tokens: args.max_output_tokens,
        login: resolve_login_flag(args.login, args.no_login),
    }
}

async fn write_stdin_input(
    args: WriteStdinArgs,
) -> anyhow::Result<remote_exec_proto::public::WriteStdinInput> {
    build_write_stdin_input(WriteStdinCliInput {
        first: args.first,
        second: args.second,
        chars: args.chars,
        chars_file: args.chars_file,
        yield_time_ms: args.yield_time_ms,
        max_output_tokens: args.max_output_tokens,
        pty_rows: args.pty_rows,
        pty_cols: args.pty_cols,
    })
    .await
}

fn transfer_files_input(
    mut args: TransferFilesArgs,
    targets: &BTreeSet<String>,
    local_cwd: Option<&Path>,
) -> anyhow::Result<remote_exec_proto::public::TransferFilesInput> {
    let destination = args.endpoints.pop().expect("clap requires a destination");
    anyhow::ensure!(
        args.endpoints.len() == 1
            || !matches!(args.destination_mode, CliTransferDestinationMode::Exact),
        "`--destination-mode exact` requires exactly one source"
    );
    let sources = args
        .endpoints
        .iter()
        .map(|endpoint| parse_transfer_endpoint(endpoint, targets, local_cwd))
        .collect::<anyhow::Result<Vec<_>>>()?;

    Ok(remote_exec_proto::public::TransferFilesInput {
        source: None,
        sources,
        destination: parse_transfer_endpoint(&destination, targets, local_cwd)?,
        exclude: args.exclude,
        overwrite: args.overwrite.into(),
        destination_mode: args.destination_mode.into(),
        symlink_mode: args.symlink_mode.into(),
        destination_symlink_mode: args.destination_symlink_mode.into(),
        create_parent: args.create_parent,
    })
}

fn forward_ports_input(args: ForwardPortsArgs) -> anyhow::Result<ForwardPortsInput> {
    Ok(match args.action {
        ForwardPortsActionArgs::Open(args) => {
            build_forward_ports_open_input(args.listen_side, args.connect_side, &args.forwards)?
        }
        ForwardPortsActionArgs::List(args) => {
            build_forward_ports_list_input(args.listen_side, args.connect_side, args.forward_ids)
        }
        ForwardPortsActionArgs::Close(args) => build_forward_ports_close_input(args.forward_ids),
    })
}

impl ConnectionArgs {
    fn resolve(&self) -> anyhow::Result<Connection> {
        match (&self.broker_config, &self.broker_url) {
            (Some(config_path), None) => Ok(Connection::Config {
                config_path: config_path.clone(),
            }),
            (None, Some(url)) => Ok(Connection::StreamableHttp { url: url.clone() }),
            _ => unreachable!("clap should enforce exactly one connection mode"),
        }
    }
}

async fn call_and_emit<T>(
    client: &RemoteExecClient,
    tool: &str,
    input: &T,
    json: bool,
) -> CliResult<u8>
where
    T: Serialize + ?Sized,
{
    client.ensure_tool_available(tool).map_err(CliError::tool)?;
    let response = client
        .call_tool(tool, input)
        .await
        .map_err(CliError::connection)?;
    emit_and_status(&response, json)
}

fn emit_and_status(response: &ToolResponse, json: bool) -> CliResult<u8> {
    emit_response(response, json).map_err(CliError::usage)?;
    Ok(status_code(response))
}

fn status_code(response: &ToolResponse) -> u8 {
    if response.is_error {
        EXIT_TOOL
    } else {
        EXIT_SUCCESS
    }
}
