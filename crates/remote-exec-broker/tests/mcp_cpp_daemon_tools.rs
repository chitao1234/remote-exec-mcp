#[path = "support/mod.rs"]
mod support;

use std::time::{Duration, Instant};

use image::{ImageBuffer, Rgba};
use remote_exec_broker::ToolResponse;
use support::cpp_daemon::{CPP_TARGET, CppDaemonBrokerFixture};

const FAST_YIELD_DAEMON_CONFIG: &str = "yield_time_exec_command_default_ms = 1\n\
yield_time_exec_command_max_ms = 5000\n\
yield_time_exec_command_min_ms = 1\n\
yield_time_write_stdin_poll_default_ms = 1\n\
yield_time_write_stdin_poll_max_ms = 5000\n\
yield_time_write_stdin_poll_min_ms = 1\n\
yield_time_write_stdin_input_default_ms = 1\n\
yield_time_write_stdin_input_max_ms = 5000\n\
yield_time_write_stdin_input_min_ms = 1\n";

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn patch_size_errors_preserve_completed_paths_and_allow_large_file_deletion() {
    let fixture = CppDaemonBrokerFixture::spawn().await;
    let oversized = fixture.daemon_workdir().join("oversized.txt");
    std::fs::File::create(&oversized)
        .unwrap()
        .set_len(16 * 1024 * 1024 + 1)
        .unwrap();
    let rejected = fixture.client.call_tool("apply_patch", &serde_json::json!({
        "target": CPP_TARGET,
        "input": "*** Begin Patch\n*** Add File: first.txt\n+kept\n*** Update File: oversized.txt\n@@\n-old\n+new\n*** End Patch\n",
    })).await.unwrap();
    assert_tool_error(&rejected, "patch_limit_exceeded");
    assert_eq!(
        rejected.structured_content["error"]["details"]["updated_paths"],
        serde_json::json!(["A first.txt"])
    );
    assert!(rejected.text_output().contains("A first.txt"));
    assert_eq!(
        std::fs::read_to_string(fixture.daemon_workdir().join("first.txt")).unwrap(),
        "kept\n"
    );
    assert_eq!(
        std::fs::metadata(&oversized).unwrap().len(),
        16 * 1024 * 1024 + 1
    );
    let deleted = fixture
        .client
        .call_tool(
            "apply_patch",
            &serde_json::json!({
                "target": CPP_TARGET,
                "input": "*** Begin Patch\n*** Delete File: oversized.txt\n*** End Patch\n",
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&deleted, "apply_patch");
    assert!(!oversized.exists());
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn public_tools_smoke_against_real_cpp_daemon() {
    let fixture =
        CppDaemonBrokerFixture::spawn_mux_with_daemon_config(FAST_YIELD_DAEMON_CONFIG).await;

    let supports_pty = assert_list_targets_smoke(&fixture).await;
    assert_exec_command_smoke(&fixture).await;
    assert_write_stdin_smoke(&fixture, supports_pty).await;
    assert_apply_patch_smoke(&fixture).await;
    assert_view_image_smoke(&fixture).await;
    assert_transfer_files_smoke(&fixture).await;
    fixture.shutdown().await;
}

async fn assert_list_targets_smoke(fixture: &CppDaemonBrokerFixture) -> bool {
    fixture.wait_for_metadata().await;
    let result = fixture
        .client
        .call_tool("list_targets", &serde_json::json!({}))
        .await
        .unwrap();
    assert_tool_ok(&result, "list_targets");

    let targets = result.structured_content["targets"].as_array().unwrap();
    let target = targets
        .iter()
        .find(|target| target["name"] == CPP_TARGET)
        .expect("C++ daemon target should be listed");
    assert_eq!(target["healthy"], true);
    let daemon_info = &target["daemon_info"];
    #[cfg(target_os = "macos")]
    {
        assert_eq!(daemon_info["platform"], "macos");
        assert_eq!(daemon_info["arch"], std::env::consts::ARCH);
    }
    #[cfg(not(windows))]
    assert_eq!(daemon_info["supports_pty"], true);
    #[cfg(windows)]
    assert!(daemon_info["supports_pty"].as_bool().is_some());
    assert_eq!(daemon_info["supports_port_forward"], true);
    assert!(daemon_info.get("port_forward_protocol_version").is_none());
    daemon_info["supports_pty"].as_bool().unwrap()
}

async fn assert_exec_command_smoke(fixture: &CppDaemonBrokerFixture) {
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": echo_command(),
                "shell": test_shell(),
                "login": false,
                "tty": false,
                "yield_time_ms": 5000
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "exec_command");
    assert_eq!(result.structured_content["target"], CPP_TARGET);
    assert_eq!(result.structured_content["exit_code"], 0);
    assert!(result.structured_content["session_id"].is_null());
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("cpp-smoke"),
        "unexpected exec output: {}",
        result.text_output()
    );

    #[cfg(target_os = "macos")]
    {
        let result = fixture
            .client
            .call_tool(
                "exec_command",
                &serde_json::json!({
                    "target": CPP_TARGET,
                    "cmd": "locale charmap; value='é'; printf '%s\\n' \"${#value}\"",
                    "shell": "/bin/sh",
                    "login": false,
                    "yield_time_ms": 5000
                }),
            )
            .await
            .unwrap();
        assert_tool_ok(&result, "exec_command UTF-8 locale");
        assert_eq!(result.structured_content["exit_code"], 0);
        assert_eq!(result.structured_content["output"], "UTF-8\n1\n");
    }
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn reverse_registration_preserves_control_characters_in_the_target() {
    let target = "builder\twith\rcarriage\u{7}\u{c}controls\\and\"quotes";
    let fixture = support::cpp_daemon::CppReverseBrokerFixture::spawn_with_target(target).await;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": target,
                "cmd": "printf reverse-tlv-ok",
                "yield_time_ms": 5000,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(
        &result,
        "exec through a reverse target containing control characters",
    );
    assert_eq!(result.structured_content["target"], target);
    assert_eq!(result.structured_content["output"], "reverse-tlv-ok");
    assert_eq!(result.structured_content["exit_code"], 0);
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn exec_drains_late_output_before_reporting_exit() {
    let fixture =
        CppDaemonBrokerFixture::spawn_mux_with_daemon_config(FAST_YIELD_DAEMON_CONFIG).await;
    // The shell exits before its child closes stdout, leaving an exited process
    // whose session must remain pollable until the child's output is drained.
    let mut result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "printf 'before-exit\\n'; (sleep 0.6; printf 'after-exit\\n') & exit 7",
                "shell": test_shell(),
                "login": false,
                "tty": false,
                "yield_time_ms": 1
            }),
        )
        .await
        .unwrap();
    let mut output = String::new();
    let started_at = Instant::now();
    loop {
        assert_tool_ok(&result, "exec with late output");
        output.push_str(result.structured_content["output"].as_str().unwrap());
        let Some(session_id) = result.structured_content["session_id"].as_str() else {
            assert_eq!(result.structured_content["exit_code"], 7);
            break;
        };
        assert!(result.structured_content["exit_code"].is_null());
        assert!(started_at.elapsed() < Duration::from_secs(10));
        result = fixture
            .client
            .call_tool(
                "write_stdin",
                &serde_json::json!({
                    "target": CPP_TARGET,
                    "session_id": session_id,
                    "chars": "",
                    "yield_time_ms": 10
                }),
            )
            .await
            .unwrap();
    }
    assert_eq!(output, "before-exit\nafter-exit\n");
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn normal_exec_release_preserves_background_processes_and_bounds_drain() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let directory = fixture.daemon_workdir();
    // Both children have finite test-owned lifetimes. A redirected background
    // child must survive result delivery, release, and daemon shutdown.
    let script = "(sleep 1; printf alive > survived; sleep 4) </dev/null >/dev/null 2>&1 & exit 7";
    let response = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET, "cmd": script, "shell": "/bin/sh", "login": false,
                "tty": false, "yield_time_ms": 5000,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&response, "normal background exec");
    assert_eq!(response.structured_content["exit_code"], 7);
    assert!(response.structured_content["session_id"].is_null());
    tokio::time::timeout(Duration::from_secs(3), async {
        while !directory.join("survived").exists() {
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("normal release must leave the redirected background child alive");
    assert_eq!(std::fs::read(directory.join("survived")).unwrap(), b"alive");

    let started = Instant::now();
    let response = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "(printf early; sleep 0.6; printf late; sleep 5) & exit 17",
                "shell": "/bin/sh", "login": false, "tty": false, "yield_time_ms": 5000,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&response, "fixed post-exit drain");
    assert_eq!(response.structured_content["exit_code"], 17);
    assert!(response.structured_content["session_id"].is_null());
    assert_eq!(response.structured_content["output"], "earlylate");
    assert!(started.elapsed() >= Duration::from_millis(2700));
    assert!(started.elapsed() < Duration::from_secs(5));
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn exec_completes_when_output_closes_before_process_exit() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "printf 'final-output\\n'; exec 1>&- 2>&-; sleep 0.2; exit 7",
                "shell": test_shell(),
                "login": false,
                "tty": false,
                "yield_time_ms": 5000
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "exec_command with output closed before exit");
    assert!(result.structured_content["session_id"].is_null());
    assert_eq!(result.structured_content["exit_code"], 7);
    assert_eq!(result.structured_content["output"], "final-output\n");
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_pty_preserves_nonzero_exit_status() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "printf 'pty-final\\n'; exit 7",
                "shell": test_shell(),
                "login": false,
                "tty": true,
                "yield_time_ms": 5000
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "exec_command with nonzero PTY exit");
    assert!(result.structured_content["session_id"].is_null());
    assert_eq!(result.structured_content["exit_code"], 7);
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("pty-final")
    );
    fixture.shutdown().await;
}

