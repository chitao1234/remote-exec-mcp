#![cfg(feature = "broker-tls")]

#[path = "support/mod.rs"]
mod support;

use std::time::Duration;

use remote_exec_test_support::certs::{TestCerts, write_test_certs_for_spec};
use support::reverse_rust::{
    BROKER_ID, DAEMON_ID, InvalidTlsBroker, RustReverseBroker, RustReverseDaemon,
};
use support::test_helpers::DEFAULT_TEST_TARGET;
use support::tunnel_drop_proxy::{TunnelDropProxy, TunnelDropProxyOptions};

fn certificates(root: &std::path::Path, broker_id: Option<&str>) -> TestCerts {
    write_test_certs_for_spec(
        root,
        &remote_exec_pki::DevInitSpec {
            broker_id: broker_id.map(str::to_string),
            ca_common_name: "rust-reverse-ca".into(),
            broker_common_name: "localhost".into(),
            daemon_specs: vec![remote_exec_pki::DaemonCertSpec::localhost(
                DEFAULT_TEST_TARGET,
                DAEMON_ID,
            )],
        },
    )
}

#[cfg(unix)]
#[tokio::test]
async fn saved_dynamic_tls_session_waits_for_its_authenticated_daemon_after_broker_restart() {
    use serde_json::json;

    let root = tempfile::tempdir().unwrap();
    let broker_root = root.path().join("broker");
    let certs = certificates(root.path(), Some(BROKER_ID));
    let plain_listener = r#"
[reverse_listeners.plain]
listen = "127.0.0.1:0"
transport = "http"
allow_insecure_http = true
dynamic_registration = true
"#;
    let mut broker =
        RustReverseBroker::spawn_dynamic(&broker_root, Some(&certs), plain_listener).await;
    let mut proxy = TunnelDropProxy::spawn(
        broker.addr,
        TunnelDropProxyOptions {
            panic_context: "dynamic reverse reconnect",
        },
    )
    .await;
    let route = "tls-route";
    let mut tls_daemon = RustReverseDaemon::spawn_for_route(
        &root.path().join("tls-daemon"),
        ("daemon-label", DAEMON_ID, route),
        proxy.listen_addr,
        &[],
        None,
        Some(&certs),
        5000,
    );
    broker.assert_exec_on(route, "dynamic-tls-ok").await;
    let started = broker
        .call_tool(
            "exec_command",
            json!({
                "target": route,
                "cmd": "while [ ! -f resume ]; do sleep 0.05; done; echo resumed-after-restart",
                "shell": "/bin/sh",
                "login": false,
                "tty": false,
                "yield_time_ms": 250,
            }),
        )
        .await;
    let id = started.structured_content["session_id"]
        .as_str()
        .unwrap_or_else(|| panic!("{}", started.text_output()));
    broker.shutdown().await;
    proxy.drop_connections().await;
    let mut broker =
        RustReverseBroker::spawn_dynamic(&broker_root, Some(&certs), plain_listener).await;
    let mut plain_daemon = RustReverseDaemon::spawn_for_route(
        &root.path().join("plain-daemon"),
        ("plain-daemon", DAEMON_ID, "plain-route"),
        broker.listener_addr("plain"),
        &[],
        None,
        None,
        5000,
    );
    broker
        .assert_exec_on("plain-route", "dynamic-plain-ok")
        .await;
    let pending = broker
        .call_tool(
            "write_stdin",
            json!({
                "target": route, "session_id": id, "yield_time_ms": 250,
            }),
        )
        .await;
    assert_eq!(
        pending.structured_content["error"]["code"],
        "unavailable",
        "{}",
        pending.text_output()
    );

    plain_daemon.shutdown().await;
    broker.shutdown().await;
    let mut broker =
        RustReverseBroker::spawn_dynamic(&broker_root, Some(&certs), plain_listener).await;
    proxy.set_daemon_addr(broker.addr).await;
    broker
        .assert_exec_on(route, "dynamic-tls-reconnected")
        .await;
    std::fs::write(root.path().join("tls-daemon/resume"), b"").unwrap();
    let resumed = broker
        .call_tool(
            "write_stdin",
            json!({
                "target": route, "session_id": id, "yield_time_ms": 5000,
            }),
        )
        .await;
    assert_eq!(
        resumed.structured_content["exit_code"],
        0,
        "{}",
        resumed.text_output()
    );
    assert!(
        resumed.text_output().contains("resumed-after-restart"),
        "{}",
        resumed.text_output()
    );
    tls_daemon.shutdown().await;
    broker.shutdown().await;
    proxy.assert_no_task_panics().await;
    proxy.stop();
}

