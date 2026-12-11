use super::tests::{completion, pause_next_write, store, wait_saved};
use super::*;
use futures_util::FutureExt;
use std::time::Duration;

#[tokio::test]
async fn idle_writer_releases_the_directory_lock_when_its_last_owner_is_dropped() {
    use remote_exec_host::state_lock::StateLock;
    let root = tempfile::tempdir().unwrap();
    let lock = Arc::new(StateLock::acquire(root.path()).unwrap());
    let store = SessionStore::load(root.path().join(STORE_FILE_NAME), "broker-a", 64, lock)
        .await
        .unwrap();
    drop(store);
    let _new_owner = StateLock::acquire(root.path()).unwrap();
}

#[tokio::test]
async fn accepted_write_retains_the_directory_lock_after_the_store_is_dropped() {
    use remote_exec_host::state_lock::StateLock;
    let root = tempfile::tempdir().unwrap();
    let lock = Arc::new(StateLock::acquire(root.path()).unwrap());
    let released = Arc::downgrade(&lock);
    let store = SessionStore::load(root.path().join(STORE_FILE_NAME), "broker-a", 64, lock)
        .await
        .unwrap();
    let record = store
        .insert_new(
            "target".into(),
            "daemon".into(),
            "private".into(),
            "instance".into(),
            TranscriptEndpoint::EmbeddedLocal,
        )
        .await
        .unwrap();
    let mut gate = pause_next_write(&store);
    let mut update = Box::pin(store.set_intent(&record.session_id, ExecCloseCause::Stopped));
    assert!(update.as_mut().now_or_never().is_none());
    gate.entered().await;
    drop(update);
    drop(store);
    assert!(StateLock::acquire(root.path()).is_err());
    drop(gate);
    tokio::time::timeout(Duration::from_secs(5), async {
        while released.upgrade().is_some() {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("accepted write must finish and release the directory lock");
    let _new_owner = StateLock::acquire(root.path()).unwrap();
    let saved = decode_store(
        &std::fs::read(root.path().join(STORE_FILE_NAME)).unwrap(),
        "broker-a",
    )
    .unwrap();
    assert_eq!(
        saved.sessions[&record.session_id].intent,
        Some(ExecCloseCause::Stopped)
    );
}

#[tokio::test]
async fn saved_snapshot_only_releases_waiters_for_its_own_generation() {
    let (_dir, store, record) = store().await;
    let mut first_write = pause_next_write(&store);
    let mut first = Box::pin(store.set_intent(&record.session_id, ExecCloseCause::Stopped));
    assert!(first.as_mut().now_or_never().is_none());
    first_write.entered().await;

    let mut second = Box::pin(store.complete(&record.session_id, 0, completion()));
    assert!(second.as_mut().now_or_never().is_none());
    let mut second_write = pause_next_write(&store);
    drop(first_write);
    second_write.entered().await;
    first.await.unwrap();
    assert!(second.as_mut().now_or_never().is_none());
    assert_eq!(
        store.snapshot(&record.session_id).unwrap().completion,
        Some(completion())
    );
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert_eq!(
        saved.sessions[&record.session_id].intent,
        Some(ExecCloseCause::Stopped)
    );
    assert!(saved.sessions[&record.session_id].completion.is_none());
    drop(second_write);
    second.await.unwrap();
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn cancelled_insertion_is_removed_after_its_in_flight_snapshot() {
    let (_dir, store, template) = store().await;
    let record = SessionRecord {
        session_id: "sess_cancelled".into(),
        ..template
    };
    let mut first_write = pause_next_write(&store);
    let mut insertion = Box::pin(store.insert_allocated(
        record.clone(),
        store.reserve_slot(),
        checkpoint_deadline(),
    ));
    assert!(insertion.as_mut().now_or_never().is_none());
    first_write.entered().await;
    assert_eq!(store.occupied_slots(), 2);
    assert_eq!(store.pending_count(), 0);
    // The provisional mapping belongs to the insertion, not an eviction job.
    let cancel = tokio_util::sync::CancellationToken::new();
    assert_ne!(
        store
            .claim_eviction(&cancel)
            .await
            .unwrap()
            .unwrap()
            .session_id,
        record.session_id
    );
    assert!(store.claim_eviction(&cancel).await.unwrap().is_none());

    drop(insertion);
    assert!(store.snapshot(&record.session_id).is_none());
    assert_eq!(store.occupied_slots(), 1);
    let mut deletion = pause_next_write(&store);
    drop(first_write);
    deletion.entered().await;
    // Cancellation cannot revoke an already accepted atomic replacement.
    // The following write is responsible for removing that older disk record.
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert!(saved.sessions.contains_key(&record.session_id));
    assert!(store.snapshot(&record.session_id).is_none());
    drop(deletion);
    wait_saved(&store).await;
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert!(!saved.sessions.contains_key(&record.session_id));
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn saved_insertion_wakes_capacity_waiters_when_it_becomes_evictable() {
    let (_dir, mut store, template) = store().await;
    store.remove(&template.session_id).await.unwrap();
    store.capacity = 1;
    let record = SessionRecord {
        session_id: "sess_provisional".into(),
        ..template
    };
    let cancel = tokio_util::sync::CancellationToken::new();
    let mut gate = pause_next_write(&store);
    let mut insertion = Box::pin(store.insert_allocated(
        record.clone(),
        store.reserve_slot(),
        checkpoint_deadline(),
    ));
    assert!(insertion.as_mut().now_or_never().is_none());
    gate.entered().await;
    assert_eq!(store.occupied_slots(), store.capacity());
    assert!(store.claim_eviction(&cancel).await.unwrap().is_none());

    // Register after reservation transfer, while the save is explicitly
    // blocked: that earlier notification cannot wake this capacity waiter.
    let capacity = store.capacity_changes();
    let notified = capacity.notified();
    tokio::pin!(notified);
    notified.as_mut().enable();
    assert!(notified.as_mut().now_or_never().is_none());
    drop(gate);
    insertion.await.unwrap();
    tokio::time::timeout(Duration::from_secs(1), &mut notified)
        .await
        .expect("saving a provisional row must wake admission to retry eviction");
    assert_eq!(
        store
            .claim_eviction(&cancel)
            .await
            .unwrap()
            .unwrap()
            .session_id,
        record.session_id
    );
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn timed_out_insertion_does_not_cancel_the_writer_or_its_deletion() {
    let (_dir, store, template) = store().await;
    let record = SessionRecord {
        session_id: "sess_timeout".into(),
        ..template
    };
    let mut gate = pause_next_write(&store);
    let mut insertion = Box::pin(store.insert_allocated(
        record.clone(),
        store.reserve_slot(),
        tokio::time::Instant::now() + Duration::from_millis(100),
    ));
    assert!(insertion.as_mut().now_or_never().is_none());
    gate.entered().await;
    let error = insertion.await.unwrap_err();
    assert!(format!("{error:#}").contains("checkpoint timed out"));
    assert!(store.snapshot(&record.session_id).is_none());
    drop(gate);
    wait_saved(&store).await;
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert!(!saved.sessions.contains_key(&record.session_id));
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn cleanup_does_not_wait_for_io_but_shutdown_joins_the_final_checkpoint() {
    let (_dir, store, record) = store().await;
    let mut gate = pause_next_write(&store);
    let mut update = Box::pin(store.set_intent(&record.session_id, ExecCloseCause::Stopped));
    assert!(update.as_mut().now_or_never().is_none());
    gate.entered().await;
    assert!(
        store
            .complete_cleanup(&record.session_id, completion())
            .now_or_never()
            .is_some()
    );
    assert!(
        store
            .remove_after_cleanup(&record.session_id)
            .now_or_never()
            .is_some()
    );
    assert!(store.snapshot(&record.session_id).is_none());
    let mut shutdown = Box::pin(store.shutdown());
    assert!(shutdown.as_mut().now_or_never().is_none());
    drop(gate);
    shutdown.await.unwrap();
    update.await.unwrap();
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert!(saved.sessions.is_empty());
    // Repeated shutdown never creates another writer.
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn shutdown_includes_capture_published_during_its_final_write() {
    let (_dir, store, record) = store().await;
    let mut gate = pause_next_write(&store);
    let mut shutdown = Box::pin(store.shutdown());
    assert!(shutdown.as_mut().now_or_never().is_none());
    gate.entered().await;
    // Capture normally piggybacks other checkpoints without scheduling one.
    store.capture(&record.session_id, 42);
    drop(gate);
    tokio::time::timeout(Duration::from_secs(5), shutdown)
        .await
        .unwrap()
        .unwrap();
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert_eq!(saved.sessions[&record.session_id].captured_through, 42);
}

#[tokio::test]
async fn failed_structural_checkpoint_keeps_state_and_native_error_until_recovery() {
    let (_dir, store, record) = store().await;
    std::fs::remove_file(store.path.as_ref()).unwrap();
    std::fs::create_dir(store.path.as_ref()).unwrap();
    let error = store.request_stop(&record.session_id).await.unwrap_err();
    assert_eq!(
        store.intent(&record.session_id),
        Some(ExecCloseCause::Stopped)
    );
    assert!(format!("{error:#}").contains("applied in memory"));
    assert!(error.chain().any(|error| error.is::<std::io::Error>()));
    assert!(
        store
            .complete(&record.session_id, 0, completion())
            .await
            .is_err()
    );
    assert_eq!(store.completion(&record.session_id), Some(completion()));
    std::fs::remove_dir(store.path.as_ref()).unwrap();
    wait_saved(&store).await;
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert_eq!(
        saved.sessions[&record.session_id].intent,
        Some(ExecCloseCause::Stopped)
    );
    assert_eq!(
        saved.sessions[&record.session_id].completion,
        Some(completion())
    );
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn structural_update_preempts_delivery_debounce_without_postponing_it() {
    let (_dir, store, record) = store().await;
    store.capture(&record.session_id, 10);
    store.publish_delivered(&record.session_id, 5, false);
    let mut gate = pause_next_write(&store);
    let mut update = Box::pin(store.set_intent(&record.session_id, ExecCloseCause::Stopped));
    assert!(update.as_mut().now_or_never().is_none());
    // If structural writes inherited the delivery timer this would time out.
    tokio::time::timeout(Duration::from_millis(500), gate.entered())
        .await
        .unwrap();
    drop(gate);
    update.await.unwrap();
    let saved = decode_store(&std::fs::read(store.path.as_ref()).unwrap(), "broker-a").unwrap();
    assert_eq!(
        saved.sessions[&record.session_id].delivery,
        SessionDelivery::Pending(5)
    );
    store.shutdown().await.unwrap();
}

#[tokio::test]
async fn shutdown_bypasses_retry_backoff_and_reports_a_failed_final_save() {
    let (_dir, store, record) = store().await;
    std::fs::remove_file(store.path.as_ref()).unwrap();
    std::fs::create_dir(store.path.as_ref()).unwrap();
    assert!(
        store
            .set_intent(&record.session_id, ExecCloseCause::Stopped)
            .await
            .is_err()
    );
    let mut gate = pause_next_write(&store);
    let mut shutdown = Box::pin(store.shutdown());
    assert!(shutdown.as_mut().now_or_never().is_none());
    gate.entered().await;
    drop(gate);
    assert!(shutdown.await.is_err());
    assert_eq!(
        store.snapshot(&record.session_id).unwrap().intent,
        Some(ExecCloseCause::Stopped)
    );
}
