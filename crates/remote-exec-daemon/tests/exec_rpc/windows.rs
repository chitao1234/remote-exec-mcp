use super::*;
#[cfg(feature = "winpty")]
use crate::support::rpc_codec::read_response_json;
use remote_exec_proto::generated::contract::MessageKind;

const WINDOWS_PIPE_MODE_EXTERNAL_PIPELINE_CMD: &str =
    r#"echo marker&echo external|findstr .&echo done"#;
const WINDOWS_PIPE_MODE_STDOUT_STDERR_CMD: &str =
    "echo stdout-1&echo stderr-1>&2&echo stdout-2&echo stderr-2>&2";

fn env_overlay_environment() -> ProcessEnvironment {
    process_environment_with(&[
        ("TERM", "rainbow-terminal"),
        ("NO_COLOR", "0"),
        ("PAGER", "less"),
        ("GIT_PAGER", "more"),
        ("CODEX_CI", "0"),
        ("LANG", "fr_FR.UTF-8"),
        ("LC_CTYPE", "fr_FR.UTF-8"),
        ("LC_ALL", "fr_FR.UTF-8"),
    ])
}

#[tokio::test]
async fn exec_start_allows_login_requests_on_windows_when_enabled() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request_with_shell(
                Some("cmd.exe"),
                "echo windows-ready",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                true,
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert!(
        response
            .output
            .to_ascii_lowercase()
            .contains("windows-ready")
    );
}

#[tokio::test]
async fn exec_policy_is_advertised_without_delaying_control_acknowledgements() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[yield_time.exec_command]\ndefault_ms = 3000\nmax_ms = 3000\nmin_ms = 3000\n",
    )
    .await;
    let info = fixture.metadata().await;
    assert_eq!(info.exec_yield_policy.exec_command.default_ms, 3000);
    assert_eq!(info.exec_yield_policy.exec_command.min_ms, 3000);
    assert_eq!(info.exec_yield_policy.exec_command.max_ms, 3000);
    let ack: remote_exec_proto::rpc::ExecControlResponse = tokio::time::timeout(
        std::time::Duration::from_secs(2),
        fixture.rpc(
            "/v1/exec/start",
            &windows_cmd_start_request("ping -n 4 127.0.0.1 >nul", false, Some(1)),
        ),
    )
    .await
    .expect("control ACK must not wait for process completion or configured yield");
    assert!(!ack.daemon_session_id.is_empty());
}

#[tokio::test]
async fn exec_start_preserves_cmd_command_quotes_in_pipe_mode_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    assert_windows_cmd_command_quoting(&fixture, false, "pipe").await;
}

#[tokio::test]
async fn exec_start_runs_quoted_cmd_script_path_with_spaces_on_windows() {
    let tempdir = tempfile::tempdir().unwrap();
    let script_dir = tempdir.path().join("quoted command path");
    std::fs::create_dir(&script_dir).unwrap();
    let script = script_dir.join("emit marker.cmd");
    std::fs::write(&script, "@echo quoted-path-ok\r\n").unwrap();
    let command = format!(r#""{}""#, script.display());
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_cmd_start_request(&command, false, Some(COMPLETED_COMMAND_WAIT_MS)),
        )
        .await;

    assert_eq!(response.exit_code, Some(0), "{response:#?}");
    assert_eq!(response.output.replace('\r', ""), "quoted-path-ok\n");
}

#[tokio::test]
async fn exec_start_preserves_default_powershell_nested_cmd_quotes_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(
                r#"cmd /c "echo hello world""#,
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0), "{response:#?}");
    assert_eq!(response.output.replace('\r', ""), "hello world\n");
}

#[tokio::test]
async fn exec_start_rejects_login_requests_on_windows_when_disabled_by_config() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "allow_login_shell = false",
    )
    .await;

    let err = fixture
        .rpc_error(
            "/v1/exec/start",
            &windows_start_request_with_shell(
                Some("cmd.exe"),
                "echo should-not-run",
                false,
                Some(250),
                true,
            ),
        )
        .await;

    assert_eq!(err.wire_code(), "login_shell_disabled");
}

