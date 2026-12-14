use std::time::Duration;

use crate::support::rpc_codec::read_reply;

use remote_exec_proto::generated::contract::{MAX_PROTOCOL_MINOR, MessageKind};
use remote_exec_proto::wire_contract::{Activate, Hello};

mod support;

#[tokio::test]
async fn unsupported_minor_range_closes_only_the_candidate_and_reconnects() {
    let fixture = support::spawn::spawn_daemon("minor-range").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let tcp = tokio::net::TcpStream::connect(fixture.addr).await.unwrap();
    let (candidate, _, _) = remote_exec_mux::start_client(Box::new(tcp), Default::default());
    let mut control = candidate.open_stream().await.unwrap();
    remote_exec_mux::write_hello(
        &mut control,
        &Hello {
            min_minor: MAX_PROTOCOL_MINOR + 1,
            max_minor: MAX_PROTOCOL_MINOR + 1,
            broker_id: support::mux_client::canonical_test_broker_id("owner"),
        },
    )
    .await
    .unwrap();
    let error = tokio::time::timeout(
        Duration::from_secs(2),
        remote_exec_mux::read_welcome(&mut control),
    )
    .await
    .expect("unsupported Hello must be rejected")
    .unwrap_err();
    assert!(
        matches!(error, remote_exec_mux::MuxError::Frame(_)),
        "{error}"
    );
    tokio::time::timeout(Duration::from_secs(2), candidate.wait_closed())
        .await
        .unwrap();
    incumbent.assert_alive().await;

    let replacement = fixture.connect_mux_as("owner").await.unwrap();
    replacement.assert_alive().await;
    tokio::time::timeout(Duration::from_secs(2), incumbent.client.wait_closed())
        .await
        .unwrap();
}

#[tokio::test]
async fn noncanonical_broker_uuid_is_rejected_without_fencing_the_incumbent() {
    let fixture = support::spawn::spawn_daemon("bad-identity").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let tcp = tokio::net::TcpStream::connect(fixture.addr).await.unwrap();
    let (candidate, _, _) = remote_exec_mux::start_client(Box::new(tcp), Default::default());
    let mut control = candidate.open_stream().await.unwrap();
    remote_exec_mux::write_hello(
        &mut control,
        &Hello {
            min_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
            max_minor: MAX_PROTOCOL_MINOR,
            broker_id: "00000000-0000-4000-8000-00000000000A".into(),
        },
    )
    .await
    .unwrap();
    assert!(
        tokio::time::timeout(
            Duration::from_secs(2),
            remote_exec_mux::read_welcome(&mut control)
        )
        .await
        .expect("noncanonical identity should be rejected promptly")
        .is_err()
    );
    tokio::time::timeout(Duration::from_secs(2), candidate.wait_closed())
        .await
        .unwrap();
    incumbent.assert_alive().await;
}

#[tokio::test]
async fn uncommitted_candidates_cannot_fence_the_incumbent_or_dispatch_business() {
    let fixture = support::spawn::spawn_daemon("candidate-host").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let mut candidate = fixture.connect_candidate_as("owner").await.unwrap();
    assert_eq!(
        candidate.welcome.metadata.daemon_id,
        candidate.welcome.daemon_id
    );
    let mut premature = candidate.write_raw(MessageKind::FileReadRequest, &[]).await;
    assert!(
        tokio::time::timeout(
            Duration::from_millis(100),
            read_reply::<remote_exec_proto::generated::messages::message::FileReadComplete>(
                &mut premature
            ),
        )
        .await
        .is_err(),
        "candidate dispatched a business request before Activate"
    );
    incumbent.assert_alive().await;
    remote_exec_mux::write_message::<remote_exec_proto::generated::messages::message::Activate>(
        &mut candidate.control,
        &Activate {
            connection_id: incumbent.welcome.connection_id.clone(),
        },
    )
    .await
    .unwrap();
    tokio::time::timeout(Duration::from_secs(2), candidate.client.wait_closed())
        .await
        .unwrap();
    incumbent.assert_alive().await;

    let cancelled = fixture.connect_candidate_as("owner").await.unwrap();
    cancelled.client.close();
    cancelled.client.wait_closed().await;
    incumbent.assert_alive().await;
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
    first.assert_alive().await;
    // A fresh candidate observes the new incumbent and can recover immediately.
    let replacement = fixture.connect_mux_as("owner").await.unwrap();
    replacement.assert_alive().await;
}

#[tokio::test]
async fn a_committed_candidate_does_not_revive_the_incumbent_if_its_ack_is_abandoned() {
    let fixture = support::spawn::spawn_daemon("candidate-host").await;
    let incumbent = fixture.connect_mux_as("owner").await.unwrap();
    let mut candidate = fixture.connect_candidate_as("owner").await.unwrap();
    remote_exec_mux::write_message::<remote_exec_proto::generated::messages::message::Activate>(
        &mut candidate.control,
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
    fresh.assert_alive().await;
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
    first.assert_alive().await;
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
    next.assert_alive().await;
}

#[cfg(feature = "tls")]
#[tokio::test]
async fn shutdown_joins_a_silent_tls_client_and_an_unactivated_candidate() {
    let mut fixture = support::spawn::spawn_daemon_over_tls("tls-shutdown").await;
    let _silent = tokio::net::TcpStream::connect(fixture.addr).await.unwrap();
    let candidate = fixture
        .connect_candidate_as(remote_exec_test_support::certs::TEST_BROKER_ID)
        .await
        .unwrap();
    tokio::time::timeout(Duration::from_secs(2), fixture.shutdown())
        .await
        .expect("daemon shutdown waited for the TLS or application handshake timeout");
    tokio::time::timeout(Duration::from_secs(2), candidate.client.wait_closed())
        .await
        .unwrap();
}