#[tokio::test]
async fn broker_routes_tls_and_plain_reverse_targets_and_rejects_wrong_listener_before_ack() {
    use remote_exec_proto::handshake::protocol_preface;
    use remote_exec_proto::id_tlv::value;
    use remote_exec_proto::reverse::ReverseRegistration;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let root = tempfile::tempdir().unwrap();
    let certs = certificates(root.path(), Some(BROKER_ID));
    let mut broker = RustReverseBroker::spawn_with_extra_config(
        &root.path().join("broker"),
        BROKER_ID,
        Some(DAEMON_ID),
        Some(&certs),
        r#"
[reverse_listeners.legacy]
listen = "127.0.0.1:0"
transport = "http"
allow_insecure_http = true
max_connections = 2

[targets.legacy]
base_url = "reverse://"
allow_insecure_http = true
"#,
    )
    .await;
    let plain_addr = broker.listener_addr("legacy");
    assert_ne!(broker.addr, plain_addr);
    let mut tls_daemon = RustReverseDaemon::spawn(
        &root.path().join("tls-daemon"),
        broker.addr,
        &[],
        Some(BROKER_ID),
        Some(&certs),
        5000,
    );
    let mut plain_daemon = RustReverseDaemon::spawn_for_target(
        &root.path().join("plain-daemon"),
        ("legacy", "00000000-0000-4000-8000-0000000000b3"),
        plain_addr,
        &[],
        None,
        None,
        5000,
    );
    broker.assert_exec("reverse-tls").await;
    broker.assert_exec_on("legacy", "reverse-plain").await;

    let mut peer = tokio::net::TcpStream::connect(plain_addr).await.unwrap();
    let registration =
        ReverseRegistration::new(DEFAULT_TEST_TARGET.into(), "other-instance".into());
    let payload = value::encode(&registration, 0).unwrap();
    let mut wire = protocol_preface().to_vec();
    wire.extend_from_slice(&(payload.len() as u32).to_be_bytes());
    wire.extend_from_slice(&payload);
    peer.write_all(&wire).await.unwrap();
    let mut byte = [0; 1];
    support::assert_stream_closed(
        tokio::time::timeout(Duration::from_secs(5), peer.read(&mut byte))
            .await
            .unwrap(),
        "plain reverse registration on behalf of a TLS target",
    );
    broker.assert_exec("reverse-tls-after-rejection").await;
    broker
        .assert_exec_on("legacy", "reverse-plain-after-rejection")
        .await;

    broker.shutdown().await;
    tls_daemon.shutdown().await;
    plain_daemon.shutdown().await;
}

