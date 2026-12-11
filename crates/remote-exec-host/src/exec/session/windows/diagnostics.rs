use super::*;
use std::time::{Duration, Instant};

const SMOKE_TIMEOUT: Duration = Duration::from_millis(300);
const POLL_INTERVAL: Duration = Duration::from_millis(25);

impl PtyBackend {
    fn debug_name(self) -> &'static str {
        match self {
            Self::PortablePty => "conpty_via_portable_pty",
            Self::Winpty => "winpty",
        }
    }
}

#[derive(Debug, Clone)]
struct PtyDiagnostics {
    selected_backend: Option<PtyBackend>,
    portable_pty_probe: Result<(), String>,
    winpty_probe: Result<(), String>,
}

fn collect_pty_diagnostics() -> PtyDiagnostics {
    let portable_pty_probe = portable_pty_probe().map_err(|err| format!("{err:#}"));
    let winpty_probe = compiled_winpty_probe().map_err(|err| format!("{err:#}"));
    let selected_backend = if portable_pty_probe.is_ok() {
        Some(PtyBackend::PortablePty)
    } else if winpty_probe.is_ok() {
        Some(PtyBackend::Winpty)
    } else {
        None
    };

    PtyDiagnostics {
        selected_backend,
        portable_pty_probe,
        winpty_probe,
    }
}

fn build_metadata_line(label: &str, path: Option<&'static str>) -> String {
    match path {
        Some(path) => {
            let kind = if Path::new(path).is_file() {
                "file exists"
            } else if Path::new(path).is_dir() {
                "dir exists"
            } else {
                "missing on disk"
            };
            format!("{label}: {path} ({kind})")
        }
        None => format!("{label}: <not set>"),
    }
}

fn probe_line(label: &str, result: &Result<(), String>) -> String {
    match result {
        Ok(()) => format!("{label}: ok"),
        Err(err) => format!("{label}: {err}"),
    }
}

fn windows_status_name(code: u32) -> Option<&'static str> {
    match code {
        0xC000007B => Some("STATUS_INVALID_IMAGE_FORMAT"),
        0xC0000135 => Some("STATUS_DLL_NOT_FOUND"),
        0xC0000139 => Some("STATUS_ENTRYPOINT_NOT_FOUND"),
        0xC0000142 => Some("STATUS_DLL_INIT_FAILED"),
        _ => None,
    }
}

fn format_windows_exit_code(code: i32) -> String {
    let raw = code as u32;
    match windows_status_name(raw) {
        Some(name) => format!("{code} (0x{raw:08X}, {name})"),
        None => format!("{code} (0x{raw:08X})"),
    }
}

fn summarize_output_excerpt(output: &str) -> String {
    let normalized = output.replace('\r', "\\r").replace('\n', "\\n");
    if normalized.is_empty() {
        "<empty>".to_string()
    } else {
        let mut chars = normalized.chars();
        let excerpt = chars.by_ref().take(160).collect::<String>();
        if chars.next().is_some() {
            format!("{excerpt}...")
        } else {
            excerpt
        }
    }
}

fn skipped_smoke_test_line(backend: PtyBackend, probe: &Result<(), String>) -> String {
    let reason = probe
        .as_ref()
        .err()
        .map(String::as_str)
        .unwrap_or("unknown probe failure");
    format!(
        "{} smoke test: skipped because probe failed: {reason}",
        backend.debug_name()
    )
}

async fn summarize_windows_backend_session(
    mut session: LiveSession,
    backend: PtyBackend,
) -> String {
    let deadline = Instant::now() + SMOKE_TIMEOUT;
    let mut output = String::new();

    while Instant::now() < deadline {
        match session.read_available().await {
            Ok(chunk) => output.push_str(&chunk),
            Err(err) => {
                return format!(
                    "{} smoke test: failed to read output: {err}",
                    backend.debug_name()
                );
            }
        }

        match session.has_exited().await {
            Ok(true) => {
                if let Ok(tail) = session.read_available().await {
                    output.push_str(&tail);
                }
                let exit_code = session
                    .exit_code()
                    .map(format_windows_exit_code)
                    .unwrap_or_else(|| "<missing exit code>".to_string());
                return format!(
                    "{} smoke test: exited early with {exit_code}; output={}",
                    backend.debug_name(),
                    summarize_output_excerpt(&output)
                );
            }
            Ok(false) => {}
            Err(err) => {
                return format!(
                    "{} smoke test: failed to query exit status: {err}",
                    backend.debug_name()
                );
            }
        }

        tokio::time::sleep(POLL_INTERVAL).await;
    }

    if let Err(error) = session.terminate().await {
        tracing::warn!(error = %format!("{error:#}"), backend = backend.debug_name(), "failed to stop timed out exec backend smoke test");
    }
    let timeout_ms = SMOKE_TIMEOUT.as_millis();
    format!(
        "{} smoke test: still running after {timeout_ms}ms; output={}",
        backend.debug_name(),
        summarize_output_excerpt(&output)
    )
}

