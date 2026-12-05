use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

use anyhow::Context;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{
    ApplyPatchInput, EditInput, ForwardPortSpec, ForwardPortsInput, ReadInput, TransferEndpoint,
    ViewImageInput, WriteInput, WriteStdinInput,
};
use remote_exec_proto::rpc::ExecPtySize;
use tokio::io::AsyncReadExt;

pub struct WriteStdinCliInput {
    pub first: String,
    pub second: Option<String>,
    pub chars: Option<String>,
    pub chars_file: Option<PathBuf>,
    pub yield_time_ms: Option<u64>,
    pub max_output_tokens: Option<u32>,
    pub pty_rows: Option<u16>,
    pub pty_cols: Option<u16>,
}

pub async fn build_write_stdin_input(args: WriteStdinCliInput) -> anyhow::Result<WriteStdinInput> {
    // A hex-only target name can still be followed by an explicit sess_ reference.
    let target_first = args.chars.is_some()
        || !is_session_id_reference(&args.first)
        || (!args.first.starts_with("sess_")
            && args
                .second
                .as_deref()
                .is_some_and(|value| value.starts_with("sess_") && is_session_id_reference(value)));
    let (target, session_id, positional_chars) = if target_first {
        let session_id = args
            .second
            .context("write-stdin requires `<SESSION_ID>` or `<TARGET> <SESSION_ID>`")?;
        anyhow::ensure!(
            is_session_id_reference(&session_id),
            "`{session_id}` is not a public session id or hexadecimal prefix"
        );
        (Some(args.first), session_id, args.chars)
    } else {
        (None, args.first, args.second)
    };

    anyhow::ensure!(
        positional_chars.is_none() || args.chars_file.is_none(),
        "provide either inline chars or --chars-file, not both"
    );
    let chars = match positional_chars {
        Some(chars) => Some(chars),
        None => load_optional_text_input(None, args.chars_file).await?,
    };

    Ok(WriteStdinInput {
        session_id,
        chars,
        yield_time_ms: args.yield_time_ms,
        max_output_tokens: args.max_output_tokens,
        pty_size: write_stdin_pty_size(args.pty_rows, args.pty_cols)?,
        target,
    })
}

fn is_session_id_reference(value: &str) -> bool {
    let suffix = value.strip_prefix("sess_").unwrap_or(value);
    !suffix.is_empty() && suffix.bytes().all(|byte| byte.is_ascii_hexdigit())
}

pub fn write_stdin_pty_size(
    rows: Option<u16>,
    cols: Option<u16>,
) -> anyhow::Result<Option<ExecPtySize>> {
    match (rows, cols) {
        (None, None) => Ok(None),
        (Some(rows), Some(cols)) if rows > 0 && cols > 0 => Ok(Some(ExecPtySize { rows, cols })),
        (Some(_), Some(_)) => anyhow::bail!("--pty-rows and --pty-cols must be greater than zero"),
        _ => anyhow::bail!("--pty-rows and --pty-cols must be provided together"),
    }
}

pub async fn build_apply_patch_input(
    target: String,
    input: Option<String>,
    input_file: Option<PathBuf>,
    workdir: Option<String>,
    encoding: Option<String>,
) -> anyhow::Result<ApplyPatchInput> {
    Ok(ApplyPatchInput {
        target,
        input: load_text_input_or_stdin(input, input_file).await?,
        workdir,
        encoding,
    })
}

pub fn build_view_image_input(
    target: String,
    path: String,
    workdir: Option<String>,
    detail: Option<String>,
) -> ViewImageInput {
    ViewImageInput {
        target,
        path,
        workdir,
        detail,
    }
}

pub fn build_read_input(
    target: String,
    path: String,
    offset: Option<u64>,
    limit: Option<u64>,
    encoding: Option<String>,
) -> ReadInput {
    ReadInput {
        target,
        file_path: path,
        offset,
        limit,
        encoding,
    }
}

pub async fn build_write_input(
    target: String,
    path: String,
    content: Option<String>,
    content_file: Option<PathBuf>,
    encoding: Option<String>,
) -> anyhow::Result<WriteInput> {
    Ok(WriteInput {
        target,
        file_path: path,
        content: load_text_input_or_stdin(content, content_file).await?,
        encoding,
    })
}

#[allow(clippy::too_many_arguments)]
pub async fn build_edit_input(
    target: String,
    path: String,
    old_string: Option<String>,
    old_string_file: Option<PathBuf>,
    new_string: Option<String>,
    new_string_file: Option<PathBuf>,
    replace_all: bool,
    encoding: Option<String>,
) -> anyhow::Result<EditInput> {
    Ok(EditInput {
        target,
        file_path: path,
        old_string: load_required_text_input(old_string, old_string_file).await?,
        new_string: load_optional_text_input(new_string, new_string_file)
            .await?
            .unwrap_or_default(),
        replace_all,
        encoding,
    })
}

pub fn build_forward_ports_open_input(
    listen_side: String,
    connect_side: String,
    forwards: &[String],
) -> anyhow::Result<ForwardPortsInput> {
    Ok(ForwardPortsInput::Open {
        listen_side,
        connect_side,
        forwards: forwards
            .iter()
            .map(|value| parse_forward_spec(value))
            .collect::<anyhow::Result<Vec<_>>>()?,
    })
}

pub fn build_forward_ports_list_input(
    listen_side: Option<String>,
    connect_side: Option<String>,
    forward_ids: Vec<String>,
) -> ForwardPortsInput {
    ForwardPortsInput::List {
        listen_side,
        connect_side,
        forward_ids: forward_ids.into_iter().map(ForwardId::new).collect(),
    }
}

