#[path = "support/mod.rs"]
mod support;

use std::sync::atomic::Ordering;
use std::time::Duration;

use support::reverse_rust;
use support::tunnel_drop_proxy::{TunnelDropProxy, TunnelDropProxyOptions};

#[tokio::test]
async fn plain_dynamic_reverse_registers_its_public_route_without_a_configured_target() {
    let dir = tempfile::tempdir().unwrap();
    let mut broker =
        reverse_rust::RustReverseBroker::spawn_dynamic(&dir.path().join("broker"), None, "").await;
    let initial = broker
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    assert!(!initial.is_error, "{}", initial.text_output());
    assert!(
        initial.structured_content["targets"]
            .as_array()
            .unwrap()
            .iter()
            .all(|target| { target["name"] != "plain-route" })
    );
    let mut daemon = reverse_rust::RustReverseDaemon::spawn_for_route(
        &dir.path().join("daemon"),
        ("daemon-label", reverse_rust::DAEMON_ID, "plain-route"),
        broker.addr,
        &[],
        None,
        None,
        5000,
    );
    broker
        .assert_exec_on("plain-route", "dynamic-plain-ok")
        .await;
    daemon.shutdown().await;
    broker.shutdown().await;
}

#[tokio::test]
async fn rust_reverse_tries_next_candidate_after_mux_rejection() {
    let dir = tempfile::tempdir().unwrap();
    let rejecting = support::reverse_peer::RejectingReversePeer::spawn().await;
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let delayed_addr = listener.local_addr().unwrap();
    let mut daemon = reverse_rust::RustReverseDaemon::spawn(
        &dir.path().join("daemon"),
        rejecting.addr,
        &[delayed_addr],
        None,
        None,
        250,
    );
    tokio::time::timeout(Duration::from_secs(5), async {
        while rejecting.attempts.load(Ordering::SeqCst) < 2 {
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("an exhausted candidate list must be retried");
    // Only now make the second endpoint usable. Its listener has remained
    // owned throughout candidate exhaustion and retry, so no other test can
    // claim the future broker endpoint between port allocation and startup.
    let mut broker = reverse_rust::RustReverseBroker::spawn(
        &dir.path().join("broker"),
        reverse_rust::BROKER_ID,
        None,
        None,
    )
    .await;
    let mut proxy = TunnelDropProxy::spawn_on_listener(
        listener,
        broker.addr,
        TunnelDropProxyOptions {
            panic_context: "reverse failover proxy",
        },
    )
    .await;
    broker.assert_exec("reverse-failover-ok").await;
    assert!(rejecting.attempts.load(Ordering::SeqCst) > 0);
    daemon.shutdown().await;
    broker.shutdown().await;
    proxy.assert_no_task_panics().await;
    proxy.stop();
}