#[cfg(windows)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn exec_captures_stdout_and_stderr_from_an_external_windows_process() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    // The inner cmd.exe is an external process. Echo in the daemon's immediate
    // shell still works with DETACHED_PROCESS and would miss this regression.
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "cmd.exe /D /S /C \"echo external-stdout&echo external-stderr 1>&2&exit /b 17\"",
                "shell": "cmd.exe",
                "login": false,
                "tty": false,
                "yield_time_ms": 5000,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "exec_command with external Windows stdout/stderr");
    assert!(result.structured_content["session_id"].is_null());
    assert_eq!(result.structured_content["exit_code"], 17);
    let output = result.structured_content["output"].as_str().unwrap();
    assert_eq!(output.matches("external-stdout").count(), 1, "{output:?}");
    assert_eq!(output.matches("external-stderr").count(), 1, "{output:?}");
    fixture.shutdown().await;
}

#[cfg(windows)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn exec_accepts_a_custom_windows_shell_executable_name() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = std::env::var_os("COMSPEC").expect("Windows test host should provide COMSPEC");
    let shell = fixture.daemon_workdir().join("custom shell.exe");
    std::fs::copy(source, &shell).unwrap();
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "echo custom-shell-ok",
                "shell": shell.display().to_string(),
                "login": false,
                "yield_time_ms": 5000
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "exec_command with custom shell");
    assert!(result.structured_content["session_id"].is_null());
    assert_eq!(result.structured_content["exit_code"], 0);
    assert!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .contains("custom-shell-ok")
    );
    fixture.shutdown().await;
}

