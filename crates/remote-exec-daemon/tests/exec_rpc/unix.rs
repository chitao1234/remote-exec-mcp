use super::*;
use crate::support::rpc_codec::read_response_json;
use remote_exec_proto::generated::contract::MessageKind;

const EXPECTED_ENV_OVERLAY_OUTPUT: &str = "dumb|1|cat|cat|1|C|en_US.UTF-8|";
const ENV_OVERLAY_COMMAND: &str = "printf '%s|%s|%s|%s|%s|%s|%s|%s' \"$TERM\" \"$NO_COLOR\" \"$PAGER\" \"$GIT_PAGER\" \"$CODEX_CI\" \"$LANG\" \"$LC_CTYPE\" \"$LC_ALL\"";

fn env_overlay_environment() -> ProcessEnvironment {
    terminal_environment_with(&[(
        "REMOTE_EXEC_TEST_LOCALE_OUTPUT",
        "fr_FR.UTF-8\nen_US.UTF-8\n",
    )])
}

pub(super) fn configured_shell_case() -> common::ConfiguredShellCase {
    common::ConfiguredShellCase {
        shell: TEST_SHELL,
        environment: process_environment_with(&[("SHELL", "/definitely/missing-shell")]),
        command: "printf default-ready",
    }
}

pub(super) fn long_running_command() -> ExecStartRequest {
    unix_start_request("sleep 30", false, Some(1))
}

fn pty_size_output_matches(output: &str, rows: u16, cols: u16) -> bool {
    let normalized = output
        .replace(['\0', '\r', '\n', '\t'], " ")
        .to_ascii_lowercase();
    let compact = normalized.split_whitespace().collect::<Vec<_>>().join(" ");
    let rows = rows.to_string();
    let cols = cols.to_string();

    compact.contains(&format!("{rows} {cols}"))
        || (compact.contains(&format!("rows {rows}"))
            && compact.contains(&format!("columns {cols}")))
        || (compact.contains(&format!("rows = {rows}"))
            && compact.contains(&format!("columns = {cols}")))
        || (compact.contains(&format!("{rows} rows"))
            && compact.contains(&format!("{cols} columns")))
}

async fn collect_exec_output_until_exit(
    fixture: &support::fixture::DaemonFixture,
    mut response: CollectedExec,
) -> (Option<i32>, String) {
    let mut output = response.output.clone();
    for _ in 0..4 {
        if !response.running() {
            return (response.exit_code, output);
        }

        let next = fixture
            .exec_and_collect::<ExecWriteRequest>(
                "/v1/exec/write",
                &ExecWriteRequest {
                    daemon_session_id: response
                        .daemon_session_id()
                        .expect("running response should carry daemon_session_id")
                        .to_string(),
                    chars: String::new(),
                    collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                    pty_size: None,
                },
            )
            .await;
        output.push_str(&next.output);
        response = next;
    }

    panic!("exec session did not finish within 4 polls: {response:#?}");
}

#[tokio::test]
async fn exec_start_returns_a_live_session_for_long_running_tty_processes() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request("printf ready; sleep 2", true, Some(250)),
        )
        .await;

    assert!(response.running());
    assert!(response.daemon_session_id().is_some());
    assert!(response.output.contains("ready"));
}

#[tokio::test]
async fn exec_start_includes_session_limit_warning_when_threshold_crossed() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 5",
    )
    .await;
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request("printf ready; sleep 2", false, Some(250)),
        )
        .await;

    assert!(response.running(), "{response:#?}");
    assert_eq!(response.warnings.len(), 1);
    assert_eq!(
        response.warnings[0].wire_code(),
        "exec_session_limit_approaching"
    );
    assert_eq!(
        response.warnings[0].message,
        format!("Target `{DEFAULT_TEST_TARGET}` now has 1 open exec sessions.")
    );
}

#[tokio::test]
async fn exec_start_uses_login_shell_by_default_when_login_is_omitted() {
    let home = tempfile::tempdir().unwrap();
    // Haiku's `/bin/sh` (bash) follows the native Haiku login profile
    // location rather than the traditional Unix `~/.profile` path.
    let profile = if cfg!(target_os = "haiku") {
        let settings = home.path().join("config/settings");
        std::fs::create_dir_all(&settings).unwrap();
        settings.join("profile")
    } else {
        home.path().join(".profile")
    };
    std::fs::write(profile, "export LOGIN_SENTINEL=from_profile\n").unwrap();
    let home_text = home.path().to_string_lossy().into_owned();
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        process_environment_with(&[("HOME", &home_text), ("SHELL", TEST_SHELL)]),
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

    assert_eq!(response.exit_code, Some(0), "{response:#?}");
    assert!(response.output.contains("from_profile"), "{response:#?}");
}