#[tokio::test]
async fn exec_start_uses_configured_default_shell_when_shell_is_omitted() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_and_process_environment(
        DEFAULT_TEST_TARGET,
        r#"default_shell = "cmd.exe""#,
        process_environment_with(&[("PATH", ""), ("COMSPEC", "missing-cmd.exe")]),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &test_exec_start_request(
                None,
                "echo windows-ready",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                None,
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert!(
        response
            .output
            .to_ascii_lowercase()
            .contains("windows-ready")
    );
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_prefers_git_bash_when_shell_is_omitted_on_windows() {
    require_git_bash();

    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &test_exec_start_request(
                None,
                "printf '%s' git-bash-ready",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                Some(false),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "git-bash-ready");
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_resolves_bare_bash_shell_requests_to_git_bash_on_windows() {
    require_git_bash();

    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request_with_shell(
                Some("bash.exe"),
                "printf '%s' explicit-git-bash",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                false,
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "explicit-git-bash");
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_preserves_workdir_for_git_bash_login_shells_on_windows() {
    require_git_bash();

    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let workdir = fixture.workdir.join("git bash cwd");
    std::fs::create_dir_all(&workdir).unwrap();

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &ExecStartRequest {
                cmd: "printf '%s' \"$(pwd -W)\"".to_string(),
                workdir: Some(workdir.display().to_string()),
                shell: Some("bash.exe".to_string()),
                tty: false,
                collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                login: Some(true),
            },
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(
        response.output.replace('\\', "/"),
        workdir.display().to_string().replace('\\', "/")
    );
}

#[tokio::test]
async fn exec_start_accepts_msys_style_workdir_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let workdir = fixture.workdir.join("msys workdir");
    std::fs::create_dir_all(&workdir).unwrap();

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &ExecStartRequest {
                cmd: "echo %CD%".to_string(),
                workdir: Some(support::msys_style_path(&workdir)),
                shell: Some("cmd.exe".to_string()),
                tty: false,
                collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                login: Some(false),
            },
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output.trim(), workdir.display().to_string(),);
}

#[tokio::test]
async fn exec_start_accepts_windows_posix_root_workdirs_on_windows() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_for_workdir(
        DEFAULT_TEST_TARGET,
        |workdir| {
            let root = workdir.join("synthetic-msys-root");
            format!(
                "windows_posix_root = {}\n",
                toml::Value::String(root.display().to_string())
            )
        },
    )
    .await;
    let root = fixture.workdir.join("synthetic-msys-root");
    let workdir = root.join("tmp").join("demo");
    std::fs::create_dir_all(&workdir).unwrap();

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &ExecStartRequest {
                cmd: "echo %CD%".to_string(),
                workdir: Some("/tmp/demo".to_string()),
                shell: Some("cmd.exe".to_string()),
                tty: false,
                collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                login: Some(false),
            },
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output.trim(), workdir.display().to_string());
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_resolves_windows_posix_root_shells_and_sets_chere_invoking() {
    let git_bash = require_git_bash();
    let root = windows_bash_root(&git_bash).expect("Git Bash must have its installation root");

    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        &format!(
            "windows_posix_root = {}\ndefault_shell = \"/usr/bin/bash\"\n",
            toml::Value::String(root.display().to_string())
        ),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &test_exec_start_request(
                None,
                "printf '%s' \"$CHERE_INVOKING\"",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                Some(true),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "1");
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_uses_git_bash_login_profiles_when_shell_is_omitted() {
    require_git_bash();

    let home = tempfile::tempdir().unwrap();
    std::fs::write(
        home.path().join(".bash_profile"),
        "export LOGIN_SENTINEL=from_git_bash_profile\n",
    )
    .unwrap();
    let home_text = home.path().to_string_lossy().into_owned();
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        process_environment_with(&[("HOME", &home_text)]),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &test_exec_start_request(
                None,
                "printf '%s' \"$LOGIN_SENTINEL\"",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
                None,
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "from_git_bash_profile");
}

#[tokio::test]
async fn exec_start_rejects_tty_when_disabled_by_config_on_windows() {
    let fixture =
        support::spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, r#"pty = "none""#)
            .await;

    let err = fixture
        .rpc_error(
            "/v1/exec/start",
            &windows_start_request_with_shell(
                Some("cmd.exe"),
                "echo should-not-run",
                true,
                Some(250),
                false,
            ),
        )
        .await;

    assert_eq!(err.wire_code(), "tty_disabled");
}

#[tokio::test]
async fn exec_start_keeps_windows_tty_sessions_alive_and_answers_terminal_queries() {
    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_tty_session_answers_terminal_queries(&fixture, backend).await;
    });
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_prefers_git_bash_for_windows_pty_when_shell_is_omitted() {
    require_git_bash();

    for_each_windows_pty_backend!(backend, fixture, {
        let response = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_git_bash_start_request(
                    None,
                    "printf '%s' git-bash-pty-ready",
                    true,
                    Some(COMPLETED_COMMAND_WAIT_MS),
                    false,
                ),
            )
            .await;

        assert_eq!(
            response.exit_code,
            Some(0),
            "{} response: {response:#?}",
            backend.name()
        );
        assert_eq!(
            normalize_windows_pty_completed_output_for_assert(backend, &response.output),
            "git-bash-pty-ready",
            "{} output: {:?}",
            backend.name(),
            response.output
        );
    });
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_resolves_bare_bash_shell_requests_to_git_bash_for_windows_pty() {
    require_git_bash();

    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_git_bash_tty_read_line(&fixture, backend, Some("bash.exe")).await;
    });
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_preserves_workdir_for_git_bash_login_shells_over_windows_ptys() {
    require_git_bash();

    for_each_windows_pty_backend!(backend, fixture, {
        let workdir = fixture
            .workdir
            .join(format!("git bash pty cwd {}", backend.name()));
        std::fs::create_dir_all(&workdir).unwrap();

        let response = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &ExecStartRequest {
                    cmd: "printf '%s' \"$(pwd -W)\"".to_string(),
                    workdir: Some(workdir.display().to_string()),
                    shell: Some("bash.exe".to_string()),
                    tty: true,
                    collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                    login: Some(true),
                },
            )
            .await;

        assert_eq!(
            response.exit_code,
            Some(0),
            "{} response: {response:#?}",
            backend.name()
        );
        assert_eq!(
            normalize_windows_pty_completed_output_for_assert(backend, &response.output)
                .replace('\\', "/"),
            workdir.display().to_string().replace('\\', "/"),
            "{} output: {:?}",
            backend.name(),
            response.output
        );
    });
}

