use super::*;
use remote_exec_proto::public::ForwardPortProtocol;

fn all() -> PortForwardFilter {
    PortForwardFilter {
        listen_side: None,
        connect_side: None,
        forward_ids: Vec::new(),
    }
}

fn listen_instance() -> DaemonInstance {
    DaemonInstance::new("listen-daemon".into(), "listen-instance".into())
}

fn add(store: &PortForwardStore, name: &str, state: RuntimeState) -> ForwardId {
    let id = ForwardId::new(name);
    let finished = matches!(state, RuntimeState::Finished { .. });
    store.records.fetch_add(1, Ordering::Relaxed);
    store.state.write().unwrap().insert(
        id.clone(),
        Arc::new(Mutex::new(RuntimeData {
            forward_id: id.clone(),
            listen_side: "listen".into(),
            connect_side: "connect".into(),
            listen_instance: listen_instance(),
            connect_instance: DaemonInstance::new(
                "connect-daemon".into(),
                "connect-instance".into(),
            ),
            spec: ForwardPortSpec {
                listen_endpoint: "127.0.0.1:1234".into(),
                connect_endpoint: "127.0.0.1:5678".into(),
                protocol: ForwardPortProtocol::Tcp,
            },
            state,
            cancel: CancellationToken::new(),
            completion: watch::channel(finished).0,
            active_tcp_streams: 0,
            record: Arc::new(ForwardRecordPermit(store.records.clone())),
        })),
    );
    id
}

fn finished(reason: FinishReason) -> RuntimeState {
    RuntimeState::Finished {
        reason,
        cleanup: None,
        expires_at: None,
    }
}

fn expiry(store: &PortForwardStore, id: &ForwardId) -> Option<Instant> {
    let state = store.state.read().unwrap();
    match runtime_lock(state.get(id).unwrap()).state {
        RuntimeState::Finished { expires_at, .. } => expires_at,
        _ => None,
    }
}

fn reservation(store: &PortForwardStore, id: &ForwardId) -> OpenForwardReservation {
    OpenForwardReservation {
        forward_id: id.clone(),
        store: store.clone(),
        runtime: store.state.read().unwrap().get(id).unwrap().clone(),
    }
}

#[tokio::test(start_paused = true)]
async fn close_waits_for_the_owner_beyond_the_old_two_second_budget() {
    use futures_util::FutureExt;
    let store = PortForwardStore::default();
    let id = add(&store, "slow-close", RuntimeState::Opening);
    let ids = [id.clone()];
    let mut close = Box::pin(store.close(&ids));
    assert!(close.as_mut().now_or_never().is_none());
    assert_eq!(
        store.close_deadline(&id),
        tokio::time::Instant::now() + Duration::from_secs(30)
    );
    tokio::time::advance(Duration::from_secs(3)).await;
    assert!(close.as_mut().now_or_never().is_none());
    store.finished(&id, None);
    let result = close.await.unwrap();
    assert_eq!(result[0].phase, ForwardPortPhase::Closed);
}

#[tokio::test(start_paused = true)]
async fn repeated_close_does_not_restart_the_owner_or_caller_deadline() {
    use futures_util::FutureExt;
    let store = PortForwardStore::default();
    let id = add(&store, "already-closing", RuntimeState::Opening);
    store.begin_close(&id, FinishReason::RequestedClose);
    let deadline = store.close_deadline(&id);
    tokio::time::advance(Duration::from_secs(20)).await;
    let ids = [id.clone()];
    let mut close = Box::pin(store.close(&ids));
    assert!(close.as_mut().now_or_never().is_none());
    assert_eq!(store.close_deadline(&id), deadline);
    tokio::time::advance(Duration::from_secs(10)).await;
    let error = close.await.unwrap_err();
    assert_eq!(
        error.downcast_ref::<DomainError>().unwrap().code.as_str(),
        RpcErrorCode::RequestTimeout.wire_value()
    );
    // The owner still owes a result; ending this wait neither invents one nor
    // cancels cleanup. A later published result remains available to close.
    assert_eq!(store.list(&all()).await[0].phase, ForwardPortPhase::Closing);
    store.finished(&id, None);
    assert_eq!(
        store.close(&ids).await.unwrap()[0].phase,
        ForwardPortPhase::Closed
    );
}

