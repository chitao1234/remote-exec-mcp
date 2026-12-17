use std::path::{Path, PathBuf};
use std::sync::OnceLock;
use std::time::Duration;

use super::{ExecOwner, SessionAdmission, SessionStore};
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

#[cfg(unix)]
#[tokio::test]
async fn replay_cleanup_failure_is_shared_and_releases_the_real_source_slot() {
    let store = SessionStore::new(1);
    let session = spawn_pipe_session("printf finished");
    let output = session.output_handle();
    store.insert_for_test("cleanup-fault".into(), session).await;
    assert!(output.wait_finished(Duration::from_secs(3)).await);
    output.join_capture().await;
    let terminal = output.state().terminal.unwrap();
    let path = output.replay_path().unwrap().to_path_buf();
    let saved = path.with_extension("saved");
    std::fs::rename(&path, &saved).unwrap();
    std::fs::create_dir(&path).unwrap();
    std::fs::write(path.join("blocker"), b"hold file cleanup").unwrap();

    let (receipt, work) = store.claim_capacity_retirement("test").await.unwrap();
    let (duplicate, other_work) = store
        .claim_release("cleanup-fault", None, None)
        .await
        .unwrap()
        .unwrap();
    assert!(other_work.is_none());
    tokio::time::timeout(
        Duration::from_secs(3),
        store.complete_retirement(work.unwrap()),
    )
    .await
    .expect("retirement must end with the fault still present");

    let error = receipt.wait().await.unwrap_err();
    assert_eq!(error, duplicate.wait().await.unwrap_err());
    assert_eq!(error.operation.as_deref(), Some("exec_cleanup"));
    assert!(!error.retryable);
    assert!(path.join("blocker").exists());
    assert!(store.output("cleanup-fault").await.is_none());
    assert!(store.reserve_slot("test").await.is_ok());
    assert_eq!(output.state().terminal.as_ref(), Some(&terminal));

    std::fs::remove_dir_all(&path).unwrap();
    std::fs::remove_file(&saved).unwrap();
}

