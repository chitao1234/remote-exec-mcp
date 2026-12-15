#[path = "support/mod.rs"]
mod support;

use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use tokio::io::{AsyncReadExt, AsyncWriteExt};

async fn run_cli(args: &[&str]) -> std::process::Output {
    let args = args
        .iter()
        .map(|arg| (*arg).to_string())
        .collect::<Vec<_>>();
    tokio::task::spawn_blocking(move || {
        std::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
            .args(&args)
            .env_remove(remote_exec_broker::admin::PASSWORD_ENV)
            .output()
    })
    .await
    .unwrap()
    .unwrap()
}

async fn run_cli_with_stdin(args: &[&str], stdin: &str) -> std::process::Output {
    let args = args
        .iter()
        .map(|arg| (*arg).to_string())
        .collect::<Vec<_>>();
    let stdin = stdin.to_string();
    tokio::task::spawn_blocking(move || {
        use std::io::Write;

        let mut child = std::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
            .args(&args)
            .stdin(std::process::Stdio::piped())
            .stdout(std::process::Stdio::piped())
            .stderr(std::process::Stdio::piped())
            .spawn()
            .unwrap();
        child
            .stdin
            .take()
            .unwrap()
            .write_all(stdin.as_bytes())
            .unwrap();
        child.wait_with_output()
    })
    .await
    .unwrap()
    .unwrap()
}

fn assert_exit_code(output: &std::process::Output, expected: i32) {
    assert_eq!(
        output.status.code(),
        Some(expected),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[cfg(unix)]
#[tokio::test]
async fn cli_streams_output_and_returns_the_remote_exit_code() {
    let local = support::spawners::spawn_broker_config_local_only().await;
    let output = tokio::time::timeout(
        std::time::Duration::from_secs(15),
        run_cli(&[
            "--broker-config",
            local.config_path.to_str().unwrap(),
            "exec",
            "-S",
            "local",
            "-L",
            "printf 'first'; printf ' last'; exit 7",
        ]),
    )
    .await
    .expect("stream did not finish");
    assert_exit_code(&output, 7);
    assert_eq!(output.stdout, b"first last");
    assert!(String::from_utf8_lossy(&output.stderr).contains("Session sess_"));

    let http = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let mut child = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
        .args([
            "--broker-url",
            &http.url,
            "exec",
            "-S",
            DEFAULT_TEST_TARGET,
            "stub",
        ])
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .kill_on_drop(true)
        .spawn()
        .unwrap();
    let mut stdout = child.stdout.take().unwrap();
    let mut first = [0; 5];
    let timeout = std::time::Duration::from_secs(15);
    tokio::time::timeout(timeout, stdout.read_exact(&mut first))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&first, b"ready");
    assert!(child.try_wait().unwrap().is_none());
    http.finish_stub_exec();
    let mut tail = Vec::new();
    let output = tokio::time::timeout(timeout, async {
        stdout.read_to_end(&mut tail).await.unwrap();
        child.wait_with_output().await.unwrap()
    })
    .await
    .expect("HTTP stream did not finish");
    assert_exit_code(&output, 0);
    assert_eq!(tail, b"poll output");
    http.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn cli_stream_reattaches_and_accepts_a_non_pty_interrupt_line() {
    use std::process::Stdio;
    use std::time::Duration;
    use tokio::io::AsyncBufReadExt;

    let http = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let mut child = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
        .args([
            "--broker-url",
            &http.url,
            "exec",
            "-S",
            DEFAULT_TEST_TARGET,
            "stub",
        ])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true)
        .spawn()
        .unwrap();
    let mut stderr = tokio::io::BufReader::new(child.stderr.take().unwrap()).lines();
    let mut stdout = child.stdout.take().unwrap();
    let timeout = Duration::from_secs(10);
    let session = tokio::time::timeout(timeout, stderr.next_line())
        .await
        .unwrap()
        .unwrap()
        .unwrap();
    let session = session.strip_prefix("Session ").unwrap();
    let mut first = [0; 5];
    tokio::time::timeout(timeout, stdout.read_exact(&mut first))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&first, b"ready");
    // Wait until the broker accepts the stdout acknowledgement before detaching.
    support::exec_observation::wait_for_session_record_in(
        http._tempdir.path(),
        session,
        |record| record["delivery"]["through_offset"] == 5,
        "broker did not commit the delivered prefix",
    )
    .await;
    nix::sys::signal::kill(
        nix::unistd::Pid::from_raw(child.id().unwrap() as i32),
        nix::sys::signal::Signal::SIGTERM,
    )
    .unwrap();
    assert_eq!(
        tokio::time::timeout(timeout, child.wait())
            .await
            .unwrap()
            .unwrap()
            .code(),
        Some(130)
    );

    let output = tokio::time::timeout(
        timeout,
        run_cli_with_stdin(
            &["--broker-url", &http.url, "write-stdin", "-S", session],
            "ordinary text\r\n^C\r\n",
        ),
    )
    .await
    .unwrap();
    assert_exit_code(&output, 0);
    assert_eq!(output.stdout, b"poll output");
    assert!(String::from_utf8_lossy(&output.stderr).contains("accepts only"));
    http.shutdown().await;
}

