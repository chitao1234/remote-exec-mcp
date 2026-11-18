#[path = "support/mod.rs"]
mod support;

use remote_exec_broker::{Connection, RemoteExecClient};
use std::sync::atomic::Ordering;
use std::time::Duration;

#[tokio::test]
async fn rust_reverse_tries_next_candidate_after_mux_rejection() {
    let dir = tempfile::tempdir().unwrap();
    let rejecting = support::reverse_peer::RejectingReversePeer::spawn().await;
    let probe = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    let broker_addr = probe.local_addr().unwrap();
    drop(probe);
    let broker_config = dir.path().join("broker.toml");
    std::fs::write(
        &broker_config,
        format!(
            r#"
state_dir = {state_dir}
[targets.builder-a]
base_url = "reverse://"
[reverse]
listen = "{broker_addr}"
transport = "http"
allow_insecure_http = true
[exec_output]
dir = {transcripts}
"#,
            transcripts = support::test_helpers::toml_string(
                &dir.path().join("broker-transcripts").display().to_string()
            ),
            state_dir = support::test_helpers::toml_string(
                &dir.path().join("broker-state").display().to_string()
            )
        ),
    )
    .unwrap();
    let config: remote_exec_daemon::config::DaemonConfig = toml::from_str(&format!(
        r#"
target = "builder-a"
daemon_id = "daemon-a"
state_dir = {state_dir}
default_workdir = {workdir}
transport = "http"
connection_mode = "reverse"
[reverse]
broker_addr = "{rejected}"
alternative_addresses = ["{broker_addr}"]
transport = "http"
allow_insecure_http = true
reconnect_min_ms = 50
reconnect_max_ms = 100
[exec_output]
dir = {transcripts}
"#,
        transcripts = support::test_helpers::toml_string(
            &dir.path().join("daemon-transcripts").display().to_string()
        ),
        state_dir = support::test_helpers::toml_string(
            &dir.path().join("daemon-state").display().to_string()
        ),
        workdir = support::test_helpers::toml_string(&dir.path().display().to_string()),
        rejected = rejecting.addr,
    ))
    .unwrap();
    assert!(config.expected_broker_id.is_none());
    let (shutdown_tx, shutdown_rx) = tokio::sync::oneshot::channel();
    let daemon = tokio::spawn(remote_exec_daemon::run_until(
        config.into_validated().unwrap(),
        async move {
            let _ = shutdown_rx.await;
        },
    ));
    tokio::time::timeout(Duration::from_secs(5), async {
        while rejecting.attempts.load(Ordering::SeqCst) < 2 {
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("an exhausted candidate list must be retried");
    let client = RemoteExecClient::connect(Connection::Config {
        config_path: broker_config,
    })
    .await
    .unwrap();
    let result = tokio::time::timeout(Duration::from_secs(15), async {
        loop {
            let response = client
                .call_tool(
                    "exec_command",
                    &serde_json::json!({
                        "target": "builder-a",
                        "cmd": "echo reverse-failover-ok",
                        "login": false,
                        "yield_time_ms": 1000,
                    }),
                )
                .await
                .unwrap();
            if !response.is_error {
                return response;
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    })
    .await;
    let _ = shutdown_tx.send(());
    daemon.await.unwrap().unwrap();
    let response = result.expect("reverse daemon must fail over without restarting the broker");
    assert!(
        response.text_output.contains("reverse-failover-ok"),
        "{}",
        response.text_output
    );
    assert!(rejecting.attempts.load(Ordering::SeqCst) > 0);
}