#[tokio::test]
async fn env_overlay_is_applied_in_pipe_mode_on_windows() {
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        env_overlay_environment(),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(
                r#"[Console]::Out.Write("$env:TERM|$env:NO_COLOR|$env:PAGER|$env:GIT_PAGER|$env:CODEX_CI|$env:LANG|$env:LC_CTYPE|$env:LC_ALL")"#,
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert!(
        response.output.ends_with(WINDOWS_ENV_OVERLAY_OUTPUT),
        "unexpected pty output: {:?}",
        response.output
    );
}

#[tokio::test]
async fn env_overlay_is_applied_in_pty_mode_on_windows() {
    let environment = env_overlay_environment();
    for_each_windows_pty_backend_with_environment!(backend, fixture, environment, {
        let response = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_start_request(
                    r#"[Console]::Out.Write("$env:TERM|$env:NO_COLOR|$env:PAGER|$env:GIT_PAGER|$env:CODEX_CI|$env:LANG|$env:LC_CTYPE|$env:LC_ALL")"#,
                    true,
                    Some(COMPLETED_COMMAND_WAIT_MS),
                ),
            )
            .await;

        assert_eq!(
            response.exit_code,
            Some(0),
            "{} response: {response:#?}",
            backend.name()
        );
        let normalized_output =
            normalize_windows_pty_completed_output_for_assert(backend, &response.output);
        assert!(
            normalized_output.ends_with(WINDOWS_ENV_OVERLAY_OUTPUT),
            "{} unexpected pty output: {:?}",
            backend.name(),
            response.output
        );
    });
}

#[tokio::test]
async fn exec_push_preserves_output_larger_than_the_default_preview_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(
                "[Console]::Out.Write(('x ' * 25000))",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.original_token_count, Some(12_500));
    assert_eq!(response.output, "x ".repeat(25_000));
}

#[tokio::test]
async fn exec_push_preserves_complete_output_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(
                "[Console]::Out.Write(('a' * 100))",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.original_token_count, Some(25));
    assert_eq!(response.output, "a".repeat(100));
}

#[tokio::test]
async fn exec_push_preserves_trailing_newline_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(
                r#"[Console]::Out.Write("one two`n")"#,
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.original_token_count, Some(2));
    assert_eq!(response.output, "one two\n");
}