#[cfg(any(target_os = "linux", target_os = "macos"))]
#[tokio::test]
async fn cli_stream_pty_forwards_keys_and_size_and_restores_terminal() {
    use nix::libc;
    use std::os::fd::{AsRawFd, FromRawFd};
    use std::process::Stdio;
    use std::time::Duration;

    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let config = std::fs::read_to_string(&fixture.config_path).unwrap();
    std::fs::write(
        &fixture.config_path,
        config.replace("pty = \"none\"", "pty = \"auto\""),
    )
    .unwrap();
    let (mut master, mut slave) = (-1, -1);
    let mut size = libc::winsize {
        ws_row: 37,
        ws_col: 91,
        ws_xpixel: 0,
        ws_ypixel: 0,
    };
    let size_ptr = &mut size as *mut libc::winsize;
    assert_eq!(
        unsafe {
            libc::openpty(
                &mut master,
                &mut slave,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                size_ptr,
            )
        },
        0
    );
    let mut master = tokio::fs::File::from_std(unsafe { std::fs::File::from_raw_fd(master) });
    let slave = unsafe { std::fs::File::from_raw_fd(slave) };
    let terminal_flags = || {
        let mut mode = std::mem::MaybeUninit::<libc::termios>::uninit();
        assert_eq!(
            unsafe { libc::tcgetattr(slave.as_raw_fd(), mode.as_mut_ptr()) },
            0
        );
        unsafe { mode.assume_init() }.c_lflag
    };
    let original = terminal_flags();
    let mut child = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
        .arg("--broker-config").arg(&fixture.config_path)
        .args(["exec", "-S", "-t", "-L", "local",
            "stty -echo -icanon -isig; printf ready; dd bs=1 count=2 of=/dev/null 2>/dev/null; stty size; while [ \"$(stty size)\" != '42 101' ]; do sleep 0.01; done; printf resized"])
        .stdin(Stdio::from(slave.try_clone().unwrap()))
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true)
        .spawn().unwrap();
    let mut stdout = child.stdout.take().unwrap();
    let mut ready = [0; 5];
    let timeout = Duration::from_secs(10);
    tokio::time::timeout(timeout, stdout.read_exact(&mut ready))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&ready, b"ready");
    assert_eq!(
        terminal_flags() & (libc::ICANON | libc::ECHO | libc::ISIG),
        0
    );
    master.write_all(b"x\x03").await.unwrap();
    master.flush().await.unwrap();
    let mut initial_size = [0; 7];
    tokio::time::timeout(timeout, stdout.read_exact(&mut initial_size))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&initial_size, b"37 91\r\n");
    let size = libc::winsize {
        ws_row: 42,
        ws_col: 101,
        ..size
    };
    assert_eq!(
        unsafe { libc::ioctl(slave.as_raw_fd(), libc::TIOCSWINSZ, &size) },
        0
    );
    nix::sys::signal::kill(
        nix::unistd::Pid::from_raw(child.id().unwrap() as i32),
        nix::sys::signal::Signal::SIGWINCH,
    )
    .unwrap();
    let mut tail = String::new();
    let output = tokio::time::timeout(timeout, async {
        stdout.read_to_string(&mut tail).await.unwrap();
        child.wait_with_output().await.unwrap()
    })
    .await
    .unwrap();
    assert_exit_code(&output, 0);
    assert_eq!(tail, "resized");
    assert_eq!(terminal_flags(), original);
}

#[cfg(target_os = "macos")]
#[tokio::test]
async fn remote_exec_cli_local_macos_shells_load_login_profiles() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let home = tempfile::tempdir().unwrap();
    for profile in [".profile", ".bash_profile", ".zprofile"] {
        std::fs::write(home.path().join(profile), "export LOGIN_SENTINEL=loaded\n").unwrap();
    }

    for shell in ["/bin/sh", "/bin/bash", "/bin/zsh"] {
        for login in [true, false] {
            let output = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
                .env("HOME", home.path())
                .env("ZDOTDIR", home.path())
                .env_remove("LOGIN_SENTINEL")
                .arg("--broker-config")
                .arg(&fixture.config_path)
                .args(["--json", "exec-command", "local", "--shell", shell])
                .arg(if login { "--login" } else { "--no-login" })
                .args([
                    "--yield-time-ms",
                    "10000",
                    "printf '%s' \"${LOGIN_SENTINEL-unset}\"",
                ])
                .output()
                .await
                .unwrap();
            assert_exit_code(&output, 0);
            let response: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
            assert_eq!(response["structured_content"]["exit_code"], 0);
            assert_eq!(
                response["structured_content"]["output"],
                if login { "loaded" } else { "unset" },
                "shell={shell}, login={login}: {response}"
            );
        }
    }
}

