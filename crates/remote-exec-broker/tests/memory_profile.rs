mod support;

use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

fn profile_setting(name: &str, default: usize) -> usize {
    std::env::var(name)
        .ok()
        .map(|value| value.parse().expect("valid memory-profile setting"))
        .unwrap_or(default)
}

#[tokio::test]
#[ignore = "run through scripts/profile_rust_memory.py"]
async fn broker_profile_load() {
    let profile_dir = std::env::var_os("REMOTE_EXEC_MEMORY_PROFILE_DIR")
        .expect("profile runner sets REMOTE_EXEC_MEMORY_PROFILE_DIR");
    assert!(std::path::Path::new(&profile_dir).is_dir());
    let commands = profile_setting("REMOTE_EXEC_MEMORY_PROFILE_COMMANDS", 32);
    let output_bytes = profile_setting("REMOTE_EXEC_MEMORY_PROFILE_OUTPUT_BYTES", 128 * 1024);
    assert!(commands > 0);
    assert!(output_bytes > 0);

    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    if std::env::var("REMOTE_EXEC_MEMORY_PROFILE_MODE").as_deref() == Ok("idle") {
        tokio::time::sleep(std::time::Duration::from_secs(1)).await;
        fixture.shutdown().await;
        return;
    }
    fixture.set_exec_profile_output_bytes(output_bytes);

    let mut sessions = Vec::with_capacity(commands);
    for _ in 0..commands {
        let started = fixture
            .call_tool(
                "exec_command",
                serde_json::json!({
                    "target": DEFAULT_TEST_TARGET,
                    "cmd": "memory-profile-command",
                    "yield_time_ms": 25,
                }),
            )
            .await;
        let session_id = started.structured_content["session_id"]
            .as_str()
            .expect("profile command remains active until stdin is written")
            .to_owned();
        sessions.push(session_id);
    }
    let results = futures_util::future::join_all(sessions.into_iter().map(|session_id| {
        fixture.call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "chars": "finish",
                "yield_time_ms": 5_000,
            }),
        )
    }))
    .await;
    assert_eq!(results.len(), commands);

    fixture.shutdown().await;
}