#[tokio::test(start_paused = true)]
async fn batch_close_has_one_total_budget_instead_of_one_per_record() {
    use futures_util::FutureExt;
    let store = PortForwardStore::default();
    let first = add(&store, "first", RuntimeState::Opening);
    let second = add(&store, "second", RuntimeState::Opening);
    let ids = [first.clone(), second.clone()];
    let started = tokio::time::Instant::now();
    let mut close = Box::pin(store.close(&ids));
    assert!(close.as_mut().now_or_never().is_none());
    tokio::time::advance(Duration::from_secs(20)).await;
    store.finished(&first, None);
    assert!(close.as_mut().now_or_never().is_none());
    tokio::time::advance(Duration::from_secs(10)).await;
    assert!(close.await.is_err());
    let elapsed = tokio::time::Instant::now() - started;
    assert!(
        elapsed >= FORWARD_CLOSE_TIMEOUT
            && elapsed < FORWARD_CLOSE_TIMEOUT + Duration::from_secs(1)
    );
    store.finished(&second, None);
}

#[tokio::test]
async fn unstarted_reservations_are_hidden_and_drop_without_history() {
    let store = PortForwardStore::default();
    let id = add(&store, "reserved", RuntimeState::Reserved);
    let guard = reservation(&store, &id);
    assert!(store.list(&all()).await.is_empty());
    assert!(!store.has_forward_involving(&listen_instance()));
    assert!(store.close(&[id.clone()]).await.is_err());
    assert!(runtime_lock(&guard.runtime).occupies_open_slot());
    drop(guard);
    assert!(store.state.read().unwrap().is_empty());
}

#[tokio::test]
async fn batch_cancellation_and_start_transfer_ownership_once() {
    let store = PortForwardStore::default();
    let unstarted = add(&store, "reserved", RuntimeState::Reserved);
    let cancelled = reservation(&store, &unstarted);
    let started = add(&store, "started", RuntimeState::Reserved);
    let (_, cancel) = reservation(&store, &started).start().unwrap();
    store.abandon(&[unstarted.clone(), started.clone()]);
    assert!(
        cancelled.start().is_err(),
        "cancelled reservation must not restart"
    );
    assert!(cancel.is_cancelled());
    let entries = store.list(&all()).await;
    assert_eq!(entries.len(), 1);
    assert_eq!(entries[0].forward_id, started);
    assert_eq!(entries[0].phase, ForwardPortPhase::Closing);
    store.finished(&started, None);
    assert_eq!(store.list(&all()).await[0].phase, ForwardPortPhase::Closed);
}

#[tokio::test]
async fn terminal_retention_starts_only_on_publication_and_never_refreshes() {
    for reason in [
        FinishReason::RequestedClose,
        FinishReason::Failed(DomainError::new(
            RpcErrorCode::PortReadFailed,
            "relay failed",
        )),
    ] {
        let store = PortForwardStore::default();
        let id = add(&store, "terminal", finished(reason));
        let entries = store.list(&all()).await;
        assert_eq!(entries.len(), 1);
        assert_eq!(
            expiry(&store, &id),
            None,
            "internal snapshot is not publication"
        );
        drop(store.handoff(&entries));
        assert_eq!(
            expiry(&store, &id),
            None,
            "abandoned MCP result must not start retention"
        );
        let filtered = store
            .list(&PortForwardFilter {
                listen_side: Some("other".into()),
                ..all()
            })
            .await;
        store.handoff(&filtered).accept();
        assert_eq!(
            expiry(&store, &id),
            None,
            "filtered result did not contain the terminal entry"
        );
        let before = Instant::now();
        store.handoff(&entries).accept();
        let first = expiry(&store, &id).unwrap();
        assert!(
            first >= before + FINISHED_RETENTION && first <= Instant::now() + FINISHED_RETENTION
        );
        // A later observation keeps the first deadline, including repeated close.
        let closed = store.close(&[id.clone()]).await.unwrap();
        store.handoff(&closed).accept();
        store.handoff(&store.list(&all()).await).accept();
        assert_eq!(expiry(&store, &id), Some(first));
        PortForwardStore::prune(
            &mut store.state.write().unwrap(),
            first - Duration::from_nanos(1),
        );
        assert_eq!(store.list(&all()).await.len(), 1);
        PortForwardStore::prune(&mut store.state.write().unwrap(), first);
        assert!(store.list(&all()).await.is_empty());
    }
}