#[tokio::test]
async fn rust_reverse_mtls_executes_and_reconnects_with_optional_identity_pins() {
    for pin_identity in [false, true] {
        let root = tempfile::tempdir().unwrap();
        // The optional UUID restriction is independent of mandatory certificate
        // identity binding, and endpoint names need not be configured.
        let certs = certificates(root.path(), Some(BROKER_ID));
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
    assert_rejected_broker_principals_fall_back(
        &["remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000c3"],
        Some(BROKER_ID),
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
async fn rust_reverse_mtls_rejects_invalid_broker_uris_and_tries_the_next_address() {
    for uri in [
        "urn:remote-exec:broker:00000000-0000-4000-8000-0000000000a1",
        "remote-exec://other.invalid/broker/00000000-0000-4000-8000-0000000000a1",
        "remote-exec://remote-exec.invalid/broker/broker-a",
        "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000A1",
        "remote-exec://remote-exec.invalid/broker/urn:uuid:00000000-0000-4000-8000-0000000000a1",
    ] {
        assert_rejected_broker_principals_fall_back(&[uri], None).await;
    }
}

#[tokio::test]
async fn rust_reverse_mtls_rejects_missing_duplicate_and_mixed_role_principals_without_a_pin() {
    let broker_uri =
        "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a1";
    let daemon_uri =
        "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-0000000000b2";
    for uris in [
        vec![],
        vec![broker_uri, broker_uri],
        vec![broker_uri, daemon_uri],
        vec![daemon_uri],
    ] {
        assert_rejected_broker_principals_fall_back(&uris, None).await;
    }
}

#[tokio::test]
async fn reverse_route_is_independent_of_metadata_cn_and_endpoint_names() {
    for tls in [false, true] {
        let root = tempfile::tempdir().unwrap();
        let certs = write_test_certs_for_spec(
            root.path(),
            &remote_exec_pki::DevInitSpec {
                broker_id: Some(BROKER_ID.into()),
                ca_common_name: "identity-ca".into(),
                broker_common_name: "broker-certificate-label".into(),
                daemon_specs: vec![remote_exec_pki::DaemonCertSpec {
                    target: "daemon-certificate-label".into(),
                    daemon_id: DAEMON_ID.into(),
                    sans: Vec::new(),
                }],
            },
        );
        let credentials = tls.then_some(&certs);
        let mut broker =
            RustReverseBroker::spawn(&root.path().join("broker"), BROKER_ID, None, credentials)
                .await;
        let mut daemon = RustReverseDaemon::spawn_for_route(
            &root.path().join("daemon"),
            ("daemon-metadata-name", DAEMON_ID, DEFAULT_TEST_TARGET),
            broker.addr,
            &[],
            None,
            credentials,
            5000,
        );
        broker.assert_exec("separate-route-and-identity").await;
        daemon.shutdown().await;
        broker.shutdown().await;
    }
}

#[tokio::test]
async fn reverse_without_uuid_pin_rejects_welcome_that_differs_from_certificate() {
    use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
    use remote_exec_proto::id_tlv::value;
    use remote_exec_proto::reverse::{ReverseRegistration, ReverseRegistrationAck};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let root = tempfile::tempdir().unwrap();
    let certs = certificates(root.path(), Some(BROKER_ID));
    let mut broker =
        RustReverseBroker::spawn(&root.path().join("broker"), BROKER_ID, None, Some(&certs)).await;
    let mut roots = rustls::RootCertStore::empty();
    for certificate in rustls_pemfile::certs(&mut std::fs::read(&certs.ca_cert).unwrap().as_slice())
    {
        roots.add(certificate.unwrap()).unwrap();
    }
    let chain = rustls_pemfile::certs(&mut std::fs::read(&certs.daemon_cert).unwrap().as_slice())
        .collect::<Result<Vec<_>, _>>()
        .unwrap();
    let key =
        rustls_pemfile::private_key(&mut std::fs::read(&certs.daemon_key).unwrap().as_slice())
            .unwrap()
            .unwrap();
    let config = rustls::ClientConfig::builder()
        .with_root_certificates(roots)
        .with_client_auth_cert(chain, key)
        .unwrap();
    let connector = tokio_rustls::TlsConnector::from(std::sync::Arc::new(config));
    let stream = tokio::net::TcpStream::connect(broker.addr).await.unwrap();
    let mut tls = connector
        .connect(
            rustls::pki_types::ServerName::try_from("localhost").unwrap(),
            stream,
        )
        .await
        .unwrap();
    let payload = value::encode(
        &ReverseRegistration::new(DEFAULT_TEST_TARGET.into(), "test-registration".into()),
        0,
    )
    .unwrap();
    tls.write_all(&protocol_preface()).await.unwrap();
    tls.write_u32(payload.len() as u32).await.unwrap();
    tls.write_all(&payload).await.unwrap();
    tls.flush().await.unwrap();
    let mut preface = [0; PREFACE_LEN];
    tls.read_exact(&mut preface).await.unwrap();
    prefaced_body(&preface).unwrap();
    let length = tls.read_u32().await.unwrap() as usize;
    let mut ack = vec![0; length];
    tls.read_exact(&mut ack).await.unwrap();
    assert!(
        value::decode::<ReverseRegistrationAck>(&ack, 0)
            .unwrap()
            .accepted
    );

    // Reuse the normal mux stub behind this authenticated transport. Its valid,
    // internally consistent UUID is different from the certificate's UUID.
    let (address, stub) = support::stub_daemon::spawn_plain_mux_stub_daemon().await;
    assert_ne!(
        support::stub_daemon::stub_daemon_id(DEFAULT_TEST_TARGET),
        DAEMON_ID
    );
    let mut backend = tokio::net::TcpStream::connect(address).await.unwrap();
    let _ = tokio::time::timeout(
        Duration::from_secs(5),
        tokio::io::copy_bidirectional(&mut tls, &mut backend),
    )
    .await
    .expect("broker accepted a Welcome UUID different from the certificate");
    assert_eq!(stub.metadata_calls().await, 1);
    assert!(!broker.target_healthy().await);
    broker.shutdown().await;
}

async fn assert_rejected_broker_principals_fall_back(
    uris: &[&str],
    expected_broker_id: Option<&str>,
) {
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
        .issue_broker_cert_with_principal("localhost", Some(BROKER_ID))
        .unwrap();
    let paths =
        remote_exec_pki::write_broker_pair(&pair, &root.path().join("wrong-cert"), false).unwrap();
    let wrong_certs = TestCerts {
        client_cert: paths.cert_pem,
        client_key: paths.key_pem,
        ..certs.clone()
    };
    remote_exec_test_support::certs::replace_broker_uri_sans(&wrong_certs, uris);
    let wrong = InvalidTlsBroker::spawn(&wrong_certs).await;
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
        expected_broker_id,
        Some(&certs),
        5000,
    );
    correct.assert_exec("reverse-mtls-fallback").await;
    assert!(
        !wrong_proxy.active_connections.lock().await.is_empty(),
        "first candidate must be attempted"
    );
    assert!(
        wrong
            .registrations
            .load(std::sync::atomic::Ordering::SeqCst)
            == 0,
        "invalid TLS principal must be rejected before reverse registration"
    );
    assert!(correct.target_healthy().await);
    daemon.shutdown().await;
    correct.shutdown().await;
    wrong_proxy.assert_no_task_panics().await;
    wrong_proxy.stop();
}