async fn smoke_test_windows_backend(
    backend: PtyBackend,
    cmd: &SpawnCommand,
    cwd: &Path,
    environment: &ProcessEnvironment,
) -> String {
    let replay_root = ReplayRoot::new(
        crate::config::ExecReplayConfig {
            dir: std::env::temp_dir().join("remote-exec-pty-debug"),
            ..Default::default()
        },
        uuid::Uuid::new_v4().to_string(),
    );
    match backend {
        PtyBackend::PortablePty => match spawn_pty(cmd, cwd, environment, &replay_root) {
            Ok(session) => summarize_windows_backend_session(session, backend).await,
            Err(err) => format!("{} smoke test: spawn failed: {err}", backend.debug_name()),
        },
        PtyBackend::Winpty => {
            match spawn_compiled_winpty_session(cmd, cwd, environment, &replay_root) {
                Ok(session) => summarize_windows_backend_session(session, backend).await,
                Err(err) => format!("{} smoke test: spawn failed: {err}", backend.debug_name()),
            }
        }
    }
}

async fn debug_report(cmd: &SpawnCommand, cwd: &Path) -> String {
    let diagnostics = collect_pty_diagnostics();
    let environment = ProcessEnvironment::capture_current();
    let argv = cmd.argv();
    let mut lines = vec![
        "Windows PTY diagnostics".to_string(),
        format!("cwd: {}", cwd.display()),
        format!("argv: {argv:?}"),
        format!(
            "selected backend: {}",
            diagnostics
                .selected_backend
                .map(PtyBackend::debug_name)
                .unwrap_or("none")
        ),
        probe_line("portable-pty ConPTY probe", &diagnostics.portable_pty_probe),
        probe_line("winpty probe", &diagnostics.winpty_probe),
        build_metadata_line("winpty link kind", option_env!("DEP_WINPTY_LINK_KIND")),
        build_metadata_line("winpty root", option_env!("DEP_WINPTY_WINPTY_ROOT")),
        build_metadata_line("winpty lib dir", option_env!("DEP_WINPTY_WINPTY_LIB_DIR")),
        build_metadata_line("winpty bin dir", option_env!("DEP_WINPTY_WINPTY_BIN_DIR")),
        build_metadata_line("winpty.dll", option_env!("DEP_WINPTY_WINPTY_DLL")),
        build_metadata_line("winpty-agent.exe", option_env!("DEP_WINPTY_WINPTY_RUNTIME")),
        build_metadata_line("conpty.dll", option_env!("DEP_WINPTY_CONPTY_DLL")),
        build_metadata_line("OpenConsole.exe", option_env!("DEP_WINPTY_CONPTY_RUNTIME")),
    ];

    lines.push(if diagnostics.portable_pty_probe.is_ok() {
        smoke_test_windows_backend(PtyBackend::PortablePty, cmd, cwd, &environment).await
    } else {
        skipped_smoke_test_line(PtyBackend::PortablePty, &diagnostics.portable_pty_probe)
    });
    lines.push(if diagnostics.winpty_probe.is_ok() {
        smoke_test_windows_backend(PtyBackend::Winpty, cmd, cwd, &environment).await
    } else {
        skipped_smoke_test_line(PtyBackend::Winpty, &diagnostics.winpty_probe)
    });
    lines.push(
        "note: STATUS_DLL_INIT_FAILED / STATUS_DLL_NOT_FOUND identifies the failure class, not the exact missing DLL."
            .to_string(),
    );

    lines.join("\n")
}

#[tokio::test]
#[ignore = "manual Windows PTY diagnostics"]
async fn reports_backend_diagnostics() {
    let tempdir = tempfile::tempdir().unwrap();
    let command = SpawnCommand::from_argv(&[
        "cmd.exe".into(),
        "/D".into(),
        "/C".into(),
        "echo hello & ping -n 30 127.0.0.1 >nul".into(),
    ])
    .unwrap();
    println!("{}", debug_report(&command, tempdir.path()).await);
}