#[tokio::test]
async fn closing_observation_does_not_start_finished_retention_or_expire_live_work() {
    let store = PortForwardStore::default();
    let id = add(
        &store,
        "closing",
        RuntimeState::Closing {
            reason: FinishReason::RequestedClose,
            deadline: tokio::time::Instant::now() + FORWARD_CLOSE_TIMEOUT,
        },
    );
    let closing = store.list(&all()).await;
    store.handoff(&closing).accept();
    PortForwardStore::prune(
        &mut store.state.write().unwrap(),
        Instant::now() + Duration::from_secs(600),
    );
    assert_eq!(store.list(&all()).await[0].phase, ForwardPortPhase::Closing);
    store.finished(&id, None);
    assert_eq!(expiry(&store, &id), None);
    // An accepted old Closing snapshot cannot retroactively observe Finished.
    store.handoff(&closing).accept();
    assert_eq!(expiry(&store, &id), None);
    assert!(!store.has_forward_involving(&listen_instance()));
}

#[tokio::test]
async fn first_terminal_reason_survives_cleanup_and_repeated_close() {
    for failure_first in [true, false] {
        let store = PortForwardStore::default();
        let id = add(&store, "reason", RuntimeState::Opening);
        let failure = FinishReason::Failed(DomainError::new(
            RpcErrorCode::PortConnectFailed,
            "original failure",
        ));
        let first = if failure_first {
            failure.clone()
        } else {
            FinishReason::RequestedClose
        };
        let second = if failure_first {
            FinishReason::RequestedClose
        } else {
            failure
        };
        store.begin_close(&id, first);
        store.begin_close(&id, second);
        store.finished(&id, None);
        let closed = store.close(&[id.clone()]).await.unwrap();
        assert_eq!(
            closed[0].phase,
            if failure_first {
                ForwardPortPhase::Failed
            } else {
                ForwardPortPhase::Closed
            }
        );
        assert_eq!(
            closed[0].error.as_ref().map(|error| error.message.as_str()),
            failure_first.then_some("original failure")
        );
        assert_eq!(
            serde_json::to_value(store.list(&all()).await).unwrap(),
            serde_json::to_value(closed).unwrap()
        );
    }
}

#[tokio::test]
async fn close_keeps_its_result_even_after_history_is_removed() {
    let store = PortForwardStore::default();
    let id = add(&store, "pinned", RuntimeState::Opening);
    let waiting_store = store.clone();
    let waiting_id = id.clone();
    let waiting = tokio::spawn(async move { waiting_store.close(&[waiting_id]).await });
    tokio::task::yield_now().await;
    assert_eq!(store.list(&all()).await[0].phase, ForwardPortPhase::Closing);
    store.finished(&id, None);
    // No await between finishing and removal: the waiter still owns the same
    // runtime, independent of whether the registry retains its history.
    store.state.write().unwrap().remove(&id);
    let result = waiting.await.unwrap().unwrap();
    assert_eq!(result.len(), 1);
    assert_eq!(result[0].forward_id, id);
    assert_eq!(result[0].phase, ForwardPortPhase::Closed);
}

#[tokio::test]
async fn dropped_batch_interest_closes_active_members_but_publication_releases_interest() {
    let store = PortForwardStore::default();
    let first = add(
        &store,
        "unpublished",
        RuntimeState::Active {
            binding: None,
            error: None,
        },
    );
    let second = add(
        &store,
        "published",
        RuntimeState::Active {
            binding: None,
            error: None,
        },
    );
    let interest = OpenBatchInterest::new(store.clone(), vec![first.clone()]);
    drop(store.handoff(&[]).with_batch(interest));
    let interest = OpenBatchInterest::new(store.clone(), vec![second.clone()]);
    store.handoff(&[]).with_batch(interest).accept();
    let entries = store.list(&all()).await;
    assert_eq!(
        entries
            .iter()
            .find(|entry| entry.forward_id == first)
            .unwrap()
            .phase,
        ForwardPortPhase::Closing
    );
    assert_eq!(
        entries
            .iter()
            .find(|entry| entry.forward_id == second)
            .unwrap()
            .phase,
        ForwardPortPhase::Reconnecting
    );
}

