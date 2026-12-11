use std::time::Duration;

use remote_exec_proto::generated::contract::MessageKind;

use super::support;

async fn fixture(request_ms: u64) -> support::fixture::BrokerFixture {
    support::spawners::spawn_broker_with_stub_daemon_and_extra_target_config(
        &format!("[targets.builder-a.timeouts]\nrequest_ms = {request_ms}"),
        Some("local = \"builder-a\"\nmax_exec_sessions = 1"),
    )
    .await
}

#[tokio::test]
async fn failed_session_checkpoint_does_not_take_over_a_process_or_leak_admission() {
    use super::support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};

    let fixture = fixture(2000).await;
    let config =
        remote_exec_broker::BrokerConfig::load(fixture._tempdir.path().join("broker.toml"))
            .await
            .unwrap();
    let path = config.state_dir().join("sessions.tlv");
    // A directory at the destination makes atomic replacement fail on every
    // supported host, including tests running with elevated filesystem access.
    match tokio::fs::remove_file(&path).await {
        Ok(()) => {}
        Err(error) => assert_eq!(error.kind(), std::io::ErrorKind::NotFound),
    }
    tokio::fs::create_dir_all(&path).await.unwrap();

    let failed = tokio::time::timeout(
        Duration::from_secs(4),
        fixture.raw_call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "uncheckpointed start"}),
        ),
    )
    .await
    .expect("failed mapping checkpoint must finish the start request");
    assert!(failed.is_error, "{}", failed.text_output());
    assert_eq!(fixture.exec_start_calls().await, 1);
    assert_eq!(fixture.exec_initial_ack_count(), 0);
    assert_eq!(
        poll_until_ready(
            Duration::from_secs(2),
            Duration::from_millis(10),
            || async { !fixture.exec_session_active() },
            || false,
        )
        .await,
        ReadinessWaitOutcome::Ready,
        "the daemon must reclaim the start that never received ExecTakeover"
    );

    tokio::fs::remove_dir(&path).await.unwrap();
    let recovered = tokio::time::timeout(
        Duration::from_secs(4),
        fixture.call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "next", "yield_time_ms": 300}),
        ),
    )
    .await
    .expect("failed creation must release the only admission slot");
    assert_eq!(recovered.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 2);
    assert_eq!(fixture.exec_initial_ack_count(), 1);
    let (_, state) =
        remote_exec_proto::generated::store_layouts::broker_sessions::Root::decode_file(
            &tokio::fs::read(&path).await.unwrap(),
        )
        .unwrap();
    assert_eq!(state.sessions.len(), 1);
    assert_eq!(
        state.sessions[0].session_id,
        recovered.structured_content["session_id"].as_str().unwrap()
    );
    fixture.finish_exec_session();
    fixture.shutdown().await;
}

#[tokio::test]
async fn polling_captured_output_does_not_require_a_session_metadata_write() {
    let fixture = fixture(1000).await;
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "stub", "yield_time_ms": 300}),
        )
        .await;
    let id = started.structured_content["session_id"].as_str().unwrap();
    let config =
        remote_exec_broker::BrokerConfig::load(fixture._tempdir.path().join("broker.toml"))
            .await
            .unwrap();
    let path = config.state_dir().join("sessions.tlv");
    let saved = tokio::fs::read(&path).await.unwrap();
    tokio::fs::remove_file(&path).await.unwrap();
    tokio::fs::create_dir(&path).await.unwrap();
    let polled = fixture
        .raw_call_tool(
            "write_stdin",
            serde_json::json!({"session_id": id, "yield_time_ms": 1}),
        )
        .await;
    tokio::fs::remove_dir(&path).await.unwrap();
    tokio::fs::write(path, saved).await.unwrap();
    assert!(!polled.is_error, "{}", polled.text_output());
    assert_eq!(polled.structured_content["status"], "running");
    fixture.finish_exec_session();
    fixture.shutdown().await;
}

