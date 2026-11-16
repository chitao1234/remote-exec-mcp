use std::time::Duration;

use remote_exec_mux::{RpcOperation, read_response_json, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::TargetInfoResponse;
use remote_exec_proto::wire_contract::Activate;

mod support;

#[tokio::test]
async fn uncommitted_candidates_cannot_fence_the_incumbent_or_dispatch_business() {
    let fixture = support::spawn::spawn_daemon("candidate-host").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let mut candidate = fixture.connect_candidate_as("owner").await.unwrap();
    assert_eq!(
        candidate.welcome.metadata.daemon_id,
        candidate.welcome.daemon_id
    );
    let mut premature = candidate.write_request(RpcOperation::TargetInfo, &()).await;
    assert!(
        tokio::time::timeout(
            Duration::from_millis(100),
            read_response_json::<TargetInfoResponse>(&mut premature, RpcOperation::TargetInfo),
        )
        .await
        .is_err(),
        "candidate dispatched a business request before Activate"
    );
    assert_eq!(incumbent.target_info().await.target, "candidate-host");
    write_json(
        &mut candidate.control,
        MessageKind::Activate,
        &Activate {
            connection_id: incumbent.welcome.connection_id.clone(),
        },
    )
    .await
    .unwrap();
    tokio::time::timeout(Duration::from_secs(2), candidate.client.wait_closed())
        .await
        .unwrap();
    assert_eq!(incumbent.target_info().await.target, "candidate-host");

    let cancelled = fixture.connect_candidate_as("owner").await.unwrap();
    cancelled.client.close();
    cancelled.client.wait_closed().await;
    assert_eq!(incumbent.target_info().await.target, "candidate-host");
}

#[tokio::test]
async fn only_one_candidate_can_replace_the_connection_they_both_observed() {
    let fixture = support::spawn::spawn_daemon("candidate-host").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let mut first = fixture.connect_candidate_as("owner").await.unwrap();
    let mut stale = fixture.connect_candidate_as("owner").await.unwrap();
    first.activate().await.unwrap();
    tokio::time::timeout(Duration::from_secs(2), incumbent.client.wait_closed())
        .await
        .unwrap();
    stale.activate().await.unwrap_err();
    assert_eq!(first.target_info().await.target, "candidate-host");
    // A fresh candidate observes the new incumbent and can recover immediately.
    let replacement = fixture.connect_mux_as("owner").await.unwrap();
    assert_eq!(replacement.target_info().await.target, "candidate-host");
}

#[tokio::test]
async fn a_committed_candidate_does_not_revive_the_incumbent_if_its_ack_is_abandoned() {
    let fixture = support::spawn::spawn_daemon("candidate-host").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let mut candidate = fixture.connect_candidate_as("owner").await.unwrap();
    write_json(
        &mut candidate.control,
        MessageKind::Activate,
        &Activate {
            connection_id: candidate.welcome.connection_id.clone(),
        },
    )
    .await
    .unwrap();
    // Observing the incumbent close proves activation committed; deliberately
    // abandon the acknowledgement instead of attempting to undo that commit.
    tokio::time::timeout(Duration::from_secs(2), incumbent.client.wait_closed())
        .await
        .unwrap();
    candidate.client.close();
    candidate.client.wait_closed().await;
    let fresh = fixture.connect_mux_as("owner").await.unwrap();
    assert_eq!(fresh.target_info().await.target, "candidate-host");
    assert!(incumbent.client.is_closed());
}

#[tokio::test]
async fn active_transports_hold_their_admission_slot_until_the_driver_closes() {
    let fixture =
        support::spawn::spawn_daemon_with_extra_config("one-connection", "max_connections = 1\n")
            .await;
    // The startup readiness connection may still be completing its teardown.
    let first = tokio::time::timeout(Duration::from_secs(2), async {
        loop {
            match fixture.connect_mux_as("owner").await {
                Ok(mux) => break mux,
                Err(_) => tokio::task::yield_now().await,
            }
        }
    })
    .await
    .unwrap();
    assert!(
        fixture.connect_candidate_as("owner").await.is_err(),
        "an active transport failed to consume max_connections"
    );
    assert_eq!(first.target_info().await.target, "one-connection");
    first.client.close();
    first.client.wait_closed().await;
    let next = tokio::time::timeout(Duration::from_secs(2), async {
        loop {
            match fixture.connect_mux_as("owner").await {
                Ok(mux) => break mux,
                Err(_) => tokio::task::yield_now().await,
            }
        }
    })
    .await
    .unwrap();
    assert_eq!(next.target_info().await.target, "one-connection");
}

#[cfg(feature = "tls")]
#[tokio::test]
async fn shutdown_joins_a_silent_tls_client_and_an_unactivated_candidate() {
    let mut fixture = support::spawn::spawn_daemon_over_tls("tls-shutdown").await;
    let _silent = tokio::net::TcpStream::connect(fixture.addr).await.unwrap();
    let candidate = fixture.connect_candidate_as("candidate").await.unwrap();
    tokio::time::timeout(Duration::from_secs(2), fixture.shutdown())
        .await
        .expect("daemon shutdown waited for the TLS or application handshake timeout");
    tokio::time::timeout(Duration::from_secs(2), candidate.client.wait_closed())
        .await
        .unwrap();
}