#[tokio::test]
async fn remote_exec_cli_lists_targets_from_broker_config() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "--json",
        "list-targets",
    ])
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );

    let stdout = String::from_utf8(output.stdout).unwrap();
    let response: serde_json::Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(response["is_error"], false);
    assert_eq!(
        response["structured_content"]["targets"][0]["name"],
        DEFAULT_TEST_TARGET
    );
}

#[tokio::test]
async fn broker_admin_custom_request_works_over_stdio_mcp() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let mut config = std::fs::OpenOptions::new()
        .append(true)
        .open(&fixture.config_path)
        .unwrap();
    use std::io::Write;
    writeln!(config, "\n[admin]\npassword = \"admin-secret\"").unwrap();

    let log_path = fixture._tempdir.path().join("broker.log");
    let mut broker =
        support::broker_process::BrokerProcess::spawn(&fixture.config_path, &log_path).await;

    use remote_exec_broker::admin::{AdminCommand, AdminRequest, AdminResponse, CUSTOM_METHOD};
    use rmcp::model::{ClientRequest, CustomRequest, CustomResult, ServerResult};

    let request = |command: AdminCommand, password: &str| {
        ClientRequest::CustomRequest(CustomRequest::new(
            CUSTOM_METHOD,
            Some(
                serde_json::to_value(AdminRequest {
                    command,
                    password: Some(password.to_string()),
                })
                .unwrap(),
            ),
        ))
    };
    assert!(
        broker
            .client
            .send_request(request(
                AdminCommand::TargetsReconnect {
                    target: DEFAULT_TEST_TARGET.to_string(),
                },
                "wrong-secret",
            ))
            .await
            .is_err(),
        "incorrect admin password was accepted"
    );

    let response = broker
        .client
        .send_request(request(AdminCommand::Status, "admin-secret"))
        .await
        .unwrap();
    let ServerResult::CustomResult(CustomResult(value)) = response else {
        panic!("expected an admin custom response");
    };
    let AdminResponse::Status(status) = serde_json::from_value(value).unwrap() else {
        panic!("expected admin status response");
    };
    assert_eq!(status.configured_targets, 2);

    broker.close().await.unwrap();
}

#[tokio::test]
async fn broker_admin_without_password_allows_stdio_custom_request() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let mut config = std::fs::OpenOptions::new()
        .append(true)
        .open(&fixture.config_path)
        .unwrap();
    use std::io::Write;
    writeln!(config, "\n[admin]").unwrap();

    let log_path = fixture._tempdir.path().join("broker.log");
    let mut broker =
        support::broker_process::BrokerProcess::spawn(&fixture.config_path, &log_path).await;

    use remote_exec_broker::admin::{AdminCommand, AdminRequest, AdminResponse, CUSTOM_METHOD};
    use rmcp::model::{ClientRequest, CustomRequest, CustomResult, ServerResult};

    let request = AdminRequest {
        command: AdminCommand::Status,
        password: None,
    };
    let response = broker
        .client
        .send_request(ClientRequest::CustomRequest(CustomRequest::new(
            CUSTOM_METHOD,
            Some(serde_json::to_value(request).unwrap()),
        )))
        .await
        .unwrap();
    let ServerResult::CustomResult(CustomResult(value)) = response else {
        panic!("expected an admin custom response");
    };
    assert!(matches!(
        serde_json::from_value::<AdminResponse>(value).unwrap(),
        AdminResponse::Status(_)
    ));

    broker.close().await.unwrap();
}

#[tokio::test]
async fn remote_exec_cli_admin_config_mode_does_not_attach_a_stdio_broker() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "admin",
        "status",
    ])
    .await;

    assert_exit_code(&output, 2);
    assert!(String::from_utf8_lossy(&output.stderr).contains("require --broker-url"));
}