#[tokio::test]
async fn exec_push_preserves_all_pty_output_between_collections_on_windows() {
    for_each_windows_pty_backend!(backend, fixture, {
        let started = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_start_request(&windows_probe_command("delayed_tokens"), true, Some(250)),
            )
            .await;
        assert!(
            started.running(),
            "{} start response: {started:#?}",
            backend.name()
        );

        let response = fixture
            .exec_and_collect::<ExecWriteRequest>(
                "/v1/exec/write",
                &ExecWriteRequest {
                    daemon_session_id: started
                        .daemon_session_id()
                        .expect("live session")
                        .to_string(),
                    chars: String::new(),
                    collect_wait_ms: Some(5_000),
                    pty_size: None,
                },
            )
            .await;

        assert!(
            response.running(),
            "{} poll response: {response:#?}",
            backend.name()
        );
        assert_eq!(
            response.original_token_count,
            Some(if backend == WindowsPtyTestBackend::Winpty {
                7
            } else {
                8
            }),
            "{} response: {response:#?}",
            backend.name()
        );
        assert!(
            strip_terminal_noise(&response.output).contains("one two three four five six"),
            "{} response: {response:#?}",
            backend.name()
        );
    });
}

#[cfg(feature = "winpty")]
#[tokio::test]
async fn exec_start_normalizes_winpty_repainted_split_lines_on_windows() {
    assert!(
        support::spawn::supported_windows_pty_backends().contains(&WindowsPtyTestBackend::Winpty),
        "the enabled winpty feature must provide its PTY backend",
    );

    let fixture = support::spawn::spawn_daemon_for_windows_pty_backend(
        DEFAULT_TEST_TARGET,
        WindowsPtyTestBackend::Winpty,
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_cmd_start_request("echo hello", true, Some(COMPLETED_COMMAND_WAIT_MS)),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    let output = response.output.replace('\r', "");
    assert_eq!(
        output, "hello\n",
        "winpty output did not normalize to one logical line"
    );
    assert!(
        !output.contains("hell\no"),
        "winpty output preserved split repaint line: {output:?}"
    );
    assert!(
        !output.contains("hellohello"),
        "winpty output duplicated repaint output: {output:?}"
    );
    assert!(
        !output.contains('\u{1b}'),
        "winpty output leaked control sequence: {output:?}"
    );
}

#[cfg(feature = "winpty")]
#[tokio::test]
async fn exec_write_resizes_winpty_sessions_on_windows() {
    assert!(
        support::spawn::supported_windows_pty_backends().contains(&WindowsPtyTestBackend::Winpty),
        "the enabled winpty feature must provide its PTY backend",
    );

    let fixture = support::spawn::spawn_daemon_for_windows_pty_backend(
        DEFAULT_TEST_TARGET,
        WindowsPtyTestBackend::Winpty,
    )
    .await;
    let command = "$null = [Console]::In.ReadLine(); [Console]::Out.WriteLine(\"SIZE:$([Console]::WindowHeight):$([Console]::WindowWidth)\"); Start-Sleep -Seconds 1";
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request(command, true, Some(250)),
        )
        .await;

    assert!(started.running(), "start response: {started:#?}");
    let session_id = started
        .daemon_session_id()
        .expect("live session")
        .to_string();
    let mut response = fixture
        .exec_and_collect::<ExecWriteRequest>(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: session_id.clone(),
                chars: "go\n".to_string(),
                collect_wait_ms: Some(1_000),
                pty_size: Some(remote_exec_proto::rpc::ExecPtySize {
                    rows: 33,
                    cols: 101,
                }),
            },
        )
        .await;

    let mut output = format!("{}{}", started.output, response.output);
    for _ in 0..5 {
        if output.contains("SIZE:33:101") || !response.running() {
            break;
        }
        response = fixture
            .exec_and_collect::<ExecWriteRequest>(
                "/v1/exec/write",
                &ExecWriteRequest {
                    daemon_session_id: session_id.clone(),
                    chars: String::new(),
                    collect_wait_ms: Some(1_000),
                    pty_size: None,
                },
            )
            .await;
        output.push_str(&response.output);
    }

    assert!(
        output.contains("SIZE:33:101"),
        "winpty resize output did not report expected size: {output:?}"
    );
}