#[tokio::test]
async fn transcript_open_timeout_keeps_the_endpoint_usable_without_starting_a_process() {
    let fixture = fixture(500).await;
    fixture.block_transcript(Some(MessageKind::TranscriptOpen));
    let failed = tokio::time::timeout(
        Duration::from_secs(2),
        fixture.raw_call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "must not start"}),
        ),
    )
    .await
    .expect("a healthy connection must not keep transcript setup waiting forever");
    assert!(failed.is_error, "{}", failed.text_output());
    assert_eq!(
        failed.structured_content["error"]["code"],
        "request_timeout"
    );
    assert_eq!(fixture.exec_start_calls().await, 0);
    assert_eq!(fixture.transcript_open_count(), 1);

    // A business timeout must not mark the whole endpoint unhealthy.
    let targets = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert_eq!(targets.structured_content["targets"][0]["healthy"], true);
    fixture.block_transcript(None);
    let recovered = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "next", "yield_time_ms": 300}),
        )
        .await;
    assert_eq!(recovered.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);
    assert!(fixture.transcript_open_count() >= 2);
    fixture.finish_exec_session();
    fixture.shutdown().await;
}

#[tokio::test]
async fn cancelling_transcript_setup_releases_admission_before_the_request_deadline() {
    let fixture = fixture(5000).await;
    fixture.block_transcript(Some(MessageKind::TranscriptOpen));
    for expected in 1..=2 {
        let request = fixture
            .cancellable_tool_call(
                "exec_command",
                serde_json::json!({"target": "local", "cmd": "cancel during sink setup"}),
            )
            .await;
        let ready = support::test_helpers::poll_until_ready(
            Duration::from_secs(1),
            Duration::from_millis(10),
            || async { fixture.transcript_open_count() >= expected },
            || false,
        )
        .await;
        assert_eq!(ready, support::test_helpers::ReadinessWaitOutcome::Ready);
        request
            .cancel(Some("stop sink setup".to_string()))
            .await
            .unwrap();
    }
    assert_eq!(fixture.exec_start_calls().await, 0);
    fixture.block_transcript(None);
    let recovered = tokio::time::timeout(
        Duration::from_secs(2),
        fixture.call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "next", "yield_time_ms": 300}),
        ),
    )
    .await
    .expect("cancelled setup must release the only admission slot promptly");
    assert_eq!(recovered.structured_content["output"], "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);
    fixture.finish_exec_session();
    fixture.shutdown().await;
}