#[tokio::test]
async fn remote_exec_cli_exec_and_stdin_do_not_echo_the_command_in_text_or_json() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let started = run_cli(&[
        "--broker-url",
        &fixture.url,
        "--json",
        "exec-command",
        DEFAULT_TEST_TARGET,
        "original-command-metadata-marker",
        "--tty",
        "--yield-time-ms",
        "10",
    ])
    .await;
    assert_exit_code(&started, 0);
    let json: serde_json::Value = serde_json::from_slice(&started.stdout).unwrap();
    assert!(json["structured_content"].get("session_command").is_none());
    assert_eq!(json["structured_content"]["output"], "ready");
    assert!(
        json["text_output"]
            .as_str()
            .unwrap()
            .starts_with("Chunk ID:")
    );
    assert!(!String::from_utf8_lossy(&started.stdout).contains("original-command-metadata-marker"));
    let session_id = json["structured_content"]["session_id"].as_str().unwrap();
    assert_eq!(session_id.len(), 21);
    assert!(session_id.starts_with("sess_"));
    let completed = run_cli(&[
        "--broker-url",
        &fixture.url,
        "--json",
        "write-stdin",
        session_id,
        "finish",
        "--yield-time-ms",
        "5000",
    ])
    .await;
    assert_exit_code(&completed, 0);
    let json: serde_json::Value = serde_json::from_slice(&completed.stdout).unwrap();
    assert!(json["structured_content"].get("session_command").is_none());
    assert_eq!(json["structured_content"]["exit_code"], 0);
    assert!(
        json["structured_content"]["output"]
            .as_str()
            .unwrap()
            .contains("poll output")
    );
    assert!(
        json["text_output"]
            .as_str()
            .unwrap()
            .starts_with("Chunk ID:")
    );
    assert!(
        !String::from_utf8_lossy(&completed.stdout).contains("original-command-metadata-marker")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn remote_exec_cli_rejects_removed_broker_bin_flag() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "--broker-bin",
        "ignored",
        "list-targets",
    ])
    .await;

    assert!(
        !output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    assert!(
        String::from_utf8_lossy(&output.stderr).contains("--broker-bin"),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_returns_usage_code_for_input_errors() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let missing_patch = fixture._tempdir.path().join("missing.patch");
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "apply-patch",
        DEFAULT_TEST_TARGET,
        "--input-file",
        missing_patch.to_str().unwrap(),
    ])
    .await;

    assert_exit_code(&output, 2);
    assert!(
        String::from_utf8_lossy(&output.stderr).contains("reading"),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_returns_config_code_for_config_errors() {
    let tempdir = tempfile::tempdir().unwrap();
    let missing_config = tempdir.path().join("missing-broker.toml");
    let output = run_cli(&[
        "--broker-config",
        missing_config.to_str().unwrap(),
        "list-targets",
    ])
    .await;

    assert_exit_code(&output, 3);
}

#[tokio::test]
async fn remote_exec_cli_returns_connection_code_for_broker_transport_errors() {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let url = format!("http://{}/mcp", listener.local_addr().unwrap());
    tokio::spawn(async move {
        while let Ok((stream, _)) = listener.accept().await {
            drop(stream);
        }
    });

    let output = run_cli(&["--broker-url", &url, "list-targets"]).await;

    assert_exit_code(&output, 4);
}

#[tokio::test]
async fn remote_exec_cli_returns_tool_code_for_tool_errors() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "exec-command",
        "missing-target",
        "printf nope",
    ])
    .await;

    assert_exit_code(&output, 5);
    assert!(
        String::from_utf8_lossy(&output.stderr).contains("missing-target"),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_ignores_mcp_transport_when_using_broker_config() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let mut config = tokio::fs::read_to_string(&fixture.config_path)
        .await
        .unwrap();
    config.push_str(
        r#"
[mcp]
transport = "streamable_http"
listen = "127.0.0.1:8787"
path = "/mcp"
"#,
    );
    tokio::fs::write(&fixture.config_path, config)
        .await
        .unwrap();

    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "--json",
        "list-targets",
    ])
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );

    let stdout = String::from_utf8(output.stdout).unwrap();
    let response: serde_json::Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(response["is_error"], false);
    assert_eq!(
        response["structured_content"]["targets"][0]["name"],
        DEFAULT_TEST_TARGET
    );
}