#[cfg(target_os = "macos")]
#[tokio::test]
async fn macos_login_profiles_work_in_pipe_and_pty_modes() {
    let home = tempfile::tempdir().unwrap();
    for profile in [".profile", ".bash_profile", ".zprofile"] {
        std::fs::write(home.path().join(profile), "export LOGIN_SENTINEL=loaded\n").unwrap();
    }
    let home_text = home.path().to_str().unwrap();
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        process_environment_with(&[
            ("HOME", home_text),
            ("ZDOTDIR", home_text),
            ("LOGIN_SENTINEL", "unset"),
        ]),
    )
    .await;

    for shell in ["sh", "/bin/sh", "/bin/bash", "/bin/zsh"] {
        for tty in [false, true] {
            for login in [None, Some(false)] {
                let response = fixture
                    .exec_and_collect::<ExecStartRequest>(
                        "/v1/exec/start",
                        &test_exec_start_request(
                            Some(shell),
                            "printf '%s' \"$LOGIN_SENTINEL\"",
                            tty,
                            Some(COMPLETED_COMMAND_WAIT_MS),
                            login,
                        ),
                    )
                    .await;
                assert_eq!(response.exit_code, Some(0), "{response:#?}");
                assert_eq!(
                    response.output,
                    if login == Some(false) {
                        "unset"
                    } else {
                        "loaded"
                    },
                    "shell={shell}, tty={tty}, login={login:?}"
                );
            }
        }
    }
}

#[tokio::test]
async fn exec_start_rejects_explicit_login_when_disabled_by_config() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "allow_login_shell = false",
    )
    .await;

    let err = fixture
        .rpc_error(
            "/v1/exec/start",
            &unix_start_request_with_login("printf should-not-run", false, Some(250), Some(true)),
        )
        .await;

    assert_eq!(err.wire_code(), "login_shell_disabled");
    assert!(err.message.contains("login shells are disabled"));
}

#[tokio::test]
async fn exec_start_uses_non_login_shell_when_policy_disabled_and_login_is_omitted() {
    let home = tempfile::tempdir().unwrap();
    std::fs::write(
        home.path().join(".profile"),
        "export LOGIN_SENTINEL=from_profile\n",
    )
    .unwrap();
    let home_text = home.path().to_string_lossy().into_owned();
    let fixture = support::spawn::spawn_daemon_with_extra_config_and_process_environment(
        DEFAULT_TEST_TARGET,
        "allow_login_shell = false",
        process_environment_with(&[("HOME", &home_text), ("SHELL", TEST_SHELL)]),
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

    assert_eq!(response.exit_code, Some(0), "{response:#?}");
    assert_eq!(response.output, "");
}

#[tokio::test]
async fn exec_start_rejects_tty_when_disabled_by_config() {
    let fixture =
        support::spawn::spawn_daemon_with_extra_config(DEFAULT_TEST_TARGET, r#"pty = "none""#)
            .await;

    let err = fixture
        .rpc_error(
            "/v1/exec/start",
            &unix_start_request("printf should-not-run", true, Some(250)),
        )
        .await;

    assert_eq!(err.wire_code(), "tty_disabled");
}

#[tokio::test]
async fn exec_start_rejects_cwd_outside_exec_sandbox() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        r#"[sandbox.exec_cwd]
deny = ["/"]
"#,
    )
    .await;

    let err = fixture
        .rpc_error(
            "/v1/exec/start",
            &unix_start_request("printf should-not-run", false, Some(250)),
        )
        .await;

    assert_eq!(err.wire_code(), "sandbox_denied");
    assert!(err.message.contains("exec_cwd access"));
}

#[tokio::test]
async fn env_overlay_is_applied_in_pipe_mode() {
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        env_overlay_environment(),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(ENV_OVERLAY_COMMAND, false, Some(COMPLETED_COMMAND_WAIT_MS)),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, EXPECTED_ENV_OVERLAY_OUTPUT);
}

#[tokio::test]
async fn env_overlay_is_applied_in_pty_mode() {
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        env_overlay_environment(),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(&format!("{ENV_OVERLAY_COMMAND}; sleep 1"), true, Some(250)),
        )
        .await;

    let (exit_code, output) = collect_exec_output_until_exit(&fixture, response).await;
    assert_eq!(exit_code, Some(0));
    assert_eq!(output, EXPECTED_ENV_OVERLAY_OUTPUT);
}