#[tokio::test]
async fn transcript_append_timeout_reattaches_without_duplicate_output() {
    let fixture = fixture(500).await;
    fixture.block_transcript(Some(MessageKind::TranscriptAppendHeader));
    let started = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "stub", "yield_time_ms": 300}),
        )
        .await;
    let session_id = started.structured_content["session_id"].as_str().unwrap();
    let path = started.structured_content["output_path"].as_str().unwrap();
    let retried = support::test_helpers::poll_until_ready(
        Duration::from_secs(3),
        Duration::from_millis(10),
        // Reopening can prove the first write committed even though its ACK
        // was lost. That range need not be sent or written a second time.
        || async { fixture.transcript_open_count() >= 2 && fixture.transcript_append_count() >= 1 },
        || false,
    )
    .await;
    assert_eq!(
        retried,
        support::test_helpers::ReadinessWaitOutcome::Ready,
        "opens={}, appends={}",
        fixture.transcript_open_count(),
        fixture.transcript_append_count()
    );
    fixture.block_transcript(None);
    let output = fixture
        .call_tool(
            "write_stdin",
            serde_json::json!({"session_id": session_id, "yield_time_ms": 1000}),
        )
        .await;
    assert_eq!(
        format!(
            "{}{}",
            started.structured_content["output"].as_str().unwrap(),
            output.structured_content["output"].as_str().unwrap()
        ),
        "ready"
    );
    assert_eq!(tokio::fs::read_to_string(path).await.unwrap(), "ready");
    assert_eq!(fixture.exec_start_calls().await, 1);
    fixture.finish_exec_session();
    let mut final_output = String::new();
    tokio::time::timeout(Duration::from_secs(2), async {
        loop {
            let fetched = fixture
                .call_tool(
                    "write_stdin",
                    serde_json::json!({"session_id": session_id, "yield_time_ms": 1000}),
                )
                .await;
            final_output.push_str(fetched.structured_content["output"].as_str().unwrap());
            if fetched.structured_content["status"] == "exited" {
                break;
            }
        }
    })
    .await
    .expect("output and terminal event must both remain deliverable after reattach");
    assert_eq!(final_output, "poll output");
    assert_eq!(
        tokio::fs::read_to_string(path).await.unwrap(),
        "readypoll output"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn replay_gap_uses_source_cursor_and_retires_once_for_both_archive_endpoints() {
    use super::support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};
    use std::time::Duration;
    for relay in [false, true] {
        let fixture =
            super::support::spawners::spawn_broker_with_stub_daemon_and_extra_config(if relay {
                "local = \"builder-a\"\n"
            } else {
                ""
            })
            .await;
        fixture.set_exec_replay_gap().await;
        let result = fixture.call_tool("exec_command", serde_json::json!({
            "target": if relay { "local" } else { "builder-a" }, "cmd":"replay fixture", "yield_time_ms":250,
        })).await;
        assert_eq!(result.structured_content["status"], "exited");
        for removed in ["gap", "earliest_offset", "next_offset", "total_bytes"] {
            assert!(result.structured_content.get(removed).is_none());
        }
        assert!(
            result.structured_content["output"]
                .as_str()
                .unwrap()
                .contains("output gap")
        );
        assert_eq!(
            result.structured_content["output"]
                .as_str()
                .unwrap()
                .matches("END")
                .count(),
            1
        );
        let path = result.structured_content["output_path"].as_str().unwrap();
        let archived = std::fs::read_to_string(path).unwrap();
        assert!(archived.contains("output gap 0..100"));
        assert!(archived.ends_with("END"));
        let marker = archived
            .lines()
            .find(|line| line.contains("output gap 0..100"))
            .unwrap();
        assert!(
            result.structured_content["output"]
                .as_str()
                .unwrap()
                .contains(marker)
        );
        let retired = poll_until_ready(
            Duration::from_secs(1),
            Duration::from_millis(10),
            || async { !fixture.exec_session_active() },
            || false,
        )
        .await;
        assert_eq!(
            retired,
            ReadinessWaitOutcome::Ready,
            "explicit release did not retire its source session"
        );
        assert_eq!(
            fixture.exec_attach_count(),
            0,
            "correct logical capture must not replay the same tail"
        );
        fixture.shutdown().await;
    }
}