#[tokio::test]
async fn remote_exec_cli_help_lists_forward_ports() {
    let output = run_cli(&["--help"]).await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );

    let stdout = String::from_utf8(output.stdout).unwrap();
    assert!(
        stdout.contains("forward-ports"),
        "stdout:\n{}\n\nstderr:\n{}",
        stdout,
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_help_describes_connection_modes() {
    let output = run_cli(&["--help"]).await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8(output.stdout).unwrap();
    assert!(stdout.contains(
        "Connect to a remote-exec broker over a config or streamable HTTP to call its execution tools"
    ));
    assert!(stdout.contains("Load a broker config and call tools in-process"));
    assert!(stdout.contains("Connect to a running broker over streamable HTTP"));
    assert!(stdout.contains("REMOTE_EXEC_ADMIN_PASSWORD"));
    assert!(stdout.contains("existing session"));
    assert!(stdout.contains("omitted or empty, authentication is disabled"));
}

#[tokio::test]
async fn remote_exec_cli_transfer_help_documents_endpoint_syntax() {
    let output = run_cli(&["transfer-files", "--help"]).await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8(output.stdout).unwrap();
    assert!(stdout.contains("<target>:<absolute-path>"));
    assert!(
        stdout.contains("Relative local paths are resolved against the CLI working directory.")
    );
    assert!(!stdout.contains("require an in-process broker"));
    assert!(stdout.contains("cp [OPTIONS] SOURCE... DESTINATION"));
    for flag in [
        "-x, --exclude",
        "-o, --overwrite",
        "-m, --destination-mode",
        "-s, --symlink-mode",
        "-S, --destination-symlink-mode",
        "-p, --create-parent",
    ] {
        assert!(stdout.contains(flag), "{flag} missing from {stdout}");
    }
}

#[tokio::test]
async fn remote_exec_cli_cp_requires_sources_followed_by_destination() {
    for args in [
        &["cp", "local:/tmp/source.txt"][..],
        &[
            "transfer-files",
            "--source",
            "local:/tmp/source.txt",
            "--destination",
            "local:/tmp/dest.txt",
        ][..],
    ] {
        let mut cli_args = vec!["--broker-url", "http://127.0.0.1:1/mcp"];
        cli_args.extend_from_slice(args);
        assert_exit_code(&run_cli(&cli_args).await, 2);
    }
}

#[tokio::test]
async fn remote_exec_cli_cp_copies_multiple_relative_local_sources() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let workdir = tempfile::tempdir().unwrap();
    std::fs::write(workdir.path().join("one.txt"), "first").unwrap();
    std::fs::write(workdir.path().join("two.txt"), "second").unwrap();
    let output = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
        .current_dir(workdir.path())
        .arg("-c")
        .arg(&fixture.config_path)
        .args([
            "-j",
            "cp",
            "-p",
            "-o",
            "fail",
            "-m",
            "into-directory",
            "-s",
            "skip",
            "-S",
            "replace",
            "-x",
            "*.bak",
            "./one.txt",
            "local:two.txt",
            "./out/inbox/",
        ])
        .output()
        .await
        .unwrap();
    assert_exit_code(&output, 0);
    let response: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
    assert_eq!(
        response["structured_content"]["destination_symlink_mode"],
        "replace"
    );
    for (name, expected) in [("one.txt", "first"), ("two.txt", "second")] {
        assert_eq!(
            std::fs::read_to_string(workdir.path().join("out/inbox").join(name)).unwrap(),
            expected
        );
    }
}

#[tokio::test]
async fn remote_exec_cli_cp_resolves_relative_local_paths_over_http() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let workdir = tempfile::tempdir().unwrap();
    std::fs::write(workdir.path().join("source.txt"), "payload").unwrap();
    let output = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec"))
        .current_dir(workdir.path())
        .env_remove(remote_exec_broker::admin::PASSWORD_ENV)
        .args([
            "--broker-url",
            &fixture.url,
            "transfer-files",
            "local:source.txt",
            "destination.txt",
        ])
        .output()
        .await
        .unwrap();
    assert_exit_code(&output, 0);
    assert_eq!(
        std::fs::read_to_string(workdir.path().join("destination.txt")).unwrap(),
        "payload"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn remote_exec_cli_help_documents_stdin_backed_inputs() {
    let apply_patch = run_cli(&["apply-patch", "--help"]).await;
    assert!(
        apply_patch.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&apply_patch.stdout),
        String::from_utf8_lossy(&apply_patch.stderr)
    );
    let apply_patch_stdout = String::from_utf8(apply_patch.stdout).unwrap();
    assert!(apply_patch_stdout.contains("use `-` to read from stdin"));

    let write_stdin = run_cli(&["write-stdin", "--help"]).await;
    assert!(
        write_stdin.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&write_stdin.stdout),
        String::from_utf8_lossy(&write_stdin.stderr)
    );
    let write_stdin_stdout = String::from_utf8(write_stdin.stdout).unwrap();
    assert!(write_stdin_stdout.contains("use `-` to read from stdin"));
    assert!(write_stdin_stdout.contains("write-stdin <SESSION_ID> [CHARS]"));
    assert!(write_stdin_stdout.contains("write-stdin <TARGET> <SESSION_ID> [CHARS]"));
}