async fn assert_write_stdin_smoke(fixture: &CppDaemonBrokerFixture, supports_pty: bool) {
    if !supports_pty {
        let unsupported = fixture
            .client
            .call_tool(
                "exec_command",
                &serde_json::json!({
                    "target": CPP_TARGET,
                    "cmd": stdin_command(),
                    "shell": test_shell(),
                    "login": false,
                    "tty": true,
                    "yield_time_ms": 1,
                }),
            )
            .await
            .unwrap();
        assert!(unsupported.is_error, "{}", unsupported.text_output());
        assert_eq!(
            unsupported.structured_content["error"]["code"],
            "tty_unsupported"
        );
        return;
    }
    let started = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": stdin_command(),
                "shell": test_shell(),
                "login": false,
                "tty": true,
                "yield_time_ms": 1
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&started, "exec_command");
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("stdin smoke command should keep a running session")
        .to_string();

    let mut response = fixture
        .client
        .call_tool(
            "write_stdin",
            &serde_json::json!({
                "session_id": session_id,
                "target": CPP_TARGET,
                "chars": stdin_payload(),
                "yield_time_ms": 5000
            }),
        )
        .await
        .unwrap();
    let started_at = Instant::now();
    loop {
        assert_tool_ok(&response, "write_stdin");
        let output = response.structured_content["output"]
            .as_str()
            .unwrap_or_default();
        if output.contains("input:hello-from-stdin") {
            assert_eq!(response.structured_content["target"], CPP_TARGET);
            return;
        }
        if response.structured_content["exit_code"].is_number() {
            panic!("stdin smoke command completed without expected output: {output:?}");
        }
        if started_at.elapsed() >= Duration::from_secs(5) {
            panic!("stdin smoke command did not echo input; last output={output:?}");
        }
        response = fixture
            .client
            .call_tool(
                "write_stdin",
                &serde_json::json!({
                    "session_id": session_id,
                    "target": CPP_TARGET,
                    "chars": "",
                    "yield_time_ms": 100
                }),
            )
            .await
            .unwrap();
    }
}

