use super::*;

#[cfg(unix)]
const LOCAL_TEST_SHELL: &str = "/bin/sh";
#[cfg(windows)]
const LOCAL_TEST_SHELL: &str = "cmd.exe";

#[cfg(unix)]
const LOCAL_LONG_RUNNING_CMD: &str = "printf ready; sleep 2";
#[cfg(windows)]
const LOCAL_LONG_RUNNING_CMD: &str = "echo ready & ping -n 3 127.0.0.1 >nul";

#[cfg(windows)]
const LOCAL_PIPE_MODE_STDOUT_STDERR_CMD: &str =
    "echo stdout-1&echo stderr-1>&2&echo stdout-2&echo stderr-2>&2";

#[tokio::test]
async fn exec_command_and_write_stdin_work_for_enabled_local_target() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": LOCAL_LONG_RUNNING_CMD,
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 250
            }),
        )
        .await;

    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running local session")
        .to_string();
    assert_eq!(started.structured_content["target"], "local");
    assert!(started.structured_content.get("session_command").is_none());
    assert!(started.text_output().starts_with("Chunk ID:"));

    let polled = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "",
                "yield_time_ms": 5_000
            }),
        )
        .await;

    assert_eq!(polled.structured_content["target"], "local");
    assert!(polled.text_output().starts_with("Chunk ID:"));
    assert!(polled.structured_content.get("session_command").is_none());
    fixture.shutdown().await;
}

