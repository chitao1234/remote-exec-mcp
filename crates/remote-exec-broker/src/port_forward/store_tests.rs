use super::*;
use remote_exec_proto::public::ForwardPortProtocol;

fn all() -> PortForwardFilter {
    PortForwardFilter {
        listen_side: None,
        connect_side: None,
        forward_ids: Vec::new(),
    }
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
            spec: ForwardPortSpec {
                listen_endpoint: "127.0.0.1:1234".into(),
                connect_endpoint: "127.0.0.1:5678".into(),
                protocol: ForwardPortProtocol::Tcp,
            },
            listen_owner: SideOwner {
                name: "listen".into(),
                daemon_instance_id: "instance".into(),
            },
            connect_owner: SideOwner {
                name: "connect".into(),
                daemon_instance_id: "instance".into(),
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

#[tokio::test]
async fn unstarted_reservations_are_hidden_and_drop_without_history() {
    let store = PortForwardStore::default();
    let id = add(&store, "reserved", RuntimeState::Reserved);
    let guard = reservation(&store, &id);
    assert!(store.list(&all()).await.is_empty());
    assert!(!store.has_forward_involving("listen").await);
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
            deadline: tokio::time::Instant::now() + FORWARD_TASK_STOP_TIMEOUT,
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
    assert!(!store.has_forward_involving("listen").await);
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
            DomainError::new(RpcErrorCode::PortReadFailed, "relay failed")
                .with_details(serde_json::json!({"source":"relay"})),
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
        let mut cleanup = DomainError::new(
            RpcErrorCode::ForwardCleanupUnconfirmed,
            "remote removal is unconfirmed",
        );
        cleanup.forward_cleanup = Some(remote_exec_proto::wire_contract::ForwardCleanupContext {
            listen_endpoint: "127.0.0.1:1".into(),
            connect_endpoint: "127.0.0.1:2".into(),
            unconfirmed: vec![remote_exec_proto::wire_contract::ForwardUnconfirmed {
                side: "listen".into(),
                roles: vec![remote_exec_proto::wire_contract::ForwardRole::Listen],
                error: DomainError::new(RpcErrorCode::DaemonUnavailable, "disconnected").summary(),
            }],
        });
        store.finished(&id, Some(cleanup.clone()));
        let terminal = store.list(&all()).await;
        assert_eq!(terminal[0].phase, ForwardPortPhase::Failed);
        let error = terminal[0].error.as_ref().unwrap();
        if let Some(original) = original {
            assert_eq!(error.code, original.code);
            assert_eq!(error.public_details()["source"], "relay");
            assert_eq!(
                error.public_details()["cleanup"]["code"],
                "forward_cleanup_unconfirmed"
            );
        } else {
            assert_eq!(*error, cleanup);
        }
        assert!(!store.has_forward_involving("listen").await);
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