#[tokio::test]
async fn terminal_capture_failure_is_visible_with_preserved_output_and_no_success_exit() {
    for first_event in [false, true] {
        let fixture = super::support::spawners::spawn_broker_with_stub_daemon().await;
        fixture.set_exec_capture_failure(first_event).await;
        let failed = fixture
        .call_tool(
            "exec_command",
            serde_json::json!({"target":"builder-a", "cmd":"capture fixture", "yield_time_ms":250}),
        )
        .await;
        assert_eq!(failed.structured_content["status"], "lost");
        assert!(failed.structured_content["exit_code"].is_null());
        assert!(failed.structured_content["session_id"].is_null());
        assert_eq!(
            failed.structured_content["error"]["code"],
            "file_write_failed"
        );
        assert_eq!(
            failed.structured_content["error"]["operation"],
            "exec_capture"
        );
        assert_eq!(
            failed.structured_content["output"],
            if first_event { "" } else { "kept" }
        );
        assert!(failed.text_output().contains("replay capture failed"));
        assert_eq!(
            std::fs::read(failed.structured_content["output_path"].as_str().unwrap()).unwrap(),
            if first_event {
                b"".as_slice()
            } else {
                b"kept".as_slice()
            }
        );
        // The result may publish before the independent source release receipt.
        // A faster archive must not make this assertion depend on disk latency.
        use super::support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};
        assert_eq!(
            poll_until_ready(
                std::time::Duration::from_secs(1),
                std::time::Duration::from_millis(10),
                || async { !fixture.exec_session_active() },
                || false
            )
            .await,
            ReadinessWaitOutcome::Ready
        );
        fixture.set_exec_replay_gap().await;
        let next = fixture
            .call_tool(
                "exec_command",
                serde_json::json!({"target":"builder-a", "cmd":"next", "yield_time_ms":250}),
            )
            .await;
        assert_eq!(next.structured_content["status"], "exited");
        assert!(
            next.structured_content["output"]
                .as_str()
                .unwrap()
                .contains("output gap")
        );
        fixture.shutdown().await;
    }
}

#[tokio::test]
async fn permanent_archive_failure_abandons_capture_and_next_exec_recovers_without_restart() {
    use super::support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};
    for rejected in [
        MessageKind::TranscriptAppendHeader,
        MessageKind::TranscriptSeal,
    ] {
        let fixture = fixture(500).await;
        fixture.reject_transcript(Some(rejected));
        fixture.block_exec_release_after_retryable_error();
        let started = fixture
            .call_tool(
                "exec_command",
                serde_json::json!({
                    "target":"local", "cmd":"archive failure", "yield_time_ms":200,
                }),
            )
            .await;
        let failed = if rejected == MessageKind::TranscriptSeal {
            let id = started.structured_content["session_id"].as_str().unwrap();
            fixture.finish_exec_session();
            tokio::time::timeout(Duration::from_secs(2), async {
                loop {
                    let fetched = fixture
                        .call_tool(
                            "write_stdin",
                            serde_json::json!({"session_id":id,"yield_time_ms":1000}),
                        )
                        .await;
                    if fetched.structured_content["status"] != "running" {
                        break fetched;
                    }
                }
            })
            .await
            .expect("a hard seal error must end capture instead of reattaching forever")
        } else {
            started
        };
        assert_eq!(failed.structured_content["status"], "lost");
        assert!(failed.structured_content["exit_code"].is_null());
        assert_eq!(
            failed.structured_content["error"]["code"],
            "file_write_failed"
        );
        assert!(failed.text_output().contains("storage failed"));
        let waiting = poll_until_ready(
            Duration::from_secs(1),
            Duration::from_millis(10),
            || async { fixture.exec_release_calls() >= 2 },
            || false,
        )
        .await;
        assert_eq!(waiting, ReadinessWaitOutcome::Ready);
        let config =
            remote_exec_broker::BrokerConfig::load(fixture._tempdir.path().join("broker.toml"))
                .await
                .unwrap();
        let stored: serde_json::Value = remote_exec_test_support::store_fixture::sessions(
            &tokio::fs::read(config.state_dir().join("sessions.tlv"))
                .await
                .unwrap(),
        )
        .unwrap();
        let record = stored["sessions"]
            .as_object()
            .unwrap()
            .values()
            .next()
            .unwrap();
        let lost = &record["completion"]["value"];
        assert_eq!(record["completion"]["kind"], "source_lost");
        assert_eq!(lost["reason"], "archive_unavailable");
        assert_eq!(
            lost.get("known_terminal").is_some(),
            rejected == MessageKind::TranscriptSeal
        );
        assert_eq!(
            fixture.exec_attach_count(),
            1,
            "hard archive IO must not enter the transport resume loop"
        );
        fixture.unblock_exec_release();
        let released = poll_until_ready(
            Duration::from_secs(1),
            Duration::from_millis(10),
            || async { !fixture.exec_session_active() },
            || false,
        )
        .await;
        assert_eq!(released, ReadinessWaitOutcome::Ready);
        fixture.reject_transcript(None);
        fixture.set_exec_replay_gap().await;
        let recovered = tokio::time::timeout(
            Duration::from_secs(2),
            fixture.call_tool(
                "exec_command",
                serde_json::json!({"target":"local","cmd":"next","yield_time_ms":250}),
            ),
        )
        .await
        .expect("archive failure must release admission without restarting broker");
        assert_eq!(recovered.structured_content["status"], "exited");
        assert!(
            recovered.structured_content["output"]
                .as_str()
                .unwrap()
                .contains("output gap")
        );
        fixture.shutdown().await;
    }
}