#[tokio::test]
async fn exec_write_rejects_non_tty_sessions_when_chars_are_present_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_start_request("Start-Sleep -Seconds 1", false, Some(250)),
        )
        .await;

    let session_id = started
        .daemon_session_id()
        .expect("live session")
        .to_string();
    let err = fixture
        .rpc_error(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: session_id,
                chars: "pwd\n".to_string(),
                collect_wait_ms: Some(250),
                pty_size: None,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "stdin_closed");
    assert!(err.message.contains("tty=true"));
}

#[tokio::test]
async fn exec_output_preserves_pipe_mode_output_after_external_pipeline_steps_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_cmd_start_request(
                WINDOWS_PIPE_MODE_EXTERNAL_PIPELINE_CMD,
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert!(!response.running());
    assert_eq!(response.exit_code, Some(0));
    assert_eq!(
        response.output.replace('\r', ""),
        "marker\nexternal\ndone\n"
    );
}

#[tokio::test]
async fn exec_output_uses_one_pipe_for_stdout_and_stderr_in_pipe_mode_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &windows_cmd_start_request(
                WINDOWS_PIPE_MODE_STDOUT_STDERR_CMD,
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert!(!response.running());
    assert_eq!(response.exit_code, Some(0));
    assert_eq!(
        response.output.replace('\r', ""),
        "stdout-1\nstderr-1\nstdout-2\nstderr-2\n"
    );
}

#[tokio::test]
async fn exec_write_does_not_block_unrelated_sessions_on_same_daemon_on_windows() {
    use std::time::{Duration, Instant};

    for_each_windows_pty_backend!(backend, fixture, {
        let slow = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_cmd_start_request(
                    "echo slow & ping -n 30 127.0.0.1 >nul",
                    true,
                    Some(250),
                ),
            )
            .await;
        let fast = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_cmd_start_request(
                    "setlocal EnableDelayedExpansion & set /P line= & echo !line! & ping -n 30 127.0.0.1 >nul",
                    true,
                    Some(250),
                ),
            )
            .await;

        let slow_mux = fixture.connect_mux().await;
        let slow_session_id = slow.daemon_session_id().expect("slow session").to_string();
        let slow_poll = tokio::spawn(async move {
            let mut stream = slow_mux
                .write_request(
                    MessageKind::ExecWriteRequest,
                    &ExecWriteRequest {
                        daemon_session_id: slow_session_id,
                        chars: String::new(),
                        collect_wait_ms: Some(5_000),
                        pty_size: None,
                    },
                )
                .await;
            crate::support::rpc_codec::read_response_json::<
                remote_exec_proto::rpc::ExecControlResponse,
            >(&mut stream, MessageKind::ExecWriteRequest)
            .await
            .unwrap()
        });
        let _ = tokio::time::timeout(Duration::from_secs(1), slow_poll)
            .await
            .expect("empty write must acknowledge without output")
            .unwrap();

        let started = Instant::now();
        let fast_session_id = fast.daemon_session_id().expect("fast session").to_string();
        let fast_response = fixture
            .exec_and_collect::<ExecWriteRequest>(
                "/v1/exec/write",
                &ExecWriteRequest {
                    daemon_session_id: fast_session_id.clone(),
                    chars: "ping\n".to_string(),
                    collect_wait_ms: Some(250),
                    pty_size: None,
                },
            )
            .await;

        assert!(
            started.elapsed() < Duration::from_secs(2),
            "{} fast session waited behind unrelated session for {:?}",
            backend.name(),
            started.elapsed()
        );
        let mut fast_output = fast_response.output.clone();
        if fast_output.is_empty() && fast_response.running() {
            let poll = fixture
                .exec_and_collect::<ExecWriteRequest>(
                    "/v1/exec/write",
                    &ExecWriteRequest {
                        daemon_session_id: fast_session_id,
                        chars: String::new(),
                        collect_wait_ms: Some(1_000),
                        pty_size: None,
                    },
                )
                .await;
            fast_output.push_str(&poll.output);
        }
        assert!(
            fast_output.contains("ping"),
            "{} fast response: {fast_response:#?}; accumulated output: {fast_output:?}",
            backend.name()
        );
    });
}

#[tokio::test]
async fn exec_write_bare_lf_advances_windows_pty_line_reader() {
    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_bare_lf_advances_pty_line_reader(&fixture, backend).await;
    });
}

#[tokio::test]
async fn exec_start_preserves_complex_powershell_command_quoting_across_windows_pty_backends() {
    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_powershell_command_quoting(&fixture, backend).await;
    });
}