#[tokio::test]
async fn remote_exec_cli_exec_alias_shows_exec_command_help() {
    let output = run_cli(&["exec", "--help"]).await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8(output.stdout).unwrap();
    assert!(stdout.contains("Run a command on a configured target machine."));
    assert!(stdout.contains("<TARGET> <CMD>"));
}

#[tokio::test]
async fn remote_exec_cli_forward_ports_opens_lists_and_closes_local_tcp_forward() {
    let fixture = support::spawners::spawn_streamable_http_broker_with_stub_daemon().await;
    let echo_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_listener.local_addr().unwrap();
    tokio::spawn(async move {
        let (mut stream, _) = echo_listener.accept().await.unwrap();
        let mut buf = vec![0u8; 64];
        let read = stream.read(&mut buf).await.unwrap();
        stream.write_all(&buf[..read]).await.unwrap();
    });

    let forward = format!("tcp:127.0.0.1:0={echo_addr}");
    let open_output = run_cli(&[
        "--broker-url",
        &fixture.url,
        "--json",
        "forward-ports",
        "open",
        "--listen-side",
        "local",
        "--connect-side",
        "local",
        "--forward",
        &forward,
    ])
    .await;

    assert!(
        open_output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&open_output.stdout),
        String::from_utf8_lossy(&open_output.stderr)
    );

    let open_stdout = String::from_utf8(open_output.stdout).unwrap();
    let open_response: serde_json::Value = serde_json::from_str(&open_stdout).unwrap();
    let forward_id = open_response["structured_content"]["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let listen_endpoint = open_response["structured_content"]["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();
    assert_ne!(listen_endpoint, "127.0.0.1:0");

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"hello").await.unwrap();
    let mut buf = [0u8; 5];
    stream.read_exact(&mut buf).await.unwrap();
    assert_eq!(&buf, b"hello");

    let list_output = run_cli(&[
        "--broker-url",
        &fixture.url,
        "--json",
        "forward-ports",
        "list",
        "--forward-id",
        &forward_id,
    ])
    .await;

    assert!(
        list_output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&list_output.stdout),
        String::from_utf8_lossy(&list_output.stderr)
    );

    let list_stdout = String::from_utf8(list_output.stdout).unwrap();
    let list_response: serde_json::Value = serde_json::from_str(&list_stdout).unwrap();
    assert_eq!(
        list_response["structured_content"]["forwards"][0]["phase"],
        "ready"
    );

    let close_output = run_cli(&[
        "--broker-url",
        &fixture.url,
        "--json",
        "forward-ports",
        "close",
        "--forward-id",
        &forward_id,
    ])
    .await;

    assert!(
        close_output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&close_output.stdout),
        String::from_utf8_lossy(&close_output.stderr)
    );

    let close_stdout = String::from_utf8(close_output.stdout).unwrap();
    let close_response: serde_json::Value = serde_json::from_str(&close_stdout).unwrap();
    assert_eq!(
        close_response["structured_content"]["forwards"][0]["phase"],
        "closed"
    );
    fixture.shutdown().await;
}

async fn enable_file_tools(config_path: &std::path::Path) {
    let mut config = tokio::fs::read_to_string(config_path).await.unwrap();
    config.push_str("\n[tools.file]\nread = true\nwrite = true\nedit = true\n");
    tokio::fs::write(config_path, config).await.unwrap();
}

#[tokio::test]
async fn remote_exec_cli_reads_writes_and_edits_files() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    enable_file_tools(&fixture.config_path).await;
    let file_path = fixture._tempdir.path().join("cli-file.txt");
    let file_path = file_path.to_str().unwrap();
    let config_path = fixture.config_path.to_str().unwrap();

    let write = run_cli(&[
        "--broker-config",
        config_path,
        "write",
        "local",
        file_path,
        "alpha\nbeta\n",
    ])
    .await;
    assert!(
        write.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&write.stdout),
        String::from_utf8_lossy(&write.stderr)
    );
    assert_eq!(
        tokio::fs::read_to_string(file_path).await.unwrap(),
        "alpha\nbeta\n"
    );

    let read = run_cli(&["--broker-config", config_path, "read", "local", file_path]).await;
    assert!(
        read.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&read.stdout),
        String::from_utf8_lossy(&read.stderr)
    );
    let read_stdout = String::from_utf8(read.stdout).unwrap();
    assert!(read_stdout.contains("1: alpha"));
    assert!(read_stdout.contains("2: beta"));

    let edit = run_cli(&[
        "--broker-config",
        config_path,
        "edit",
        "local",
        file_path,
        "beta",
        "gamma",
    ])
    .await;
    assert!(
        edit.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&edit.stdout),
        String::from_utf8_lossy(&edit.stderr)
    );
    assert_eq!(
        tokio::fs::read_to_string(file_path).await.unwrap(),
        "alpha\ngamma\n"
    );
}

