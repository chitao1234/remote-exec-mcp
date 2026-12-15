//! Observe capture/terminal publication without fetching or consuming output.

use std::path::Path;
use std::time::Duration;

use super::fixture::BrokerFixture;
use super::test_helpers::{ReadinessWaitOutcome, poll_until_ready};

async fn record(path: &Path, session_id: &str) -> serde_json::Value {
    let bytes = tokio::fs::read(path).await.unwrap();
    let stored = remote_exec_test_support::store_fixture::sessions(&bytes).unwrap();
    stored["sessions"][session_id].clone()
}

pub async fn wait_for_session_record(
    fixture: &BrokerFixture,
    session_id: &str,
    predicate: impl Fn(&serde_json::Value) -> bool,
    context: &str,
) {
    wait_for_session_record_in(fixture._tempdir.path(), session_id, predicate, context).await;
}

pub async fn wait_for_session_record_in(
    directory: &Path,
    session_id: &str,
    predicate: impl Fn(&serde_json::Value) -> bool,
    context: &str,
) {
    let config = remote_exec_broker::BrokerConfig::load(directory.join("broker.toml"))
        .await
        .unwrap();
    let path = config.state_dir().join("sessions.tlv");
    let outcome = poll_until_ready(
        Duration::from_secs(10),
        Duration::from_millis(10),
        || async { predicate(&record(&path, session_id).await) },
        || false,
    )
    .await;
    assert_eq!(
        outcome,
        ReadinessWaitOutcome::Ready,
        "{context}: {}",
        record(&path, session_id).await
    );
}