#[tokio::test]
async fn exec_start_preserves_cmd_command_quoting_across_windows_pty_backends() {
    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_cmd_command_quoting(&fixture, true, backend.name()).await;
    });
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_preserves_git_bash_command_quoting_across_windows_pty_backends() {
    require_git_bash();

    for_each_windows_pty_backend!(backend, fixture, {
        assert_windows_git_bash_command_quoting(&fixture, backend, Some("bash.exe")).await;
    });
}

#[tokio::test]
#[ignore = "requires installed Git Bash; run exec_rpc with --ignored"]
async fn exec_start_accepts_git_bash_aliases_on_windows() {
    require_git_bash();

    for alias in ["bash", "sh", "git-bash"] {
        let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
        let response = fixture
            .exec_and_collect::<ExecStartRequest>(
                "/v1/exec/start",
                &windows_start_request_with_shell(
                    Some(alias),
                    "printf '%s' alias-ok",
                    false,
                    Some(COMPLETED_COMMAND_WAIT_MS),
                    false,
                ),
            )
            .await;

        assert_eq!(
            response.exit_code,
            Some(0),
            "alias {alias} response: {response:#?}"
        );
        assert_eq!(
            response.output, "alias-ok",
            "alias {alias} output: {:?}",
            response.output
        );
    }
}

#[cfg(feature = "winpty")]
#[tokio::test]
async fn winpty_large_stdin_and_stop_keep_control_and_retirement_usable() {
    use remote_exec_proto::rpc::ExecControlResponse;
    use std::time::Duration;
    assert!(
        support::spawn::supported_windows_pty_backends().contains(&WindowsPtyTestBackend::Winpty),
        "the enabled winpty feature must provide its PTY backend",
    );
    let fixture = support::spawn::spawn_daemon_for_windows_pty_backend(
        DEFAULT_TEST_TARGET,
        WindowsPtyTestBackend::Winpty,
    )
    .await;
    let mux = fixture.connect_mux().await;
    let mut started = mux
        .write_request(
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(
                remote_exec_proto::rpc::ExecStartRequest {
                    cmd: "echo ready & ping -n 31 127.0.0.1 >nul".into(),
                    workdir: None,
                    shell: Some("cmd.exe".into()),
                    tty: true,
                    login: Some(false),
                },
            ),
        )
        .await;
    let response: ExecControlResponse = read_response_json(&mut started, MessageKind::ExecOpen)
        .await
        .unwrap();
    support::exec::accept_start(&mut started).await;
    let mut request = mux
        .write_request(
            MessageKind::ExecWriteRequest,
            &remote_exec_proto::rpc::ExecWriteRequest {
                daemon_session_id: response.daemon_session_id.clone(),
                chars: "x".repeat(7 * 1024 * 1024),
                pty_size: None,
            },
        )
        .await;
    let result = tokio::time::timeout(
        Duration::from_secs(15),
        read_response_json::<ExecControlResponse>(&mut request, MessageKind::ExecWriteRequest),
    )
    .await
    .expect("the WinPTY input owner must return after its absolute deadline");
    if let Err(error) = result {
        assert!(
            error.to_string().contains("stdin_write_timeout")
                || error.to_string().contains("request_timeout"),
            "{error}"
        );
    }
    // WinPTY may accept this entire input into its console queue even while the
    // child does not read it. Exercise its real writer and then explicit stop;
    // do not infer a blocked WriteFile from the command's lack of stdin reads.
    mux.assert_alive().await;
    let mut stop = mux
        .write_request(
            MessageKind::ExecStop,
            &remote_exec_proto::wire_contract::ExecStop {
                daemon_session_id: response.daemon_session_id.clone(),
                cause: remote_exec_proto::wire_contract::ExecCloseCause::Stopped,
            },
        )
        .await;
    let _: remote_exec_proto::wire_contract::ExecStopped = tokio::time::timeout(
        Duration::from_secs(5),
        read_response_json(&mut stop, MessageKind::ExecStop),
    )
    .await
    .unwrap()
    .unwrap();
    let (_, exit) = tokio::time::timeout(
        Duration::from_secs(5),
        support::exec::collect_to_exit(&mut started),
    )
    .await
    .expect("stopped WinPTY must release output and worker ownership");
    support::exec::release(
        &mux,
        &response.daemon_session_id,
        remote_exec_proto::wire_contract::ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
}
