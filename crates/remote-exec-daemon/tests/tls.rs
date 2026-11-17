#![cfg(feature = "tls")]

mod support;

#[tokio::test]
async fn welcome_metadata_is_available_over_mutual_tls() {
    let fixture = support::spawn::spawn_daemon_over_tls("builder-a").await;

    let info = fixture.metadata().await;

    assert_eq!(info.target, "builder-a");
}

#[tokio::test]
async fn welcome_metadata_is_available_with_matching_pinned_client_certificate() {
    let fixture = support::spawn::spawn_daemon_with_pinned_client_cert(
        "builder-a",
        support::spawn::PinnedClientCert::MatchingBrokerLeaf,
    )
    .await;

    let info = fixture.metadata().await;

    assert_eq!(info.target, "builder-a");
}

#[tokio::test]
async fn daemon_rejects_mismatched_pinned_client_certificate() {
    let fixture = support::spawn::spawn_daemon_with_pinned_client_cert(
        "builder-a",
        support::spawn::PinnedClientCert::MismatchedDaemonLeaf,
    )
    .await;

    let err = fixture
        .metadata_result()
        .await
        .expect_err("mismatched pinned client certificate should fail the TLS handshake");
    assert!(!err.to_string().is_empty());
}

#[tokio::test]
async fn tls_allowlist_binds_the_hello_broker_id_to_the_certificate_principal() {
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let fixture =
        support::spawn::spawn_daemon_with_principals("builder-a", broker_id, daemon_id).await;

    let info = fixture.metadata().await;
    assert_eq!(info.daemon_id, daemon_id);

    let error = match fixture
        .connect_mux_as("00000000-0000-4000-8000-0000000000c3")
        .await
    {
        Ok(_) => panic!("Hello broker id must match the certificate principal"),
        Err(error) => error,
    };
    assert!(!error.to_string().is_empty());
}
