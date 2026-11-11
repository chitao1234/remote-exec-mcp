use std::path::{Path, PathBuf};
use std::sync::OnceLock;
use std::time::Duration;

use super::SessionStore;
use crate::exec::session;

#[cfg(unix)]
const TEST_SHELL: &str = "/bin/sh";
#[cfg(windows)]
const TEST_SHELL: &str = "cmd.exe";

fn test_workdir() -> &'static Path {
    static WORKDIR: OnceLock<PathBuf> = OnceLock::new();
    WORKDIR
        .get_or_init(|| std::env::current_dir().expect("current directory should resolve"))
        .as_path()
}

fn shell_argv(script: &str) -> Vec<String> {
    #[cfg(unix)]
    {
        vec![TEST_SHELL.to_string(), "-c".to_string(), script.to_string()]
    }

    #[cfg(windows)]
    {
        vec![
            TEST_SHELL.to_string(),
            "/D".to_string(),
            "/C".to_string(),
            script.to_string(),
        ]
    }
}

fn sleep_script(seconds: u64) -> String {
    #[cfg(unix)]
    {
        format!("sleep {seconds}")
    }

    #[cfg(windows)]
    {
        format!("ping -n {} 127.0.0.1 >nul", seconds + 1)
    }
}

fn spawn_pipe_session(script: &str) -> session::LiveSession {
    session::spawn_test_session(
        &shell_argv(script),
        test_workdir(),
        false,
        &crate::config::ProcessEnvironment::capture_current(),
    )
    .expect("session should spawn")
}

#[tokio::test]
async fn lock_rejects_stale_snapshot_after_session_replacement() {
    let store = SessionStore::default();
    let session_id = "session-1";
    let cmd = shell_argv(&sleep_script(2));

    let first = session::spawn_test_session(
        &cmd,
        test_workdir(),
        false,
        &crate::config::ProcessEnvironment::capture_current(),
    )
    .expect("first session");
    store.insert_for_test(session_id.to_string(), first).await;
    let stale = {
        let sessions = store.inner.read().await;
        sessions
            .get(session_id)
            .map(|entry| entry.session.clone())
            .expect("session must exist for stale snapshot")
    };

    let replacement = session::spawn_test_session(
        &cmd,
        test_workdir(),
        false,
        &crate::config::ProcessEnvironment::capture_current(),
    )
    .expect("replacement session");
    store
        .insert_for_test(session_id.to_string(), replacement)
        .await;

    let stale_guard = store.lock_if_current(session_id, stale).await;
    assert!(
        stale_guard.is_none(),
        "stale session snapshot must not be lockable after replacement"
    );

    let current_guard = store.lock(session_id).await;
    assert!(
        current_guard.is_some(),
        "current session should still be lockable after replacement"
    );
}

#[tokio::test]
async fn retire_prevents_waiting_lock_from_reusing_session() {
    let store = SessionStore::default();
    let session_id = "session-1";
    let cmd = shell_argv(&sleep_script(2));

    let session = session::spawn_test_session(
        &cmd,
        test_workdir(),
        false,
        &crate::config::ProcessEnvironment::capture_current(),
    )
    .expect("session");
    store.insert_for_test(session_id.to_string(), session).await;
    let lease = store.lock(session_id).await.expect("lease");

    let waiter_store = store.clone();
    let (started_tx, started_rx) = tokio::sync::oneshot::channel();
    let waiter = tokio::spawn(async move {
        let _ = started_tx.send(());
        waiter_store.lock(session_id).await
    });

    started_rx.await.expect("waiter should start");
    tokio::task::yield_now().await;
    lease.retire().await;

    let waiter_result = tokio::time::timeout(std::time::Duration::from_secs(1), waiter)
        .await
        .expect("waiter should complete")
        .expect("waiter join");
    assert!(
        waiter_result.is_none(),
        "waiting lock must observe retired session as unavailable"
    );
}

#[tokio::test]
async fn session_lock_timeout_returns_timed_out_for_busy_session() {
    let store = SessionStore::default();
    let session_id = "session-1";

    store
        .insert_for_test(session_id.to_string(), spawn_pipe_session(&sleep_script(2)))
        .await;
    let lease = store.lock(session_id).await.expect("initial lease");

    let result = tokio::time::timeout(
        Duration::from_secs(2),
        store.lock_with_timeout(session_id, Duration::from_millis(50)),
    )
    .await
    .expect("lock timeout should complete");

    assert_eq!(result.err(), Some(super::SessionLockError::TimedOut));

    drop(lease);
    assert!(
        store
            .lock_with_timeout(session_id, Duration::from_secs(1))
            .await
            .is_ok(),
        "lock should succeed after the busy lease is dropped"
    );
}

#[tokio::test]
async fn insert_reports_warning_only_when_crossing_threshold() {
    let store = SessionStore::new(64);

    for index in 0..59 {
        let outcome = store
            .insert_for_test(
                format!("session-{index}"),
                spawn_pipe_session(&sleep_script(30)),
            )
            .await;
        assert!(
            !outcome.crossed_warning_threshold,
            "unexpected warning at {index}"
        );
    }

    let crossing = store
        .insert_for_test(
            "session-59".to_string(),
            spawn_pipe_session(&sleep_script(30)),
        )
        .await;
    assert!(crossing.crossed_warning_threshold);

    let above_threshold = store
        .insert_for_test(
            "session-60".to_string(),
            spawn_pipe_session(&sleep_script(30)),
        )
        .await;
    assert!(!above_threshold.crossed_warning_threshold);

    store.remove("session-0").await;
    store.remove("session-1").await;

    let recrossing = store
        .insert_for_test(
            "session-61".to_string(),
            spawn_pipe_session(&sleep_script(30)),
        )
        .await;
    assert!(recrossing.crossed_warning_threshold);
}

#[tokio::test]
async fn insert_crosses_warning_threshold_for_configured_limit() {
    let store = SessionStore::new(6);

    let first = store
        .insert_for_test(
            "session-1".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await;
    assert_eq!(first.warning_threshold, 2);
    assert!(!first.crossed_warning_threshold);

    let second = store
        .insert_for_test(
            "session-2".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await;
    assert_eq!(second.warning_threshold, 2);
    assert!(second.crossed_warning_threshold);
}

#[tokio::test]
async fn insert_rejects_at_limit_without_killing_live_sessions() {
    let store = SessionStore::new(2);
    drop(
        store
            .insert_for_test(
                "session-1".to_string(),
                spawn_pipe_session(&sleep_script(2)),
            )
            .await,
    );
    drop(
        store
            .insert_for_test(
                "session-2".to_string(),
                spawn_pipe_session(&sleep_script(2)),
            )
            .await,
    );

    let error = match store
        .insert(
            "session-3".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await
    {
        Ok(_) => panic!("insert above the limit must be rejected"),
        Err(error) => error,
    };
    assert_eq!(error, super::SessionLimitReached);
    assert!(store.lock("session-1").await.is_some());
    assert!(store.lock("session-2").await.is_some());
}

#[tokio::test]
async fn limit_rejection_discards_the_new_replay_capture() {
    let store = SessionStore::new(1);
    store
        .insert_for_test(
            "session-1".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await;

    let rejected = spawn_pipe_session(&sleep_script(2));
    let replay_dir = rejected.replay_dir().to_path_buf();
    assert!(replay_dir.exists());

    let result = store.insert("session-2".to_string(), rejected).await;
    assert!(matches!(result, Err(super::SessionLimitReached)));
    assert!(!replay_dir.exists(), "rejected session kept its replay dir");
}