#[tokio::test]
async fn exec_command_reports_an_invalid_workdir_with_its_path() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let workdir = fixture.local_workdir().join("missing-workdir");
    let result = fixture
        .call_tool_error_result(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": "true",
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "workdir": workdir,
            }),
        )
        .await;

    assert!(result.is_error);
    assert_eq!(
        result.structured_content["error"]["code"],
        "invalid_workdir"
    );
    assert_eq!(
        result.structured_content["error"]["details"]["reason"],
        "not_found"
    );
    assert_eq!(
        result.structured_content["error"]["details"]["workdir"],
        workdir.to_string_lossy().as_ref()
    );
    assert!(
        result
            .text_output()
            .contains("working directory does not exist")
    );
    assert!(
        result
            .text_output()
            .contains(&workdir.to_string_lossy().to_string())
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn write_stdin_interrupts_a_local_pipe_session() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    #[cfg(unix)]
    let cmd = "trap 'printf interrupted; exit 23' INT; printf ready; while :; do sleep 1; done";
    #[cfg(windows)]
    let cmd = "echo ready & ping -n 30 127.0.0.1 >nul";
    let mut result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target":"local", "cmd":cmd, "shell":LOCAL_TEST_SHELL,
            "login":false, "tty":false, "yield_time_ms":250}),
        )
        .await;
    let id = result.structured_content["session_id"]
        .as_str()
        .unwrap()
        .to_owned();
    if !result.structured_content["output"]
        .as_str()
        .unwrap()
        .contains("ready")
    {
        result = fixture
            .call_tool(
                "write_stdin",
                serde_json::json!({"session_id":id,"yield_time_ms":2000}),
            )
            .await;
    }
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("ready")
    );

    for chars in ["Ctrl+D", "Ctrl+C\n"] {
        let error = fixture
            .call_tool_error_result(
                "write_stdin",
                serde_json::json!({"session_id":id, "chars":chars}),
            )
            .await;
        assert_eq!(
            error.structured_content["error"]["code"],
            "invalid_non_pty_input"
        );
        assert!(
            error
                .text_output()
                .contains("Input did not match an interrupt command for this non-PTY session"),
            "{}",
            error.text_output()
        );
    }
    let result = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id":id, "chars":"^C", "yield_time_ms":3000}),
        )
        .await;
    assert_eq!(result.structured_content["status"], "exited");
    #[cfg(unix)]
    {
        assert_eq!(result.structured_content["exit_code"], 23);
        assert_eq!(result.structured_content["output"], "interrupted");
    }
    #[cfg(windows)]
    assert_ne!(result.structured_content["exit_code"], 0);
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn write_stdin_sends_literal_interrupt_spellings_and_etx_to_the_pty() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let mut result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target":"local",
                "cmd":"stty raw -echo; printf 'READY\n'; od -An -tx1 -N 15",
                "shell":LOCAL_TEST_SHELL,"login":false,"tty":true,"yield_time_ms":250}),
        )
        .await;
    let id = result.structured_content["session_id"]
        .as_str()
        .unwrap()
        .to_owned();
    if !result.structured_content["output"]
        .as_str()
        .unwrap()
        .contains("READY")
    {
        result = fixture
            .call_tool(
                "write_stdin",
                serde_json::json!({"session_id":id,"yield_time_ms":2000}),
            )
            .await;
    }
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("READY")
    );
    for chars in ["^C", "Ctrl+C", "Ctrl-C", "\u{3}"] {
        result = fixture
            .call_tool(
                "write_stdin",
                serde_json::json!({"session_id":id,"chars":chars,
                    "yield_time_ms":if chars == "\u{3}" { 3000 } else { 25 }}),
            )
            .await;
    }
    assert_eq!(result.structured_content["exit_code"], 0);
    let output = result.structured_content["output"].as_str().unwrap();
    assert_eq!(
        output.split_whitespace().collect::<Vec<_>>(),
        [
            "5e", "43", "43", "74", "72", "6c", "2b", "43", "43", "74", "72", "6c", "2d", "43",
            "03"
        ]
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn removing_command_metadata_preserves_a_command_header_printed_by_the_process() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    #[cfg(unix)]
    let cmd = "printf 'Command: printed by the process\\n'";
    #[cfg(windows)]
    let cmd = "echo Command: printed by the process";
    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target":"local", "cmd":cmd, "shell":LOCAL_TEST_SHELL,
            "login":false, "yield_time_ms":5000}),
        )
        .await;
    assert_eq!(
        result.structured_content["output"],
        "Command: printed by the process\n"
    );
    assert!(result.structured_content.get("session_command").is_none());
    assert!(result.text_output().starts_with("Chunk ID:"));
    assert!(
        result
            .text_output()
            .ends_with("Output:\nCommand: printed by the process\n")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn exec_command_uses_local_yield_time_policy_overrides() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        r#"[local.yield_time.exec_command]
default_ms = 3000
max_ms = 3000
min_ms = 3000
"#,
    )
    .await;
    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": LOCAL_LONG_RUNNING_CMD,
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 1
            }),
        )
        .await;

    assert!(result.structured_content["session_id"].is_null());
    assert_eq!(result.structured_content["exit_code"], 0);
    assert!(result.text_output().contains("ready"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn exec_command_local_pipe_mode_preserves_stdout_stderr_order() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    #[cfg(unix)]
    let cmd = "printf 'stdout-1\\n'; printf 'stderr-1\\n' >&2; printf 'stdout-2\\n'; printf 'stderr-2\\n' >&2";
    #[cfg(windows)]
    let cmd = LOCAL_PIPE_MODE_STDOUT_STDERR_CMD;
    let result = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": cmd,
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 10_000
            }),
        )
        .await;

    assert_eq!(result.structured_content["exit_code"], 0);
    #[cfg(unix)]
    assert_eq!(
        result.structured_content["output"],
        serde_json::json!("stdout-1\nstderr-1\nstdout-2\nstderr-2\n")
    );
    #[cfg(windows)]
    assert_eq!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .replace("\r\n", "\n"),
        "stdout-1\nstderr-1\nstdout-2\nstderr-2\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn exec_output_is_archived_and_reports_offsets() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": "printf first; sleep 1.5; printf second",
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 250
            }),
        )
        .await;

    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running local session")
        .to_string();
    assert_eq!(started.structured_content["status"], "running");
    let output_path = started.structured_content["output_path"]
        .as_str()
        .expect("transcript path")
        .to_string();
    assert_eq!(session_id.len(), 21);
    assert_eq!(
        std::path::Path::new(&output_path)
            .file_stem()
            .unwrap()
            .to_str()
            .unwrap(),
        session_id,
        "the transcript filename must match its public session ID"
    );
    assert!(
        std::path::Path::new(&output_path).exists(),
        "transcript should exist at {output_path}"
    );
    assert!(started.structured_content["total_bytes"].as_u64().unwrap() >= 5);

    let mut polled = started;
    for _ in 0..20 {
        polled = fixture
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "chars": "",
                    "yield_time_ms": 1000
                }),
            )
            .await;
        if polled.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(polled.structured_content["status"], "exited");
    assert_eq!(polled.structured_content["exit_code"], 0);
    assert_eq!(polled.structured_content["gap"], false);
    let total = polled.structured_content["total_bytes"].as_u64().unwrap();
    let next = polled.structured_content["next_offset"].as_u64().unwrap();
    assert!(
        next <= total,
        "next_offset {next} must not exceed total {total}"
    );
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert!(transcript.contains("first"), "transcript: {transcript}");
    assert!(transcript.contains("second"), "transcript: {transcript}");
    fixture.shutdown().await;
}