#[tokio::test]
async fn remote_exec_cli_reads_write_content_from_stdin() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    enable_file_tools(&fixture.config_path).await;
    let file_path = fixture._tempdir.path().join("cli-stdin.txt");
    let file_path = file_path.to_str().unwrap();

    let output = run_cli_with_stdin(
        &[
            "--broker-config",
            fixture.config_path.to_str().unwrap(),
            "write",
            "local",
            file_path,
            "--content-file",
            "-",
        ],
        "from stdin\n",
    )
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    assert_eq!(
        tokio::fs::read_to_string(file_path).await.unwrap(),
        "from stdin\n"
    );
}

#[tokio::test]
async fn remote_exec_cli_reports_disabled_file_tools() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "read",
        DEFAULT_TEST_TARGET,
        "sample.txt",
    ])
    .await;

    assert_exit_code(&output, 5);
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains("tools.file.read = true"),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        stderr
    );
}

#[tokio::test]
async fn remote_exec_cli_help_lists_file_tools_and_positional_paths() {
    let output = run_cli(&["--help"]).await;
    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let stdout = String::from_utf8(output.stdout).unwrap();
    for command in ["read", "write", "edit"] {
        assert!(
            stdout.contains(command),
            "missing `{command}` in CLI help:\n{stdout}"
        );
    }

    let view_image = run_cli(&["view-image", "--help"]).await;
    assert!(
        view_image.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&view_image.stdout),
        String::from_utf8_lossy(&view_image.stderr)
    );
    let view_image_stdout = String::from_utf8(view_image.stdout).unwrap();
    assert!(view_image_stdout.contains("<TARGET> <PATH>"));
}

#[tokio::test]
async fn remote_exec_cli_view_image_writes_original_bytes() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let image_path = fixture._tempdir.path().join("source.png");
    image::ImageBuffer::<image::Rgba<u8>, _>::from_pixel(2, 2, image::Rgba([0, 128, 255, 255]))
        .save(&image_path)
        .unwrap();
    let expected = std::fs::read(&image_path).unwrap();
    let destination = fixture._tempdir.path().join("saved.png");

    for json in [false, true] {
        std::fs::write(&destination, b"previous image").unwrap();
        let mut args = vec!["--broker-config", fixture.config_path.to_str().unwrap()];
        if json {
            args.push("--json");
        }
        args.extend([
            "view-image",
            "local",
            image_path.to_str().unwrap(),
            "--detail",
            "original",
            "--out",
            destination.to_str().unwrap(),
        ]);
        let output = run_cli(&args).await;
        assert_exit_code(&output, 0);
        assert_eq!(std::fs::read(&destination).unwrap(), expected);
        if json {
            let response: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
            assert_eq!(response["is_error"], false);
            assert!(response["structured_content"].is_null());
            assert_eq!(response["raw_content"].as_array().unwrap().len(), 1);
            assert_eq!(response["raw_content"][0]["type"], "input_image");
        } else {
            assert_eq!(
                String::from_utf8(output.stdout).unwrap().trim(),
                format!("Wrote image to {}", destination.display())
            );
        }
    }
}

#[tokio::test]
async fn remote_exec_cli_view_image_reports_output_write_failures() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let image_path = fixture._tempdir.path().join("source.png");
    image::ImageBuffer::<image::Rgba<u8>, _>::from_pixel(1, 1, image::Rgba([0, 128, 255, 255]))
        .save(&image_path)
        .unwrap();
    let directory = fixture._tempdir.path().join("directory");
    std::fs::create_dir(&directory).unwrap();
    let missing_parent = fixture._tempdir.path().join("missing").join("saved.png");

    for destination in [&directory, &missing_parent] {
        let output = run_cli(&[
            "--broker-config",
            fixture.config_path.to_str().unwrap(),
            "view-image",
            "local",
            image_path.to_str().unwrap(),
            "--out",
            destination.to_str().unwrap(),
        ])
        .await;
        assert_exit_code(&output, 2);
        assert!(output.stdout.is_empty());
        assert!(
            String::from_utf8_lossy(&output.stderr)
                .contains(&format!("writing {}", destination.display()))
        );
    }
    assert!(directory.is_dir());
    assert!(!missing_parent.exists());
    assert_eq!(std::fs::read_dir(&directory).unwrap().count(), 0);
}

