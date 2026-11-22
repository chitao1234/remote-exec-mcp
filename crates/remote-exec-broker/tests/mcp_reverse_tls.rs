#![cfg(feature = "broker-tls")]

#[path = "support/mod.rs"]
mod support;

use std::time::Duration;

use remote_exec_test_support::certs::{TestCerts, write_test_certs_for_spec};
use support::reverse_rust::{BROKER_ID, DAEMON_ID, RustReverseBroker, RustReverseDaemon};
use support::test_helpers::DEFAULT_TEST_TARGET;
use support::tunnel_drop_proxy::{TunnelDropProxy, TunnelDropProxyOptions};

fn certificates(root: &std::path::Path, broker_id: Option<&str>) -> TestCerts {
    write_test_certs_for_spec(
        root,
        &remote_exec_pki::DevInitSpec {
            broker_id: broker_id.map(str::to_string),
            ca_common_name: "rust-reverse-ca".into(),
            broker_common_name: "localhost".into(),
            daemon_specs: vec![remote_exec_pki::DaemonCertSpec {
                daemon_id: Some(DAEMON_ID.into()),
                ..remote_exec_pki::DaemonCertSpec::localhost(DEFAULT_TEST_TARGET)
            }],
        },
    )
}

#[tokio::test]
async fn rust_reverse_mtls_executes_and_reconnects_with_optional_identity_pins() {
    for pin_identity in [false, true] {
        let root = tempfile::tempdir().unwrap();
        // Without the optional pin, the broker certificate has no principal:
        // ordinary CA/name verification must still permit the reverse lane.
        let certs = certificates(root.path(), pin_identity.then_some(BROKER_ID));
        let mut broker = RustReverseBroker::spawn(
            &root.path().join("broker"),
            BROKER_ID,
            pin_identity.then_some(DAEMON_ID),
            Some(&certs),
        )
        .await;
        let mut proxy = TunnelDropProxy::spawn(
            broker.addr,
            TunnelDropProxyOptions {
                panic_context: "rust reverse mTLS proxy",
            },
        )
        .await;
        let mut daemon = RustReverseDaemon::spawn(
            &root.path().join("daemon"),
            proxy.listen_addr,
            &[],
            pin_identity.then_some(BROKER_ID),
            Some(&certs),
            5000,
        );
        broker.assert_exec("reverse-mtls-initial").await;
        let connections = proxy.active_connections.lock().await.len();
        assert!(connections > 0);
        proxy.drop_connections().await;
        tokio::time::timeout(Duration::from_secs(15), async {
            while proxy.active_connections.lock().await.is_empty() {
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
        })
        .await
        .expect("daemon must reconnect through the same endpoint");
        broker.assert_exec("reverse-mtls-restored").await;
        assert!(broker.target_healthy().await);
        daemon.shutdown().await;
        broker.shutdown().await;
        proxy.assert_no_task_panics().await;
        proxy.stop();
    }
}

#[tokio::test]
async fn rust_reverse_mtls_rejects_wrong_broker_principal_and_tries_the_next_address() {
    assert_rejected_broker_principal_falls_back(
        "00000000-0000-4000-8000-0000000000c3",
        "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000c3",
    )
    .await;
}

#[tokio::test]
async fn rust_reverse_mtls_tries_the_next_address_after_a_silent_peer_times_out() {
    let root = tempfile::tempdir().unwrap();
    let certs = certificates(root.path(), Some(BROKER_ID));
    let silent = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let mut broker = RustReverseBroker::spawn(
        &root.path().join("broker"),
        BROKER_ID,
        Some(DAEMON_ID),
        Some(&certs),
    )
    .await;
    let mut daemon = RustReverseDaemon::spawn(
        &root.path().join("daemon"),
        silent.local_addr().unwrap(),
        &[broker.addr],
        Some(BROKER_ID),
        Some(&certs),
        5000,
    );
    let (mut first, _) = tokio::time::timeout(Duration::from_secs(5), silent.accept())
        .await
        .expect("the daemon must attempt the primary address")
        .unwrap();
    let received = tokio::time::timeout(Duration::from_secs(5), async {
        use tokio::io::AsyncReadExt;
        let mut hello = Vec::new();
        first.read_to_end(&mut hello).await.unwrap();
        hello
    })
    .await
    .expect("the daemon must close the first connection without a TLS reply");
    assert!(!received.is_empty(), "the daemon initiated TLS");
    broker.assert_exec("reverse-mtls-timeout-fallback").await;
    assert!(broker.target_healthy().await);
    daemon.shutdown().await;
    broker.shutdown().await;
}

#[tokio::test]
async fn rust_reverse_mtls_rejects_legacy_and_foreign_broker_uris_and_tries_the_next_address() {
    for uri in [
        "urn:remote-exec:broker:00000000-0000-4000-8000-0000000000a1",
        "remote-exec://other.invalid/broker/00000000-0000-4000-8000-0000000000a1",
    ] {
        assert_rejected_broker_principal_falls_back(BROKER_ID, uri).await;
    }
}

async fn assert_rejected_broker_principal_falls_back(wrong_broker_id: &str, uri: &str) {
    let root = tempfile::tempdir().unwrap();
    let certs = certificates(root.path(), Some(BROKER_ID));
    let ca = remote_exec_pki::load_ca_from_pem(
        &std::fs::read_to_string(&certs.ca_cert).unwrap(),
        &std::fs::read_to_string(
            certs
                .ca_cert
                .with_file_name(remote_exec_pki::CA_KEY_FILENAME),
        )
        .unwrap(),
    )
    .unwrap();
    // Same trusted CA and correct DNS name: only the broker principal is invalid.
    let pair = ca
        .issue_broker_cert_with_principal("localhost", Some(wrong_broker_id))
        .unwrap();
    let paths =
        remote_exec_pki::write_broker_pair(&pair, &root.path().join("wrong-cert"), false).unwrap();
    let wrong_certs = TestCerts {
        client_cert: paths.cert_pem,
        client_key: paths.key_pem,
        ..certs.clone()
    };
    remote_exec_test_support::certs::replace_broker_uri_sans(&wrong_certs, &[uri]);
    let mut wrong = RustReverseBroker::spawn(
        &root.path().join("wrong-broker"),
        wrong_broker_id,
        Some(DAEMON_ID),
        Some(&wrong_certs),
    )
    .await;
    let mut wrong_proxy = TunnelDropProxy::spawn(
        wrong.addr,
        TunnelDropProxyOptions {
            panic_context: "wrong reverse mTLS broker proxy",
        },
    )
    .await;
    let mut correct = RustReverseBroker::spawn(
        &root.path().join("correct-broker"),
        BROKER_ID,
        Some(DAEMON_ID),
        Some(&certs),
    )
    .await;
    let mut daemon = RustReverseDaemon::spawn(
        &root.path().join("daemon"),
        wrong_proxy.listen_addr,
        &[correct.addr],
        Some(BROKER_ID),
        Some(&certs),
        5000,
    );
    correct.assert_exec("reverse-mtls-fallback").await;
    assert!(
        !wrong_proxy.active_connections.lock().await.is_empty(),
        "first candidate must be attempted"
    );
    assert!(
        !wrong.target_healthy().await,
        "wrong TLS principal must not register the daemon"
    );
    assert!(correct.target_healthy().await);
    daemon.shutdown().await;
    correct.shutdown().await;
    wrong.shutdown().await;
    wrong_proxy.assert_no_task_panics().await;
    wrong_proxy.stop();
}