#[tokio::test]
async fn streamed_output_preserves_pipe_order_and_never_repeats() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": "local",
                "cmd": "printf 'one\\n'; printf 'two\\n' >&2; sleep 0.5; printf 'three\\n'; printf 'four\\n' >&2",
                "shell": LOCAL_TEST_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running local session")
        .to_string();

    let mut collected = started.structured_content["output"]
        .as_str()
        .unwrap_or_default()
        .to_string();
    let mut final_poll = started;
    for _ in 0..20 {
        final_poll = fixture
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "chars": "",
                    "yield_time_ms": 1000
                }),
            )
            .await;
        collected.push_str(
            final_poll.structured_content["output"]
                .as_str()
                .unwrap_or_default(),
        );
        if final_poll.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(final_poll.structured_content["exit_code"], 0);
    let positions: Vec<usize> = ["one", "two", "three", "four"]
        .iter()
        .map(|marker| {
            collected
                .find(marker)
                .unwrap_or_else(|| panic!("missing {marker}: {collected}"))
        })
        .collect();
    assert!(
        positions.windows(2).all(|pair| pair[0] < pair[1]),
        "out of order: {collected}"
    );
    for marker in ["one", "two", "three", "four"] {
        assert_eq!(
            collected.matches(marker).count(),
            1,
            "{marker} repeated in {collected}"
        );
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn broker_previews_pushed_output_and_keeps_the_full_transcript() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    for (tokens, expected_count) in [(None, 12_500), (Some(15), 25), (Some(0), 25)] {
        let bytes = if tokens.is_none() { 50_000 } else { 100 };
        let mut input = serde_json::json!({"target": "local", "shell": "/bin/sh", "login": false,
            "cmd": format!("head -c {bytes} /dev/zero | tr '\\0' a"), "yield_time_ms": 5000});
        if let Some(tokens) = tokens {
            input["max_output_tokens"] = tokens.into();
        }
        let result = fixture.call_tool("exec_command", input).await;
        assert_eq!(result.structured_content["exit_code"], 0);
        assert_eq!(
            result.structured_content["original_token_count"],
            expected_count
        );
        let preview = result.structured_content["output"].as_str().unwrap();
        if tokens == Some(0) {
            assert!(preview.is_empty());
        } else {
            assert!(
                preview.contains("bytes omitted") && preview.contains("full output:"),
                "preview length {} for {bytes} output bytes",
                preview.len()
            );
        }
        let path = result.structured_content["output_path"].as_str().unwrap();
        assert_eq!(std::fs::read(path).unwrap(), vec![b'a'; bytes]);
        assert_eq!(result.structured_content["next_offset"], bytes);
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn write_stdin_waits_for_its_budget_while_the_session_is_running() {
    use std::time::{Duration, Instant};

    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.yield_time.write_stdin_poll]\ndefault_ms = 600\nmin_ms = 300\nmax_ms = 1000\n",
    )
    .await;
    let started = fixture.call_tool("exec_command", serde_json::json!({
        "target": "local", "cmd": "read line; printf 'received:%s' \"$line\"; while [ ! -f release-output ]; do sleep 0.02; done; printf buffered; while [ ! -f release-more ]; do sleep 0.02; done; printf more; read finish; printf final",
        "shell": "/bin/sh", "login": false, "tty": true, "yield_time_ms": 250
    })).await;
    let id = started.structured_content["session_id"].as_str().unwrap();
    let began = Instant::now();
    let written = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id": id, "chars": "ping\n", "yield_time_ms": 500}),
        )
        .await;
    assert!(began.elapsed() >= Duration::from_millis(500));
    assert!(
        written.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("received:ping")
    );
    assert!(written.structured_content["session_id"].is_string());
    let delivered = written.structured_content["next_offset"].as_u64().unwrap();
    tokio::fs::write(fixture.local_workdir().join("release-output"), b"release")
        .await
        .unwrap();
    // The private session checkpoint proves the pushed bytes reached the
    // broker without consuming them through a caller fetch.
    support::exec_observation::wait_for_session_record(
        &fixture,
        id,
        |record| record["captured_through"].as_u64().unwrap_or(0) >= delivered + 8,
        "the gated second output must be captured before polling",
    )
    .await;
    let began = Instant::now();
    let buffered = tokio::time::timeout(
        Duration::from_secs(5),
        fixture.call_tool(
            "write_stdin",
            serde_json::json!({"session_id": id, "chars": "", "yield_time_ms": 1}),
        ),
    )
    .await
    .unwrap();
    assert!(began.elapsed() >= Duration::from_millis(300));
    assert_eq!(buffered.structured_content["output"], "buffered");
    assert_eq!(buffered.structured_content["status"], "running");

    let began = Instant::now();
    let more = {
        let poll = fixture.call_tool(
            "write_stdin",
            serde_json::json!({"session_id": id, "yield_time_ms": 30000}),
        );
        tokio::pin!(poll);
        tokio::select! {
            result = &mut poll => panic!("poll returned before more output: {}", result.text_output()),
            _ = tokio::time::sleep(Duration::from_millis(100)) => {}
        }
        tokio::fs::write(fixture.local_workdir().join("release-more"), b"release")
            .await
            .unwrap();
        tokio::time::timeout(Duration::from_secs(5), poll)
            .await
            .expect("the configured maximum must cap the requested 30s wait")
    };
    assert!(began.elapsed() >= Duration::from_secs(1));
    assert_eq!(more.structured_content["output"], "more");
    assert_eq!(more.structured_content["status"], "running");

    let finished = tokio::time::timeout(
        Duration::from_secs(5),
        fixture.call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": id, "chars": "done\n", "yield_time_ms": 30000,
            }),
        ),
    )
    .await
    .expect("exit must end the 30s wait");
    assert_eq!(finished.structured_content["exit_code"], 0);
    assert!(
        finished.structured_content["output"]
            .as_str()
            .unwrap()
            .ends_with("final")
    );
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn broker_applies_default_and_maximum_output_wait_policy() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.yield_time.exec_command]\ndefault_ms = 300\nmin_ms = 100\nmax_ms = 400\n",
    )
    .await;
    for (requested, minimum) in [(None, 250), (Some(10000), 350)] {
        let mut input = serde_json::json!({"target": "local", "cmd": "read release", "shell": "/bin/sh", "login": false, "tty": true});
        if let Some(requested) = requested {
            input["yield_time_ms"] = requested.into();
        }
        let began = std::time::Instant::now();
        let result = tokio::time::timeout(
            std::time::Duration::from_secs(5),
            fixture.call_tool("exec_command", input),
        )
        .await
        .expect("the configured maximum must cap the requested 10s wait");
        assert!(
            began.elapsed() >= std::time::Duration::from_millis(minimum),
            "requested {requested:?}, elapsed {:?}, {}",
            began.elapsed(),
            result.text_output()
        );
        assert_eq!(result.structured_content["status"], "running");
        let finished = fixture.call_tool("write_stdin", serde_json::json!({
            "session_id": result.structured_content["session_id"], "chars": "release\n", "yield_time_ms": 5000,
        })).await;
        assert_eq!(finished.structured_content["exit_code"], 0);
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn control_error_after_exit_keeps_unfetched_terminal_output() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let started = fixture.call_tool("exec_command", serde_json::json!({"target": "local", "cmd": "while [ ! -f release-exit ]; do sleep 0.02; done; printf final; exit 7", "shell": "/bin/sh", "login": false, "yield_time_ms": 250})).await;
    let id = started.structured_content["session_id"].as_str().unwrap();
    tokio::fs::write(fixture.local_workdir().join("release-exit"), b"release")
        .await
        .unwrap();
    support::exec_observation::wait_for_session_record(
        &fixture,
        id,
        |record| record["completion"]["kind"] == "captured",
        "process terminal must be published before rejected input",
    )
    .await;
    let error = fixture
        .call_tool_error_result(
            "write_stdin",
            serde_json::json!({"session_id": id, "chars": "Ctrl+C"}),
        )
        .await;
    assert_eq!(
        error.structured_content["error"]["code"],
        "exec_session_exited",
        "{}",
        error.text_output()
    );
    assert!(
        error
            .text_output()
            .contains("The process has already exited."),
        "{}",
        error.text_output()
    );
    let tail = fixture
        .call_tool("write_stdin", serde_json::json!({"session_id": id}))
        .await;
    assert_eq!(tail.structured_content["output"], "final");
    assert_eq!(tail.structured_content["exit_code"], 7);
    assert!(tail.structured_content["session_id"].is_null());
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn completed_undelivered_session_survives_restart_after_its_archive_expires() {
    use std::time::Duration;
    use support::broker_process::BrokerProcess;
    use support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};

    let fixture = support::spawners::spawn_broker_config_local_only().await;
    let mut config: toml::Table =
        toml::from_str(&std::fs::read_to_string(&fixture.config_path).unwrap()).unwrap();
    config
        .get_mut("exec_output")
        .unwrap()
        .as_table_mut()
        .unwrap()
        .insert("ttl".into(), toml::Value::String("1s".into()));
    std::fs::write(&fixture.config_path, toml::to_string(&config).unwrap()).unwrap();
    let mut broker = BrokerProcess::spawn(
        &fixture.config_path,
        &fixture._tempdir.path().join("before-expiration.log"),
    )
    .await;
    let started = broker
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": "local", "cmd": "while [ ! -e finish ]; do sleep 0.02; done; printf finished; exit 7",
                "shell": "/bin/sh", "login": false, "tty": false, "yield_time_ms": 50,
            }),
        )
        .await
        .unwrap();
    assert!(!started.is_error, "{}", started.text_output());
    let session_id = started.structured_content["session_id"].as_str().unwrap();
    let path =
        std::path::PathBuf::from(started.structured_content["output_path"].as_str().unwrap());
    std::fs::write(fixture._tempdir.path().join("local-work/finish"), b"").unwrap();
    let state_dir = remote_exec_broker::BrokerConfig::load(&fixture.config_path)
        .await
        .unwrap()
        .state_dir();
    assert_eq!(
        poll_until_ready(
            Duration::from_secs(5),
            Duration::from_millis(10),
            || async {
                std::fs::read(state_dir.join("sessions.tlv"))
                    .ok()
                    .and_then(|bytes| {
                        remote_exec_test_support::store_fixture::sessions(&bytes).ok()
                    })
                    .is_some_and(|state| {
                        state["sessions"][session_id]["completion"]["kind"] == "captured"
                            && state["sessions"][session_id]["delivery"]["through_offset"] == 0
                    })
            },
            || false,
        )
        .await,
        ReadinessWaitOutcome::Ready,
        "the source must finish and checkpoint its result without delivering output",
    );
    broker.close().await.unwrap();

    tokio::time::sleep(Duration::from_millis(1100)).await;
    let mut broker = BrokerProcess::spawn(
        &fixture.config_path,
        &fixture._tempdir.path().join("after-expiration.log"),
    )
    .await;
    let result = broker
        .call_tool(
            "write_stdin",
            &serde_json::json!({
                "session_id": session_id, "chars": "", "yield_time_ms": 1,
            }),
        )
        .await
        .unwrap();
    assert!(!result.is_error, "{}", result.text_output());
    assert_eq!(result.structured_content["status"], "exited");
    assert_eq!(result.structured_content["exit_code"], 7);
    assert_eq!(result.structured_content["output"], "");
    assert_eq!(result.structured_content["gap"], true);
    assert_eq!(result.structured_content["next_offset"], 8);
    assert_eq!(result.structured_content["earliest_offset"], 8);
    assert!(result.structured_content["output_path"].is_null());
    assert!(
        !path.exists(),
        "expired output must not be recreated by polling"
    );
    assert!(!path.with_extension("tlv").exists());
    broker.close().await.unwrap();
}