#[tokio::test]
async fn text_only_mcp_result_also_publishes_terminal_observation() {
    let store = PortForwardStore::default();
    let id = add(&store, "text-only", finished(FinishReason::RequestedClose));
    let entries = store.list(&all()).await;
    let output = crate::mcp_server::ToolCallOutput::text_and_structured(
        "closed".into(),
        serde_json::json!({"forwards":entries}),
    )
    .with_forward_handoff(store.handoff(&entries));
    let result = output.into_call_tool_result(false);
    assert!(result.structured_content.is_none());
    assert!(
        expiry(&store, &id).is_some(),
        "text-only publication has the same observation boundary"
    );
}

#[tokio::test]
async fn shutdown_closes_live_owner_when_expired_finished_history_exists() {
    let store = PortForwardStore::default();
    add(
        &store,
        "expired",
        RuntimeState::Finished {
            reason: FinishReason::RequestedClose,
            cleanup: None,
            expires_at: Some(Instant::now() - Duration::from_secs(1)),
        },
    );
    let id = add(
        &store,
        "live",
        RuntimeState::Active {
            binding: None,
            error: None,
        },
    );
    let cancel = {
        let state = store.state.read().unwrap();
        runtime_lock(state.get(&id).unwrap()).cancel.clone()
    };
    let owner_store = store.clone();
    let owner_id = id.clone();
    let owner = tokio::spawn(async move {
        cancel.cancelled().await;
        owner_store.finished(&owner_id, None);
    });
    close_all(&store).await;
    owner.await.unwrap();
    let entries = store.list(&all()).await;
    assert_eq!(entries.len(), 1);
    assert_eq!(entries[0].forward_id, id);
    assert_eq!(entries[0].phase, ForwardPortPhase::Closed);
}

#[tokio::test]
async fn unconfirmed_cleanup_finishes_once_and_preserves_original_failure() {
    for original in [
        None,
        Some(
            DomainError::new(RpcErrorCode::PortReadFailed, "relay failed").with_extension(
                "source",
                remote_exec_proto::id_tlv::extensions::ExtensionValue::string("relay"),
            ),
        ),
    ] {
        let store = PortForwardStore::default();
        let id = add(&store, "cleanup", RuntimeState::Opening);
        store.begin_close(
            &id,
            original
                .clone()
                .map(FinishReason::Failed)
                .unwrap_or(FinishReason::RequestedClose),
        );
        let cleanup = remote_exec_proto::public::ForwardCleanupResult {
            listen_endpoint: "127.0.0.1:1".into(),
            connect_endpoint: "127.0.0.1:2".into(),
            unconfirmed: vec![remote_exec_proto::public::ForwardUnconfirmed {
                side: "listen".into(),
                roles: vec![remote_exec_proto::wire_contract::ForwardRole::Listen],
                error: DomainError::new(RpcErrorCode::DaemonUnavailable, "disconnected"),
            }],
        };
        store.finished(&id, Some(cleanup.clone()));
        let terminal = store.list(&all()).await;
        assert_eq!(terminal[0].phase, ForwardPortPhase::Failed);
        assert_eq!(terminal[0].cleanup.as_ref().unwrap().unconfirmed.len(), 1);
        if let Some(original) = original {
            let error = terminal[0].error.as_ref().unwrap();
            assert_eq!(error.code, original.code);
            assert_eq!(error.public_details()["source"], "relay");
        } else {
            assert!(terminal[0].error.is_none());
        }
        assert!(!store.has_forward_involving(&listen_instance()));
        store.finished(&id, None);
        let repeated = store.close(&[id]).await.unwrap();
        assert_eq!(
            serde_json::to_value(repeated).unwrap(),
            serde_json::to_value(terminal).unwrap()
        );
    }
}

#[tokio::test]
async fn record_capacity_follows_history_and_real_cleanup_ownership() {
    let store = PortForwardStore::default();
    let id = add(&store, "record", finished(FinishReason::RequestedClose));
    let remote_cleanup = runtime_lock(store.state.read().unwrap().get(&id).unwrap())
        .record
        .clone();
    let terminal = store.list(&all()).await;
    store.handoff(&terminal).accept();
    let deadline = expiry(&store, &id).unwrap();
    PortForwardStore::prune(&mut store.state.write().unwrap(), deadline);
    assert!(store.list(&all()).await.is_empty());
    assert_eq!(
        store.records.load(Ordering::Relaxed),
        1,
        "history expiry cannot release actual cleanup capacity"
    );
    drop(remote_cleanup);
    assert_eq!(store.records.load(Ordering::Relaxed), 0);
}