#[tokio::test]
async fn zero_output_terminal_delivery_waits_for_release_after_a_retryable_error() {
    use super::support::test_helpers::{ReadinessWaitOutcome, poll_until_ready};
    use std::time::Duration;
    let fixture = super::support::spawners::spawn_broker_with_stub_daemon().await;
    fixture.set_exec_zero_output().await;
    fixture.block_exec_release_after_retryable_error();
    let result = tokio::time::timeout(
        Duration::from_secs(2),
        fixture.call_tool(
            "exec_command",
            serde_json::json!({"target":"builder-a","cmd":"empty","yield_time_ms":100}),
        ),
    )
    .await
    .expect("source retirement must not delay the terminal MCP result");
    assert_eq!(result.structured_content["status"], "exited");
    assert_eq!(result.structured_content["output"], "");
    assert_eq!(result.structured_content["exit_code"], 0);
    let retried = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async { fixture.exec_release_calls() >= 2 },
        || false,
    )
    .await;
    assert_eq!(
        retried,
        ReadinessWaitOutcome::Ready,
        "a retryable error must leave the release pending"
    );
    assert!(
        fixture.exec_session_active(),
        "blocked release still owns the source"
    );
    let config =
        remote_exec_broker::BrokerConfig::load(fixture._tempdir.path().join("broker.toml"))
            .await
            .unwrap();
    let state_path = config.state_dir().join("sessions.tlv");
    assert_eq!(
        poll_until_ready(
            Duration::from_secs(2),
            Duration::from_millis(10),
            || async {
                let bytes = tokio::fs::read(&state_path).await.unwrap();
                let stored: serde_json::Value =
                    remote_exec_test_support::store_fixture::sessions(&bytes).unwrap();
                stored["sessions"]
                    .as_object()
                    .unwrap()
                    .values()
                    .any(|record| record["delivery"]["kind"] == "terminal_delivered")
            },
            || false
        )
        .await,
        ReadinessWaitOutcome::Ready,
        "recoverable delivery progress is checkpointed asynchronously"
    );
    let bytes = tokio::fs::read(state_path).await.unwrap();
    let stored: serde_json::Value =
        remote_exec_test_support::store_fixture::sessions(&bytes).unwrap();
    let records = stored["sessions"].as_object().unwrap();
    assert_eq!(
        records.len(),
        1,
        "delivered terminal must keep its release continuation until actual cleanup"
    );
    let record = records.values().next().unwrap();
    assert_eq!(record["completion"]["kind"], "captured");
    assert_eq!(record["delivery"]["kind"], "terminal_delivered");
    assert_eq!(record["delivery"]["through_offset"], 0);
    for obsolete in [
        "finished",
        "terminal_exit",
        "terminal_error",
        "delivered_offset",
        "evicting",
    ] {
        assert!(record.get(obsolete).is_none());
    }
    fixture.unblock_exec_release();
    let released = poll_until_ready(
        Duration::from_secs(1),
        Duration::from_millis(10),
        || async { !fixture.exec_session_active() },
        || false,
    )
    .await;
    assert_eq!(released, ReadinessWaitOutcome::Ready);
    fixture.shutdown().await;
}