pub fn build_forward_ports_close_input(forward_ids: Vec<String>) -> ForwardPortsInput {
    ForwardPortsInput::Close {
        forward_ids: forward_ids.into_iter().map(ForwardId::new).collect(),
    }
}

pub fn resolve_login_flag(login: bool, no_login: bool) -> Option<bool> {
    match (login, no_login) {
        (true, false) => Some(true),
        (false, true) => Some(false),
        _ => None,
    }
}

pub async fn load_required_text_input(
    inline: Option<String>,
    file: Option<PathBuf>,
) -> anyhow::Result<String> {
    load_optional_text_input(inline, file)
        .await?
        .context("missing required text input")
}

pub async fn load_text_input_or_stdin(
    inline: Option<String>,
    file: Option<PathBuf>,
) -> anyhow::Result<String> {
    match load_optional_text_input(inline, file).await? {
        Some(text) => Ok(text),
        None => read_text_path(Path::new("-")).await,
    }
}

pub async fn load_optional_text_input(
    inline: Option<String>,
    file: Option<PathBuf>,
) -> anyhow::Result<Option<String>> {
    match (inline, file) {
        (Some(text), None) => Ok(Some(text)),
        (None, Some(path)) => Ok(Some(read_text_path(&path).await?)),
        (None, None) => Ok(None),
        (Some(_), Some(_)) => anyhow::bail!("provide either inline text or a file path, not both"),
    }
}

async fn read_text_path(path: &Path) -> anyhow::Result<String> {
    let bytes = if path == Path::new("-") {
        let mut bytes = Vec::new();
        tokio::io::stdin()
            .read_to_end(&mut bytes)
            .await
            .context("reading stdin")?;
        bytes
    } else {
        tokio::fs::read(path)
            .await
            .with_context(|| format!("reading {}", path.display()))?
    };

    String::from_utf8(bytes).context("text input was not valid UTF-8")
}

pub fn split_transfer_endpoint(value: &str) -> Option<(&str, &str)> {
    value
        .split_once(':')
        .filter(|(prefix, _)| !prefix.is_empty() && !prefix.contains(['/', '\\']))
}

pub fn parse_transfer_endpoint(
    value: &str,
    targets: &BTreeSet<String>,
    local_cwd: Option<&Path>,
) -> anyhow::Result<TransferEndpoint> {
    let local = crate::local::TARGET_NAME;
    let (target, path) = split_transfer_endpoint(value)
        .filter(|(prefix, _)| *prefix == local || targets.contains(*prefix))
        .unwrap_or((local, value));
    anyhow::ensure!(!path.is_empty(), "endpoint `{value}` needs a path");

    let path = match local_cwd {
        Some(cwd) if target == local && !Path::new(path).is_absolute() => {
            let absolute = cwd.join(path);
            anyhow::ensure!(
                absolute.is_absolute(),
                "endpoint `{value}` needs an absolute path"
            );
            absolute.into_os_string().into_string().map_err(|_| {
                anyhow::anyhow!("absolute path for endpoint `{value}` is not valid UTF-8")
            })?
        }
        _ => path.to_owned(),
    };

    Ok(TransferEndpoint {
        target: target.to_owned(),
        path,
    })
}

pub fn parse_forward_spec(value: &str) -> anyhow::Result<ForwardPortSpec> {
    let (protocol, endpoints) = value.split_once(':').with_context(|| {
        format!("invalid forward `{value}`; expected <protocol>:<listen>=<connect>")
    })?;
    let (listen_endpoint, connect_endpoint) = endpoints.split_once('=').with_context(|| {
        format!("invalid forward `{value}`; expected <protocol>:<listen>=<connect>")
    })?;
    let protocol = match protocol {
        "tcp" => remote_exec_proto::public::ForwardPortProtocol::Tcp,
        "udp" => remote_exec_proto::public::ForwardPortProtocol::Udp,
        other => anyhow::bail!("unsupported forward protocol `{other}`"),
    };
    anyhow::ensure!(
        !listen_endpoint.is_empty(),
        "forward listen endpoint must not be empty"
    );
    anyhow::ensure!(
        !connect_endpoint.is_empty(),
        "forward connect endpoint must not be empty"
    );

    Ok(ForwardPortSpec {
        listen_endpoint: listen_endpoint.to_string(),
        connect_endpoint: connect_endpoint.to_string(),
        protocol,
    })
}

#[cfg(test)]
mod transfer_endpoint_tests {
    use super::*;

    #[test]
    fn preserves_windows_drives_and_local_colons_unless_the_prefix_names_a_target() {
        let mut targets = BTreeSet::from(["98".to_owned()]);
        for (value, target, path) in [
            (r"98:C:\chi\report.bin", "98", r"C:\chi\report.bin"),
            (r"C:\chi\report.bin", "local", r"C:\chi\report.bin"),
            ("/tmp/build:release.bin", "local", "/tmp/build:release.bin"),
            ("missing:report.bin", "local", "missing:report.bin"),
        ] {
            let endpoint = parse_transfer_endpoint(value, &targets, None).unwrap();
            assert_eq!(
                (endpoint.target.as_str(), endpoint.path.as_str()),
                (target, path)
            );
        }

        targets.insert("C".to_owned());
        let explicit = parse_transfer_endpoint(r"local:C:\file.bin", &targets, None).unwrap();
        assert_eq!(
            (explicit.target.as_str(), explicit.path.as_str()),
            ("local", r"C:\file.bin")
        );
        let ambiguous = parse_transfer_endpoint("C:/file.bin", &targets, None).unwrap();
        assert_eq!(
            (ambiguous.target.as_str(), ambiguous.path.as_str()),
            ("C", "/file.bin")
        );
        assert!(parse_transfer_endpoint("98:", &targets, None).is_err());
    }
}
