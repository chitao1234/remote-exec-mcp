#[path = "support/mod.rs"]
mod support;

#[cfg(not(windows))]
use std::time::Duration;
#[cfg(not(windows))]
use support::cpp_daemon::{CPP_TARGET, CppDaemonBrokerFixture, FAST_YIELD_DAEMON_CONFIG};

#[cfg(not(windows))]
fn assert_tool_ok(result: &remote_exec_broker::ToolResponse, tool: &str) {
    assert!(!result.is_error, "{tool}: {}", result.text_output());
}

#[cfg(not(windows))]
fn test_shell() -> &'static str {
    "/bin/sh"
}
#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a C++ daemon built with TRANSCRIPT_SINK=on; run with --ignored"]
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