#[tokio::test]
async fn env_overlay_prefers_lang_c_plus_lc_ctype_when_c_utf8_is_unavailable() {
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        process_environment_with(&[(
            "REMOTE_EXEC_TEST_LOCALE_OUTPUT",
            "fr_FR.UTF-8\nen_US.UTF-8\n",
        )]),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "printf '%s|%s|%s' \"$LANG\" \"$LC_CTYPE\" \"$LC_ALL\"",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "C|en_US.UTF-8|");
}

#[tokio::test]
async fn env_overlay_falls_back_to_lang_c_only_when_no_utf8_locale_is_available() {
    let fixture = support::spawn::spawn_daemon_with_process_environment(
        DEFAULT_TEST_TARGET,
        process_environment_with(&[(
            "REMOTE_EXEC_TEST_LOCALE_OUTPUT",
            "C\nPOSIX\nen_US.ISO8859-1\n",
        )]),
    )
    .await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "printf '%s|%s|%s' \"$LANG\" \"$LC_CTYPE\" \"$LC_ALL\"",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "C||");
}

#[tokio::test]
async fn exec_push_preserves_output_larger_than_the_default_preview() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "awk 'BEGIN { for (i = 0; i < 25000; ++i) printf \"x \" }'",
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
async fn exec_push_preserves_complete_output() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "awk 'BEGIN { for (i = 0; i < 100; ++i) printf \"a\" }'",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.original_token_count, Some(25));
    assert_eq!(response.output, "a".repeat(100));
}

#[tokio::test]
async fn exec_push_preserves_trailing_newline() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "printf 'one two\\n'",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert_eq!(response.original_token_count, Some(2));
    assert_eq!(response.output, "one two\n");
}

#[tokio::test]
async fn exec_output_drains_late_output_after_exit() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "(sleep 0.6; printf 'late tail') &",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert!(!response.running());
    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "late tail");
}

#[tokio::test]
async fn normal_nonzero_exec_result_does_not_sweep_redirected_background_work() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    // The child is finite and writes its own marker after result delivery.
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "(sleep 1; printf survived > background-alive) </dev/null >/dev/null 2>&1 & exit 7",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;
    assert!(!response.running());
    assert_eq!(response.exit_code, Some(7));
    tokio::time::timeout(std::time::Duration::from_secs(3), async {
        loop {
            if std::fs::read(fixture.workdir.join("background-alive")).is_ok() {
                break;
            }
            tokio::time::sleep(std::time::Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("normal result collection must leave background work running");
}

#[tokio::test]
async fn root_exit_drain_finishes_even_while_a_child_retains_output() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = std::time::Instant::now();
    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "(sleep 0.6; printf late; sleep 5) & exit 17",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;
    assert!(!response.running());
    assert_eq!(response.exit_code, Some(17));
    assert_eq!(response.output, "late");
    assert!(started.elapsed() >= std::time::Duration::from_millis(2800));
    assert!(started.elapsed() < std::time::Duration::from_secs(5));
}

#[tokio::test]
async fn exec_output_preserves_pipe_mode_output_after_external_pipeline_steps() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let response = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "printf 'marker\\n'; printf 'external\\n' | cat; printf 'done\\n'",
                false,
                Some(COMPLETED_COMMAND_WAIT_MS),
            ),
        )
        .await;

    assert!(!response.running());
    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output, "marker\nexternal\ndone\n");
}

#[tokio::test]
async fn exec_push_preserves_all_pty_output_between_collections() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "sleep 0.4; printf 'one two three four five six'; sleep 30",
                true,
                Some(250),
            ),
        )
        .await;
    assert!(started.running());

    let response = fixture
        .exec_and_collect::<ExecWriteRequest>(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: started
                    .daemon_session_id()
                    .expect("live session")
                    .to_string(),
                chars: "".to_string(),
                collect_wait_ms: Some(5_000),
                pty_size: None,
            },
        )
        .await;

    assert!(response.running());
    assert_eq!(response.original_token_count, Some(7));
    assert_eq!(response.output, "one two three four five six");
}

#[tokio::test]
async fn exec_write_rejects_non_tty_sessions_when_chars_are_present() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request("sleep 1", false, Some(250)),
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
    assert!(
        err.message
            .contains("Input did not match an interrupt command for this non-PTY session"),
        "{}",
        err.message
    );
}

#[tokio::test]
async fn exec_write_round_trips_pty_input_without_echo_assumptions() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "IFS= read -r line; printf '__RESULT__:%s:__END__' \"$line\"",
                true,
                Some(250),
            ),
        )
        .await;

    assert!(started.running());

    let response = fixture
        .exec_and_collect::<ExecWriteRequest>(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: started
                    .daemon_session_id()
                    .expect("live session")
                    .to_string(),
                chars: "ping pong\n".to_string(),
                collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                pty_size: None,
            },
        )
        .await;

    assert_eq!(response.exit_code, Some(0));
    assert!(response.output.contains("__RESULT__:ping pong:__END__"));
}