async fn assert_apply_patch_smoke(fixture: &CppDaemonBrokerFixture) {
    let result = fixture
        .client
        .call_tool(
            "apply_patch",
            &serde_json::json!({
                "target": CPP_TARGET,
                "input": "*** Begin Patch\n*** Add File: patched-via-public-tool.txt\n+patched via public tool\n*** End Patch\n",
                "workdir": fixture.daemon_workdir().display().to_string()
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "apply_patch");
    assert!(
        result
            .text_output()
            .contains("Success. Updated the following files:"),
        "unexpected apply_patch output: {}",
        result.text_output()
    );
    assert_eq!(
        std::fs::read_to_string(fixture.daemon_workdir().join("patched-via-public-tool.txt"))
            .unwrap(),
        "patched via public tool\n"
    );
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_patch_applies_the_daemon_write_sandbox() {
    let allowed = tempfile::tempdir().unwrap();
    let extra = format!("sandbox_write_allow = {}\n", allowed.path().display());
    let fixture = CppDaemonBrokerFixture::spawn_mux_with_daemon_config(&extra).await;

    let result = fixture
        .client
        .call_tool(
            "apply_patch",
            &serde_json::json!({
                "target": CPP_TARGET,
                "input": "*** Begin Patch\n*** Add File: denied.txt\n+x\n*** End Patch\n",
                "workdir": fixture.daemon_workdir().display().to_string()
            }),
        )
        .await
        .unwrap();

    assert_tool_error(&result, "sandbox_denied");
    assert!(!fixture.daemon_workdir().join("denied.txt").exists());
    fixture.shutdown().await;
}

async fn assert_view_image_smoke(fixture: &CppDaemonBrokerFixture) {
    let image_path = fixture.daemon_workdir().join("chart.png");
    let image = ImageBuffer::<Rgba<u8>, _>::from_pixel(2, 2, Rgba([0, 128, 255, 255]));
    image.save(&image_path).unwrap();

    let result = fixture
        .client
        .call_tool(
            "view_image",
            &serde_json::json!({
                "target": CPP_TARGET,
                "path": image_path.display().to_string(),
                "detail": "original"
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "view_image");
    assert_eq!(result.structured_content, serde_json::Value::Null);
    assert_eq!(result.raw_content.len(), 1);
    assert_eq!(result.raw_content[0]["type"], "input_image");
    assert!(
        result.raw_content[0]["image_url"]
            .as_str()
            .unwrap()
            .starts_with("data:image/png;base64,")
    );
}

async fn assert_transfer_files_smoke(fixture: &CppDaemonBrokerFixture) {
    let local_source = fixture.local_workdir().join("local-source.txt");
    let remote_destination = fixture.daemon_workdir().join("remote-copy.txt");
    std::fs::write(&local_source, "local to cpp\n").unwrap();

    let local_to_cpp = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {
                    "target": "local",
                    "path": local_source.display().to_string()
                },
                "destination": {
                    "target": CPP_TARGET,
                    "path": remote_destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": true
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&local_to_cpp, "transfer_files");
    assert_eq!(
        std::fs::read_to_string(&remote_destination).unwrap(),
        "local to cpp\n"
    );
    assert_eq!(
        local_to_cpp.structured_content["resolved_destination"]["target"],
        CPP_TARGET
    );

    let remote_source = fixture.daemon_workdir().join("remote-source.txt");
    let local_destination = fixture.local_workdir().join("local-copy.txt");
    std::fs::write(&remote_source, "cpp to local\n").unwrap();

    let cpp_to_local = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {
                    "target": CPP_TARGET,
                    "path": remote_source.display().to_string()
                },
                "destination": {
                    "target": "local",
                    "path": local_destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": true
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&cpp_to_local, "transfer_files");
    assert_eq!(
        std::fs::read_to_string(&local_destination).unwrap(),
        "cpp to local\n"
    );
    assert_eq!(
        cpp_to_local.structured_content["source"]["target"],
        CPP_TARGET
    );
}

fn assert_tool_ok(result: &ToolResponse, tool: &str) {
    assert!(!result.is_error, "{tool} failed: {}", result.text_output());
}

const CPP_HIDDEN_FILE_TOOLS_BROKER_CONFIG: &str = "[tools.file]\n\
read = true\n\
write = true\n\
edit = true\n\
default_read_limit_lines = 20\n\
max_read_limit_lines = 200\n\
max_read_bytes = 1048576\n";

async fn file_tools_fixture() -> CppDaemonBrokerFixture {
    CppDaemonBrokerFixture::spawn_mux_with_broker_config(CPP_HIDDEN_FILE_TOOLS_BROKER_CONFIG).await
}

async fn file_tool(
    fixture: &CppDaemonBrokerFixture,
    tool: &str,
    arguments: serde_json::Value,
) -> ToolResponse {
    let mut arguments = arguments.as_object().expect("file tool object").clone();
    arguments.insert("target".into(), CPP_TARGET.into());
    fixture.client.call_tool(tool, &arguments).await.unwrap()
}

fn assert_tool_error(result: &ToolResponse, code: &str) {
    assert!(result.is_error, "expected {code}: {}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["code"],
        code,
        "{}",
        result.text_output()
    );
}

/// Keep the real write/read/edit workflow together, with error contracts in
/// separate tests so a failed rejection identifies the behavior that regressed.
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn hidden_file_tools_work_against_real_cpp_daemon() {
    let fixture = file_tools_fixture().await;
    fixture.wait_for_metadata().await;
    let targets = fixture
        .client
        .call_tool("list_targets", &serde_json::json!({}))
        .await
        .unwrap();
    assert_tool_ok(&targets, "list_targets");
    let target = targets.structured_content["targets"]
        .as_array()
        .unwrap()
        .iter()
        .find(|target| target["name"] == CPP_TARGET)
        .expect("C++ target metadata");
    assert_eq!(target["daemon_info"]["supports_file_tools"], true);

    let write = file_tool(
        &fixture,
        "write",
        serde_json::json!({
            "file_path": "cpp-file-tool.txt", "content": "alpha\nbeta\nalpha\n",
        }),
    )
    .await;
    assert_tool_ok(&write, "write");
    assert!(
        write.text_output().contains("created"),
        "{}",
        write.text_output()
    );

    let read = file_tool(
        &fixture,
        "read",
        serde_json::json!({
            "file_path": "cpp-file-tool.txt", "limit": 2,
        }),
    )
    .await;
    assert_tool_ok(&read, "read");
    assert!(
        read.text_output().contains("1: alpha") && read.text_output().contains("2: beta"),
        "{}",
        read.text_output()
    );

    let edit = file_tool(&fixture, "edit", serde_json::json!({
        "file_path": "cpp-file-tool.txt", "old_string": "alpha", "new_string": "gamma", "replace_all": true,
    })).await;
    assert_tool_ok(&edit, "edit");
    assert!(
        edit.text_output().contains("2 replacements"),
        "{}",
        edit.text_output()
    );

    let reread = file_tool(
        &fixture,
        "read",
        serde_json::json!({
            "file_path": "cpp-file-tool.txt", "limit": 10,
        }),
    )
    .await;
    assert_tool_ok(&reread, "read");
    assert!(
        reread.text_output().contains("1: gamma")
            && reread.text_output().contains("3: gamma")
            && !reread.text_output().contains("alpha"),
        "{}",
        reread.text_output()
    );
    assert_eq!(
        std::fs::read_to_string(fixture.daemon_workdir().join("cpp-file-tool.txt")).unwrap(),
        "gamma\nbeta\ngamma\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_file_tools_stream_content_larger_than_an_rpc_envelope() {
    let config = CPP_HIDDEN_FILE_TOOLS_BROKER_CONFIG
        .replace("max_read_bytes = 1048576", "max_read_bytes = 16777216");
    let fixture = CppDaemonBrokerFixture::spawn_mux_with_broker_config(&config).await;
    let mut content = "x".repeat(9 * 1024 * 1024);
    content.push_str("\nstreamed-tail-λ\n");
    let write = file_tool(
        &fixture,
        "write",
        serde_json::json!({"file_path": "large.txt", "content": content}),
    )
    .await;
    assert_tool_ok(&write, "large streamed write");
    assert_eq!(
        std::fs::read_to_string(fixture.daemon_workdir().join("large.txt")).unwrap(),
        content
    );

    let read = file_tool(
        &fixture,
        "read",
        serde_json::json!({"file_path": "large.txt", "limit": 2}),
    )
    .await;
    assert_tool_ok(&read, "large streamed read");
    assert!(read.text_output().len() > 9 * 1024 * 1024);
    assert!(read.text_output().starts_with("1: xxx"));
    assert!(read.text_output().contains("2: streamed-tail-λ"));

    let edit = file_tool(
        &fixture,
        "edit",
        serde_json::json!({
            "file_path": "large.txt", "old_string": "streamed-tail-λ", "new_string": "edited-tail-λ",
        }),
    )
    .await;
    assert_tool_ok(&edit, "edit streamed file");
    let tail = file_tool(
        &fixture,
        "read",
        serde_json::json!({"file_path": "large.txt", "offset": 2, "limit": 1}),
    )
    .await;
    assert_tool_ok(&tail, "read edited tail");
    assert!(tail.text_output().contains("2: edited-tail-λ"));
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_file_read_limits_the_selected_page_instead_of_the_source_file() {
    use std::io::Write;

    let fixture = file_tools_fixture().await;
    let path = fixture.daemon_workdir().join("large-log.txt");
    let mut file = std::fs::File::create(&path).unwrap();
    file.write_all(b"first\nsecond\n").unwrap();
    file.set_len(16 * 1024 * 1024).unwrap();
    drop(file);
    let result = file_tool(
        &fixture,
        "read",
        serde_json::json!({"file_path": "large-log.txt", "limit": 2}),
    )
    .await;
    assert_tool_ok(&result, "small page from large file");
    assert!(result.text_output().contains("1: first\n2: second\n"));
    assert!(result.text_output().len() < 1024);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a C++ daemon built with text encoding support; run with --ignored"]
async fn cpp_legacy_encoding_probe_streams_large_reads_and_preserves_overwrite_encoding() {
    let fixture = CppDaemonBrokerFixture::spawn_with_daemon_and_broker_config(
        "experimental_apply_patch_target_encoding_autodetect = true\n",
        CPP_HIDDEN_FILE_TOOLS_BROKER_CONFIG,
    )
    .await;
    // Independent Shift_JIS fixture for "価格を反映します。\n次の行です。\n".
    let original = b"\x89\xbf\x8a\x69\x82\xf0\x94\xbd\x89\x66\x82\xb5\x82\xdc\x82\xb7\x81\x42\n\x8e\x9f\x82\xcc\x8d\x73\x82\xc5\x82\xb7\x81\x42\n";
    let source = fixture.daemon_workdir().join("large-legacy.txt");
    let mut bytes = Vec::with_capacity(original.len() * 100_000);
    for _ in 0..100_000 {
        bytes.extend_from_slice(original);
    }
    assert!(bytes.len() > 1024 * 1024);
    std::fs::write(&source, &bytes).unwrap();
    let read = file_tool(
        &fixture,
        "read",
        serde_json::json!({"file_path": "large-legacy.txt", "offset": 2001, "limit": 2}),
    )
    .await;
    assert_tool_ok(&read, "page from large Shift_JIS source");
    assert!(read.text_output().contains("2001: 価格を反映します。"));
    assert!(read.text_output().contains("2002: 次の行です。"));
    assert!(read.text_output().len() < 1024);
    assert_eq!(
        std::fs::metadata(&source).unwrap().len(),
        bytes.len() as u64
    );

    let destination = fixture.daemon_workdir().join("overwrite-legacy.txt");
    std::fs::write(&destination, original).unwrap();
    let write = file_tool(
        &fixture,
        "write",
        serde_json::json!({"file_path": "overwrite-legacy.txt", "content": "価格を更新します。\n"}),
    )
    .await;
    assert_tool_ok(&write, "overwrite preserving Shift_JIS");
    assert_eq!(
        std::fs::read(&destination).unwrap(),
        b"\x89\xbf\x8a\x69\x82\xf0\x8d\x58\x90\x56\x82\xb5\x82\xdc\x82\xb7\x81\x42\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_file_edit_rejects_ambiguous_matches_without_modifying_the_file() {
    let fixture = file_tools_fixture().await;
    let path = fixture.daemon_workdir().join("ambiguous.txt");
    std::fs::write(&path, "alpha\nbeta\nalpha\n").unwrap();
    let result = file_tool(
        &fixture,
        "edit",
        serde_json::json!({
            "file_path": "ambiguous.txt", "old_string": "alpha", "new_string": "gamma",
        }),
    )
    .await;
    assert_tool_error(&result, "file_old_string_ambiguous");
    assert_eq!(
        std::fs::read_to_string(path).unwrap(),
        "alpha\nbeta\nalpha\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_file_read_reports_missing_file() {
    let fixture = file_tools_fixture().await;
    let result = file_tool(
        &fixture,
        "read",
        serde_json::json!({
            "file_path": "does-not-exist.txt",
        }),
    )
    .await;
    assert_tool_error(&result, "file_missing");
    fixture.shutdown().await;
}

#[cfg(windows)]
fn echo_command() -> &'static str {
    "echo cpp-smoke"
}

#[cfg(not(windows))]
fn echo_command() -> &'static str {
    "printf 'cpp-smoke\\n'"
}

#[cfg(windows)]
fn stdin_command() -> &'static str {
    "echo ready&set /P line=&call echo input:%line%"
}

#[cfg(not(windows))]
fn stdin_command() -> &'static str {
    "printf 'ready\\n'; IFS= read line; printf 'input:%s\\n' \"$line\""
}

#[cfg(windows)]
fn stdin_payload() -> &'static str {
    "hello-from-stdin\r\n"
}

#[cfg(not(windows))]
fn stdin_payload() -> &'static str {
    "hello-from-stdin\n"
}

#[cfg(windows)]
fn test_shell() -> &'static str {
    "cmd.exe"
}

#[cfg(not(windows))]
fn test_shell() -> &'static str {
    "/bin/sh"
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn mux_public_tools_against_real_cpp_daemon() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;

    let _ = assert_list_targets_smoke(&fixture).await;
    assert_exec_command_smoke(&fixture).await;
    assert_apply_patch_smoke(&fixture).await;
    assert_view_image_smoke(&fixture).await;
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn reverse_mode_cpp_daemon_serves_mux_rpc() {
    use remote_exec_proto::public::ExecCommandInput;

    let fixture = support::cpp_daemon::CppReverseBrokerFixture::spawn().await;
    assert!(
        fixture
            .rejecting_peer
            .attempts
            .load(std::sync::atomic::Ordering::SeqCst)
            > 0
    );
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: CPP_TARGET.to_string(),
                cmd: "printf reverse-mux-ok".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(5_000),
                max_output_tokens: None,
                login: None,
            },
        )
        .await
        .unwrap();
    assert!(
        result.text_output().contains("reverse-mux-ok"),
        "unexpected response: {}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn local_relay_archives_exec_output_in_the_cpp_daemon_store() {
    support::test_helpers::within(
        Duration::from_secs(20),
        "local_relay_archives_exec_output_in_the_cpp_daemon_store",
        async {
            let transcript_dir = tempfile::tempdir().unwrap();
            let broker_id = "00000000-0000-4000-8000-0000000000b5";
            let fixture = CppDaemonBrokerFixture::spawn_with_daemon_and_broker_config(
                &format!(
                    "{FAST_YIELD_DAEMON_CONFIG}exec_output_dir = {}\n",
                    transcript_dir.path().display()
                ),
                &format!("broker_id = \"{broker_id}\"\nlocal = \"{CPP_TARGET}\"\n"),
            )
            .await;

            let started = fixture
                .client
                .call_tool(
                    "exec_command",
                    &serde_json::json!({
                        "target": "local",
                        "cmd": "stty -echo; printf first; IFS= read -r line; printf second",
                        "shell": test_shell(),
                        "login": false,
                        "tty": true,
                        "yield_time_ms": 250,
                    }),
                )
                .await
                .unwrap();
            assert_tool_ok(&started, "exec_command with a C++ transcript sink");
            let session_id = started.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_owned();
            assert_eq!(session_id.len(), 21);
            assert!(session_id.starts_with("sess_"));
            assert!(
                session_id[5..]
                    .bytes()
                    .all(|byte| byte.is_ascii_hexdigit() && !byte.is_ascii_uppercase())
            );
            let output_path = transcript_dir
                .path()
                .join(broker_id)
                .join(format!("{session_id}.log"));
            assert_eq!(
                std::path::Path::new(started.structured_content["output_path"].as_str().unwrap()),
                output_path
            );

            let mut output = started.structured_content["output"]
                .as_str()
                .unwrap()
                .to_owned();
            // Wait for stty to disable echo before sending the input that
            // releases the process. No timed process-exit window is needed.
            while output != "first" {
                let polled = fixture
                    .client
                    .call_tool(
                        "write_stdin",
                        &serde_json::json!({
                            "session_id": session_id,
                            "yield_time_ms": 100,
                        }),
                    )
                    .await
                    .unwrap();
                assert_tool_ok(&polled, "read initial relayed output");
                output.push_str(polled.structured_content["output"].as_str().unwrap());
            }
            let mut result = fixture
                .client
                .call_tool(
                    "write_stdin",
                    &serde_json::json!({
                        "session_id": session_id,
                        "chars": "continue\n",
                        "yield_time_ms": 500,
                    }),
                )
                .await
                .unwrap();
            loop {
                assert_tool_ok(&result, "read final relayed output");
                assert_eq!(
                    std::path::Path::new(
                        result.structured_content["output_path"].as_str().unwrap()
                    ),
                    output_path
                );
                output.push_str(result.structured_content["output"].as_str().unwrap());
                if result.structured_content["session_id"].is_null() {
                    break;
                }
                result = fixture
                    .client
                    .call_tool(
                        "write_stdin",
                        &serde_json::json!({
                            "session_id": session_id,
                            "yield_time_ms": 500,
                        }),
                    )
                    .await
                    .unwrap();
            }
            assert_eq!(result.structured_content["exit_code"], 0);
            assert_eq!(output, "firstsecond");
            assert_eq!(std::fs::read_to_string(&output_path).unwrap(), output);
            fixture.shutdown().await;
        },
    )
    .await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn mux_cpp_daemon_streams_running_exec_output() {
    let transcript_dir = tempfile::tempdir().unwrap();
    let fixture = CppDaemonBrokerFixture::spawn_mux_with_broker_config(&format!(
        "[exec_output]\ndir = \"{}\"\n",
        transcript_dir.path().display()
    ))
    .await;

    let started = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET,
                "cmd": "printf first; sleep 1; printf second",
                "shell": test_shell(),
                "login": false,
                "tty": false,
                "yield_time_ms": 250
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&started, "exec_command");
    assert_eq!(started.structured_content["status"], "running");
    assert!(
        started.structured_content["output_path"].is_string(),
        "C++ daemon did not take the push path: {:?}",
        started.structured_content
    );
    let output_path = started.structured_content["output_path"]
        .as_str()
        .unwrap()
        .to_string();
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running session")
        .to_string();

    let mut last = started;
    for _ in 0..20 {
        last = fixture
            .client
            .call_tool(
                "write_stdin",
                &serde_json::json!({
                    "session_id": session_id,
                    "chars": "",
                    "yield_time_ms": 500
                }),
            )
            .await
            .unwrap();
        if last.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(last.structured_content["exit_code"], 0);
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert!(
        transcript.contains("first") && transcript.contains("second"),
        "unexpected transcript: {transcript:?} path={output_path} len={} metadata={:?}",
        transcript.len(),
        std::fs::metadata(&output_path)
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn view_image_cpp_keeps_large_and_exact_limit_images_in_one_content_block() {
    use remote_exec_test_support::images::{large_png, png_at_file_size};

    let fixture = CppDaemonBrokerFixture::spawn().await;
    let path = fixture.daemon_workdir().join("large.png");
    for original in [large_png().to_vec(), png_at_file_size(20 * 1024 * 1024)] {
        std::fs::write(&path, &original).unwrap();
        let result = fixture
            .client
            .call_tool(
                "view_image",
                &serde_json::json!({
                    "target": CPP_TARGET,
                    "path": path.display().to_string(),
                    "detail": "original",
                }),
            )
            .await
            .unwrap();
        assert_tool_ok(&result, "view_image");
        assert!(result.text_output().is_empty());
        assert!(result.structured_content.is_null());
        support::assert_single_png_content(&result.raw_content, &original);
    }
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn view_image_cpp_reports_image_limits_without_publishing_an_image() {
    use remote_exec_test_support::images::{blank_png, png_at_file_size};

    let fixture = CppDaemonBrokerFixture::spawn().await;
    let path = fixture.daemon_workdir().join("limited.png");
    for original in [
        png_at_file_size(20 * 1024 * 1024 + 1),
        blank_png(8001, 1),
        blank_png(4096, 4097),
    ] {
        std::fs::write(&path, original).unwrap();
        let result = fixture
            .client
            .call_tool(
                "view_image",
                &serde_json::json!({
                    "target": CPP_TARGET,
                    "path": path.display().to_string(),
                }),
            )
            .await
            .unwrap();
        assert_tool_error(&result, "image_limit_exceeded");
        assert_eq!(
            result.structured_content["error"]["kind"],
            "resource_exhausted"
        );
        assert!(
            result
                .raw_content
                .iter()
                .all(|content| content["type"] == "text")
        );
    }
    fixture.shutdown().await;
}