#[tokio::test]
async fn remote_exec_cli_view_image_tool_error_preserves_existing_output() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let missing_image = fixture._tempdir.path().join("missing.png");
    let destination = fixture._tempdir.path().join("saved.png");
    std::fs::write(&destination, b"existing image").unwrap();
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "view-image",
        "local",
        missing_image.to_str().unwrap(),
        "--out",
        destination.to_str().unwrap(),
    ])
    .await;
    assert_exit_code(&output, 5);
    assert!(output.stdout.is_empty());
    assert!(String::from_utf8_lossy(&output.stderr).contains("missing.png"));
    assert_eq!(std::fs::read(&destination).unwrap(), b"existing image");
}

#[tokio::test]
async fn remote_exec_cli_accepts_mcp_style_tool_name_aliases() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "--json",
        "list_targets",
    ])
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    let response: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
    assert_eq!(
        response["structured_content"]["targets"][0]["name"],
        DEFAULT_TEST_TARGET
    );
}

#[tokio::test]
async fn remote_exec_cli_list_and_cp_aliases_work() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    for alias in ["list", "ls"] {
        let output = run_cli(&[
            "--broker-config",
            fixture.config_path.to_str().unwrap(),
            "--json",
            alias,
        ])
        .await;
        assert!(
            output.status.success(),
            "alias={alias}\nstdout:\n{}\n\nstderr:\n{}",
            String::from_utf8_lossy(&output.stdout),
            String::from_utf8_lossy(&output.stderr)
        );
        let response: serde_json::Value = serde_json::from_slice(&output.stdout).unwrap();
        assert_eq!(
            response["structured_content"]["targets"][0]["name"],
            DEFAULT_TEST_TARGET
        );
    }

    let cp_help = run_cli(&["cp", "--help"]).await;
    assert!(
        cp_help.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&cp_help.stdout),
        String::from_utf8_lossy(&cp_help.stderr)
    );
    assert!(
        String::from_utf8(cp_help.stdout)
            .unwrap()
            .contains("cp [OPTIONS] SOURCE... DESTINATION")
    );
}

#[tokio::test]
async fn remote_exec_cli_write_stdin_accepts_session_first_and_target_first_forms() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let config_path = fixture.config_path.to_str().unwrap();
    for session_id in [
        "sess_0000000000000000",
        "sess_00000000000000000000000000000000",
        "sess_aabb",
        "aabb",
        "a",
    ] {
        for args in [
            vec!["write-stdin", session_id],
            vec!["write-stdin", session_id, "input"],
            vec!["write-stdin", "local", session_id],
            vec!["write-stdin", "local", session_id, "input"],
        ] {
            let mut command = vec!["--broker-config", config_path];
            command.extend(args.iter().copied());
            let output = run_cli(&command).await;
            assert_exit_code(&output, 5);
            assert!(
                String::from_utf8_lossy(&output.stderr).contains(session_id),
                "args={args:?}\nstdout:\n{}\n\nstderr:\n{}",
                String::from_utf8_lossy(&output.stdout),
                String::from_utf8_lossy(&output.stderr)
            );
        }
    }
}

#[tokio::test]
async fn remote_exec_cli_write_stdin_rejects_invalid_session_after_target() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "write-stdin",
        "local",
        "not-a-session",
    ])
    .await;

    assert_exit_code(&output, 2);
    assert!(
        String::from_utf8_lossy(&output.stderr).contains("not a public session id"),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_apply_patch_reads_patch_from_stdin() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli_with_stdin(
        &[
            "--broker-config",
            fixture.config_path.to_str().unwrap(),
            "apply-patch",
            DEFAULT_TEST_TARGET,
        ],
        "*** Begin Patch\n*** End Patch\n",
    )
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_apply_patch_accepts_positional_input() {
    let fixture = support::spawners::spawn_broker_config_with_stub_daemon().await;
    let output = run_cli(&[
        "--broker-config",
        fixture.config_path.to_str().unwrap(),
        "apply-patch",
        DEFAULT_TEST_TARGET,
        "*** Begin Patch\n*** End Patch\n",
    ])
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
async fn remote_exec_cli_write_reads_content_from_stdin_when_omitted() {
    let fixture = support::spawners::spawn_broker_config_local_only().await;
    enable_file_tools(&fixture.config_path).await;
    let file_path = fixture._tempdir.path().join("cli-implicit-stdin.txt");
    let file_path = file_path.to_str().unwrap();

    let output = run_cli_with_stdin(
        &[
            "--broker-config",
            fixture.config_path.to_str().unwrap(),
            "write",
            "local",
            file_path,
        ],
        "implicit stdin\n",
    )
    .await;

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    assert_eq!(
        tokio::fs::read_to_string(file_path).await.unwrap(),
        "implicit stdin\n"
    );
}