#[tokio::test]
async fn exec_write_resumes_after_pty_backpressure() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "stty raw -echo; printf ready; sleep 0.5; head -c 262144 | wc -c",
                true,
                Some(250),
            ),
        )
        .await;
    let response = fixture
        .exec_and_collect::<ExecWriteRequest>(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: started.daemon_session_id().unwrap().to_owned(),
                chars: "x".repeat(262144),
                collect_wait_ms: Some(COMPLETED_COMMAND_WAIT_MS),
                pty_size: None,
            },
        )
        .await;
    assert_eq!(response.exit_code, Some(0));
    assert_eq!(response.output.trim(), "262144");
}

#[tokio::test]
async fn exec_write_resizes_pty_before_polling_output() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request(
                "printf ready; IFS= read -r _; stty -a; sleep 30",
                true,
                Some(250),
            ),
        )
        .await;
    assert!(started.running());

    let response = fixture
        .exec_and_collect::<ExecWriteRequest>(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: started
                    .daemon_session_id()
                    .expect("live session")
                    .to_string(),
                chars: "\n".to_string(),
                collect_wait_ms: Some(2_000),
                pty_size: Some(remote_exec_proto::rpc::ExecPtySize {
                    rows: 33,
                    cols: 101,
                }),
            },
        )
        .await;

    assert!(response.running());
    assert!(
        pty_size_output_matches(&response.output, 33, 101),
        "PTY size output did not include resized dimensions: {:?}",
        response.output
    );
}

#[tokio::test]
async fn exec_write_rejects_zero_pty_size() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let started = fixture
        .exec_and_collect::<ExecStartRequest>(
            "/v1/exec/start",
            &unix_start_request("sleep 30", true, Some(250)),
        )
        .await;
    assert!(started.running());

    let err = fixture
        .rpc_error(
            "/v1/exec/write",
            &ExecWriteRequest {
                daemon_session_id: started
                    .daemon_session_id()
                    .expect("live session")
                    .to_string(),
                chars: String::new(),
                collect_wait_ms: Some(250),
                pty_size: Some(remote_exec_proto::rpc::ExecPtySize { rows: 0, cols: 80 }),
            },
        )
        .await;

    assert_eq!(err.wire_code(), "invalid_pty_size");
    assert!(err.message.contains("greater than zero"));
}

#[tokio::test]
async fn exec_write_acknowledges_without_waiting_for_unrelated_output() {
    use remote_exec_proto::rpc::ExecControlResponse;
    use std::time::Duration;
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let mut slow = mux
        .write_request(
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(
                serde_json::from_value(
                    serde_json::to_value(unix_start_request("sleep 30", true, None)).unwrap(),
                )
                .unwrap(),
            ),
        )
        .await;
    let slow_response: ExecControlResponse = read_response_json(&mut slow, MessageKind::ExecOpen)
        .await
        .unwrap();
    crate::support::exec::accept_start(&mut slow).await;
    let slow = slow_response;
    let mut fast = mux
        .write_request(
            MessageKind::ExecOpen,
            &remote_exec_proto::wire_contract::ExecOpen::Start(
                serde_json::from_value(
                    serde_json::to_value(unix_start_request(
                        "read line; printf '%s' \"$line\"",
                        true,
                        None,
                    ))
                    .unwrap(),
                )
                .unwrap(),
            ),
        )
        .await;
    let fast_response: ExecControlResponse = read_response_json(&mut fast, MessageKind::ExecOpen)
        .await
        .unwrap();
    crate::support::exec::accept_start(&mut fast).await;
    let fast = fast_response;
    for (id, chars) in [
        (&slow.daemon_session_id, ""),
        (&fast.daemon_session_id, "ping\n"),
    ] {
        let mut request = mux
            .write_request(
                MessageKind::ExecWriteStart,
                &ExecWriteRequest {
                    daemon_session_id: id.clone(),
                    chars: chars.to_string(),
                    collect_wait_ms: None,
                    pty_size: None,
                },
            )
            .await;
        let ack: ExecControlResponse = tokio::time::timeout(
            Duration::from_secs(1),
            read_response_json(&mut request, MessageKind::ExecWriteStart),
        )
        .await
        .expect("write ACK must be immediate")
        .unwrap();
        assert_eq!(&ack.daemon_session_id, id);
    }
    let mut stream = support::exec::attach(&mux, &fast.daemon_session_id, 0).await;
    let (output, exit) = support::exec::collect_to_exit(&mut stream).await;
    assert!(output.contains("ping"), "{output}");
    assert_eq!(exit.code, 0);
}