#[cfg(unix)]
#[tokio::test]
async fn stop_failure_still_releases_the_source_and_its_slot() {
    use nix::sys::signal::{Signal, kill};
    use nix::unistd::Pid;

    for capacity_eviction in [false, true] {
        let store = SessionStore::new(1);
        let session = spawn_pipe_session("printf '%s\\n' \"$$\"; exec sleep 10");
        let output = session.output_handle();
        let replay = output.replay_path().unwrap().to_path_buf();
        store.insert_for_test("stop-fault".into(), session).await;
        tokio::time::timeout(Duration::from_secs(3), async {
            let mut changes = output.subscribe();
            while changes.borrow_and_update().total_bytes == 0 {
                changes.changed().await.unwrap();
            }
        })
        .await
        .unwrap();
        let text = output.read(0, 64).await.unwrap().text;
        let pid = text.trim().parse::<i32>().unwrap();
        assert!(pid > 1);
        output.fail_stop_for_testing();

        let (receipt, work) = if capacity_eviction {
            store.claim_capacity_retirement("test").await.unwrap()
        } else {
            store
                .claim_release("stop-fault", None, None)
                .await
                .unwrap()
                .unwrap()
        };
        tokio::time::timeout(
            Duration::from_secs(3),
            store.complete_retirement(work.unwrap()),
        )
        .await
        .expect("retirement must release capture even if the process survives");

        receipt.wait().await.unwrap();
        assert!(output.state().terminal.is_none());
        assert!(store.output("stop-fault").await.is_none());
        assert!(!replay.exists());
        assert!(store.reserve_slot("test").await.is_ok());

        kill(Pid::from_raw(pid), Signal::SIGTERM).unwrap();
        tokio::time::timeout(Duration::from_secs(3), async {
            while output.exit_status().is_none() {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await
        .expect("the exit observer must still reap the process");
    }
}

#[tokio::test]
async fn creation_interest_excludes_a_provisional_source_from_capacity() {
    let store = SessionStore::new(1);
    let session = spawn_pipe_session(&sleep_script(30));
    let output = session.output_handle();
    let creation = output.creation_interest();
    store.insert_for_test("provisional".into(), session).await;
    assert!(store.claim_capacity_retirement("test").await.is_none());
    assert!(store.reserve_slot("test").await.is_err());
    drop(creation);
    let (_, victim) = store.claim_capacity_retirement("test").await.unwrap();
    store.complete_retirement(victim.unwrap()).await;
    assert!(store.output("provisional").await.is_none());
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
    store
        .insert_for_test(
            "session-1".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await;
    store
        .insert_for_test(
            "session-2".to_string(),
            spawn_pipe_session(&sleep_script(2)),
        )
        .await;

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
    assert!(store.output("session-1").await.is_some());
    assert!(store.output("session-2").await.is_some());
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
    let replay_path = rejected.replay_path().unwrap().to_path_buf();
    assert!(replay_path.exists());

    let result = store.insert("session-2".to_string(), rejected).await;
    assert!(matches!(result, Err(super::SessionLimitReached)));
    assert!(
        !replay_path.exists(),
        "rejected session kept its replay dir"
    );
}

#[tokio::test]
async fn pending_reservations_prevent_concurrent_capacity_oversubscription() {
    let store = SessionStore::new(1);
    let reservation = store.reserve_slot("broker-a").await.unwrap();
    assert!(store.reserve_slot("broker-b").await.is_err());
    drop(reservation);
    assert!(store.reserve_slot("broker-b").await.is_ok());
}

#[tokio::test]
async fn admission_counts_pending_and_physical_sources_under_both_limits() {
    let store = SessionStore::new(2);
    let owner_a = ExecOwner::new("a".into(), Default::default(), 1);
    let owner_b = ExecOwner::new("b".into(), Default::default(), 2);
    let SessionAdmission::Reserved(first) = store.admit(&owner_a).unwrap() else {
        panic!("first owner must reserve");
    };
    let error = store.admit(&owner_a).err().unwrap();
    assert_eq!(error.public_details()["limit"], "broker");
    let SessionAdmission::Reserved(second) = store.admit(&owner_b).unwrap() else {
        panic!("second owner must reserve");
    };
    let error = store.admit(&owner_b).err().unwrap();
    assert_eq!(error.public_details()["limit"], "daemon");
    // Commit changes pending into a physical entry, never opening a quota gap.
    store.insert_reserved("physical-a".into(), spawn_pipe_session("echo done"), first);
    assert_eq!(store.pending_count(), 1);
    assert_eq!(store.len().await, 1);
    assert!(
        store.admit(&owner_b).is_err(),
        "another owner's source cannot be evicted"
    );
    drop(second);
    assert!(matches!(
        store.admit(&owner_b).unwrap(),
        SessionAdmission::Reserved(_)
    ));
    let SessionAdmission::Retiring(receipt, Some(work)) = store.admit(&owner_a).unwrap() else {
        panic!("the same owner may retire its physical source");
    };
    assert_eq!(receipt.session_id(), "physical-a");
    store.complete_retirement(work).await;
    assert!(matches!(
        store.admit(&owner_a).unwrap(),
        SessionAdmission::Reserved(_)
    ));
}

async fn assert_admission_victim(finished: [bool; 2], touch_first: bool, expected: &str) {
    let store = SessionStore::new(2);
    let owner = ExecOwner::new("owner".into(), Default::default(), 2);
    for (id, finished) in ["first", "second"].into_iter().zip(finished) {
        let SessionAdmission::Reserved(reservation) = store.admit(&owner).unwrap() else {
            panic!("initial sessions must reserve without eviction");
        };
        let session = spawn_pipe_session(&if finished {
            "echo done".into()
        } else {
            sleep_script(120)
        });
        let output = session.output_handle();
        store.insert_reserved(id.into(), session, reservation);
        if finished {
            assert!(output.wait_finished(Duration::from_secs(10)).await);
        }
        assert_eq!(output.state().finished(), finished);
    }
    // Use distinct, explicit ages rather than depending on clock resolution or
    // subprocess scheduling. A real input poll below must update the first age.
    {
        let mut table = store.table();
        let now = std::time::Instant::now();
        table.sessions.get_mut("first").unwrap().last_touched_at = now - Duration::from_secs(2);
        table.sessions.get_mut("second").unwrap().last_touched_at = now - Duration::from_secs(1);
    }
    if touch_first {
        store.admit_input("first", &owner, false).unwrap();
    }

    let SessionAdmission::Retiring(receipt, Some(work)) = store.admit(&owner).unwrap() else {
        panic!("full capacity must claim a victim through production admission");
    };
    assert_eq!(receipt.session_id(), expected);
    tokio::time::timeout(Duration::from_secs(10), store.complete_retirement(work))
        .await
        .expect("capacity retirement must complete");
    receipt.wait().await.unwrap();
    assert!(store.output(expected).await.is_none());
    assert!(matches!(
        store.admit(&owner).unwrap(),
        SessionAdmission::Reserved(_)
    ));

    let survivor = if expected == "first" {
        "second"
    } else {
        "first"
    };
    let output = store.output(survivor).await.unwrap();
    assert_eq!(
        output.state().finished(),
        finished[usize::from(survivor == "second")]
    );
    tokio::time::timeout(Duration::from_secs(10), store.evict(survivor))
        .await
        .expect("survivor cleanup must complete")
        .unwrap();
}

#[tokio::test]
async fn capacity_admission_prefers_terminal_over_an_older_running_session() {
    assert_admission_victim([false, true], false, "second").await;
}

#[tokio::test]
async fn capacity_admission_uses_last_touch_among_running_sessions() {
    assert_admission_victim([false, false], false, "first").await;
    assert_admission_victim([false, false], true, "second").await;
}

#[tokio::test]
async fn capacity_admission_uses_last_touch_among_terminal_sessions() {
    assert_admission_victim([true, true], false, "first").await;
    assert_admission_victim([true, true], true, "second").await;
}

#[test]
fn expired_generation_reservations_cannot_free_a_later_owners_pending_slot() {
    let store = SessionStore::new(2);
    let expiry = tokio_util::sync::CancellationToken::new();
    let old = ExecOwner::new("old-generation".into(), expiry.clone(), 1);
    let new = ExecOwner::new("new-generation".into(), Default::default(), 1);
    let SessionAdmission::Reserved(old_pending) = store.admit(&old).unwrap() else {
        panic!("old generation must reserve");
    };
    expiry.cancel();
    assert_eq!(
        store.admit(&old).err().unwrap().code.as_str(),
        remote_exec_proto::rpc::RpcErrorCode::DaemonUnavailable.wire_value()
    );
    let SessionAdmission::Reserved(new_pending) = store.admit(&new).unwrap() else {
        panic!("new generation must reserve independently");
    };
    drop(old_pending);
    assert_eq!(store.pending_count(), 1);
    assert_eq!(
        store.admit(&new).err().unwrap().public_details()["limit"],
        "broker"
    );
    drop(new_pending);
    assert!(matches!(
        store.admit(&new).unwrap(),
        SessionAdmission::Reserved(_)
    ));
}

#[tokio::test]
async fn capacity_victims_never_cross_broker_ownership() {
    let store = SessionStore::new(2);
    let broker_a = ExecOwner::new("broker-a".into(), Default::default(), 1);
    let broker_b = ExecOwner::new("broker-b".into(), Default::default(), 1);
    let SessionAdmission::Reserved(reservation) = store.admit(&broker_a).unwrap() else {
        panic!("broker A should reserve its first source");
    };
    store.insert_reserved(
        "session-a".into(),
        spawn_pipe_session(&sleep_script(2)),
        reservation,
    );
    let SessionAdmission::Reserved(reservation) = store.admit(&broker_b).unwrap() else {
        panic!("broker B should reserve its first source");
    };
    store.insert_reserved(
        "session-b".into(),
        spawn_pipe_session(&sleep_script(2)),
        reservation,
    );

    let SessionAdmission::Retiring(receipt, Some(work)) = store.admit(&broker_a).unwrap() else {
        panic!("broker A should retire only its own source");
    };
    assert_eq!(receipt.session_id(), "session-a");
    store.complete_retirement(work).await;
    receipt.wait().await.unwrap();
    assert!(store.output("session-b").await.is_some());
}

#[tokio::test]
async fn source_owner_eviction_stops_capture_and_unacked_attachments_before_releasing_capacity() {
    let store = SessionStore::new(1);
    let reservation = store.reserve_slot("owner-record").await.unwrap();
    store.insert_reserved(
        "expired".into(),
        spawn_pipe_session(&sleep_script(30)),
        reservation,
    );
    let output = store.output("expired").await.unwrap();
    let replay = output.replay_path().unwrap().to_path_buf();
    let mut tail = output.tail(output.attach().unwrap(), 0);
    let attached = tokio::spawn(async move { while tail.recv().await.is_some() {} });
    assert_eq!(store.ids_for_owner("owner-record").await, vec!["expired"]);
    tokio::time::timeout(Duration::from_secs(5), store.evict("expired"))
        .await
        .unwrap()
        .unwrap();
    attached.await.unwrap();
    assert!(store.is_empty().await);
    assert!(!replay.exists());
    assert_eq!(output.attachment_count(), 0);
    assert!(output.attach().is_none());
    assert!(store.reserve_slot("replacement-owner").await.is_ok());
}

#[cfg(unix)]
#[tokio::test]
async fn source_eviction_interrupts_queued_stdin_without_waiting_for_its_writer_lock() {
    let store = SessionStore::new(1);
    let session = session::spawn_test_session(
        &shell_argv("stty raw -echo; printf ready; sleep 30"),
        test_workdir(),
        true,
        &crate::config::ProcessEnvironment::capture_current(),
    )
    .unwrap();
    let output = session.output_handle();
    store.insert("input-blocked".into(), session).await.unwrap();
    tokio::time::timeout(Duration::from_secs(3), async {
        let mut changes = output.subscribe();
        while output.state().total_bytes < 5 {
            changes.changed().await.unwrap();
        }
    })
    .await
    .unwrap();
    let writer = output.input_writer();
    let serial = writer
        .acquire(
            tokio::time::Instant::now() + Duration::from_secs(30),
            &output,
        )
        .await
        .unwrap();
    let queued_writer = tokio::spawn({
        let writer = writer.clone();
        let output = output.clone();
        async move {
            writer
                .write(
                    "queued input",
                    tokio::time::Instant::now() + Duration::from_secs(30),
                    &output,
                )
                .await
        }
    });
    tokio::time::timeout(Duration::from_secs(3), store.evict("input-blocked"))
        .await
        .unwrap()
        .unwrap();
    assert!(queued_writer.await.unwrap().is_err());
    drop(serial);
    assert!(store.is_empty().await);
    assert!(store.reserve_slot("next").await.is_ok());
}

#[tokio::test]
async fn resolved_input_is_revoked_by_removal_without_retaining_source_capacity() {
    let store = SessionStore::new(1);
    store
        .insert_for_test("source".into(), spawn_pipe_session(&sleep_script(30)))
        .await;
    let owner = ExecOwner::new("test".into(), Default::default(), 1);
    let other = ExecOwner::new("other".into(), Default::default(), 1);
    let Err(error) = store.admit_input("source", &other, false) else {
        panic!("another owner acquired a session reference");
    };
    assert_eq!(error.code.as_str(), "unauthorized");
    let (source, permit) = store.admit_input("source", &owner, false).unwrap();
    assert!(permit.is_none());
    source.check_present().unwrap();
    store.evict("source").await.unwrap();
    assert_eq!(
        source.check_present().unwrap_err().code.as_str(),
        "unknown_session"
    );

    // Retaining the old reference neither consumes live quota nor redirects
    // operations to a later registry entry with the same key.
    let reservation = store.reserve_slot("other").await.unwrap();
    store.insert_reserved(
        "source".into(),
        spawn_pipe_session(&sleep_script(30)),
        reservation,
    );
    let (replacement, _) = store.admit_input("source", &other, false).unwrap();
    replacement.check_present().unwrap();
    assert!(source.check_present().is_err());
    store.evict("source").await.unwrap();
}

#[tokio::test]
async fn concurrent_capacity_requests_share_one_claim_and_retirement_survives_a_cancelled_waiter() {
    let store = SessionStore::new(2);
    for id in ["victim", "preserved"] {
        let reservation = store.reserve_slot("same-owner").await.unwrap();
        store.insert_reserved(
            id.into(),
            spawn_pipe_session(&sleep_script(30)),
            reservation,
        );
    }
    let output = store.output("victim").await.unwrap();
    let attached = output.attach().unwrap();
    let (first, second) = tokio::join!(
        store.claim_capacity_retirement("same-owner"),
        store.claim_capacity_retirement("same-owner"),
    );
    let (first, victim) = first.unwrap();
    let (second, duplicate) = second.unwrap();
    assert_eq!(first.session_id(), "victim");
    assert_eq!(second.session_id(), first.session_id());
    assert!(
        duplicate.is_none(),
        "one accepted source retirement owns the work"
    );
    let work = tokio::spawn({
        let store = store.clone();
        async move {
            store.complete_retirement(victim.unwrap()).await;
        }
    });
    let waiting = tokio::spawn({
        let first = first.clone();
        async move { first.wait().await }
    });
    assert!(output.wait_finished(Duration::from_secs(10)).await);
    waiting.abort();
    assert!(waiting.await.unwrap_err().is_cancelled());
    assert!(
        store.output("victim").await.is_some(),
        "attached output remains recoverable"
    );
    drop(attached);
    tokio::time::timeout(Duration::from_secs(3), second.wait())
        .await
        .unwrap()
        .unwrap();
    work.await.unwrap();
    assert!(store.output("victim").await.is_none());
    assert!(
        store.output("preserved").await.is_some(),
        "concurrent admission must not claim another LRU session"
    );
    store.evict("preserved").await.unwrap();
}
