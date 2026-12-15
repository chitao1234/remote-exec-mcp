#![cfg(feature = "tls")]

use std::{future::pending, path::Path, time::Duration};

use remote_exec_daemon::config::{
    DaemonConfig, DaemonTransport, ProcessEnvironment, PtyMode, TlsConfig,
};
use remote_exec_test_support::certs::{TestCerts, write_test_certs};
use tokio::io::AsyncReadExt;

mod support;

fn config_for_listener(
    listener: &tokio::net::TcpListener,
    workdir: &Path,
    certs: &TestCerts,
) -> DaemonConfig {
    let mut config = support::spawn::base_daemon_config(
        "builder-a",
        listener.local_addr().unwrap(),
        workdir,
        PtyMode::None,
        ProcessEnvironment::capture_current(),
    );
    config.daemon_id = Some("00000000-0000-4000-8000-0000000000b1".into());
    config.transport = DaemonTransport::Tls;
    config.tls = Some(TlsConfig {
        cert_pem: certs.daemon_cert.clone(),
        key_pem: certs.daemon_key.clone(),
        ca_pem: certs.ca_cert.clone(),
        pinned_client_cert_pem: None,
    });
    config
}

#[tokio::test]
async fn listener_reports_missing_malformed_and_mismatched_tls_credentials() {
    let temp = tempfile::tempdir().unwrap();
    let workdir = temp.path().join("workdir");
    std::fs::create_dir(&workdir).unwrap();
    let certs = write_test_certs(temp.path());
    let bad_cert = temp.path().join("bad-cert.pem");
    std::fs::write(
        &bad_cert,
        b"-----BEGIN CERTIFICATE-----\n!\n-----END CERTIFICATE-----\n",
    )
    .unwrap();
    let missing_key = temp.path().join("missing-key.pem");
    for (cert, key) in [
        (&certs.daemon_cert, &missing_key),
        (&bad_cert, &certs.daemon_key),
        (&certs.daemon_cert, &certs.daemon_cert),
        (&certs.daemon_cert, &certs.client_key),
    ] {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let mut config = config_for_listener(&listener, &workdir, &certs);
        let tls = config.tls.as_mut().unwrap();
        tls.cert_pem = cert.clone();
        tls.key_pem = key.clone();
        let error = tokio::time::timeout(
            Duration::from_secs(3),
            remote_exec_daemon::run_until_on_listener(
                config.into_validated().unwrap(),
                listener,
                pending(),
            ),
        )
        .await
        .expect("invalid TLS credentials must fail daemon startup")
        .unwrap_err();
        if key == &missing_key {
            assert_eq!(
                error.downcast_ref::<std::io::Error>().unwrap().kind(),
                std::io::ErrorKind::NotFound
            );
        } else if cert == &bad_cert {
            assert_eq!(
                error.downcast_ref::<std::io::Error>().unwrap().kind(),
                std::io::ErrorKind::InvalidData
            );
        } else if key == cert {
            assert!(
                format!("{error:#}").contains("missing private key"),
                "{error:#}"
            );
        } else {
            assert!(
                matches!(
                    error.downcast_ref::<rustls::Error>(),
                    Some(rustls::Error::InconsistentKeys(
                        rustls::InconsistentKeys::KeyMismatch
                    ))
                ),
                "{error:#}"
            );
        }
    }
}

#[tokio::test]
async fn listener_rejects_an_empty_client_certificate_pin() {
    let temp = tempfile::tempdir().unwrap();
    let workdir = temp.path().join("workdir");
    std::fs::create_dir(&workdir).unwrap();
    let certs = write_test_certs(temp.path());
    let empty_pin = temp.path().join("empty.pem");
    std::fs::write(&empty_pin, []).unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let mut config = config_for_listener(&listener, &workdir, &certs);
    config.tls.as_mut().unwrap().pinned_client_cert_pem = Some(empty_pin);
    let error = tokio::time::timeout(
        Duration::from_secs(3),
        remote_exec_daemon::run_until_on_listener(
            config.into_validated().unwrap(),
            listener,
            pending(),
        ),
    )
    .await
    .unwrap()
    .unwrap_err();
    assert!(
        error
            .to_string()
            .contains("pinned_client_cert_pem must contain at least one certificate")
    );
}

#[tokio::test]
async fn silent_tls_peer_releases_its_connection_slot_after_handshake_timeout() {
    let temp = tempfile::tempdir().unwrap();
    let workdir = temp.path().join("workdir");
    std::fs::create_dir(&workdir).unwrap();
    let certs = write_test_certs(temp.path());
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let mut config = config_for_listener(&listener, &workdir, &certs);
    config.max_connections = 1;
    remote_exec_daemon::install_crypto_provider().unwrap();
    let client_tls = support::fixture::TlsClientConfig::from_certs(&certs, "localhost");
    let (shutdown, stop) = tokio::sync::oneshot::channel();
    let server = remote_exec_daemon::run_until_on_listener(
        config.into_validated().unwrap(),
        listener,
        async {
            let _ = stop.await;
        },
    );
    let client = async {
        let mut silent = tokio::net::TcpStream::connect(addr).await.unwrap();
        let rejected = tokio::time::timeout(
            Duration::from_secs(3),
            support::fixture::connect_io(addr, Some(&client_tls)),
        )
        .await
        .expect("a full listener should reject the new transport promptly");
        assert!(rejected.is_err(), "silent peer should occupy the only slot");
        let bytes_read = tokio::time::timeout(Duration::from_secs(15), silent.read(&mut [0u8]))
            .await
            .expect("silent TLS peer retained its slot past the handshake deadline")
            .unwrap();
        assert_eq!(bytes_read, 0);

        let mux = tokio::time::timeout(Duration::from_secs(3), async {
            let io = support::fixture::connect_io(addr, Some(&client_tls))
                .await
                .unwrap();
            support::mux_client::connect_io(io, remote_exec_test_support::certs::TEST_BROKER_ID)
                .await
        })
        .await
        .expect("a valid TLS client should acquire the released slot");
        mux.assert_alive().await;
        shutdown.send(()).unwrap();
    };
    let (result, ()) = tokio::join!(server, client);
    result.unwrap();
}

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

#[tokio::test]
async fn tls_without_an_allowlist_still_binds_hello_to_the_certificate() {
    let fixture = support::spawn::spawn_daemon_over_tls("builder-a").await;
    fixture.metadata().await;
    assert!(
        fixture
            .connect_mux_as("00000000-0000-4000-8000-0000000000ff")
            .await
            .is_err()
    );
}

#[tokio::test]
async fn listener_rejects_a_certificate_for_a_different_local_daemon() {
    let temp = tempfile::tempdir().unwrap();
    let certs = write_test_certs(temp.path());
    let workdir = temp.path().join("workdir");
    std::fs::create_dir(&workdir).unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let mut config = config_for_listener(&listener, &workdir, &certs);
    config.daemon_id = Some("00000000-0000-4000-8000-0000000000ff".into());
    let config = config.into_validated().unwrap();
    assert_eq!(
        config.daemon_id.as_deref(),
        Some("00000000-0000-4000-8000-0000000000ff")
    );
    let error = remote_exec_daemon::run_until_on_listener(config, listener, pending())
        .await
        .unwrap_err();
    assert!(
        error
            .to_string()
            .contains("does not match configured daemon_id"),
        "{error:#}"
    );
}

#[tokio::test]
async fn tls_without_an_allowlist_rejects_missing_wrong_role_and_ambiguous_principals() {
    let broker_uri =
        "remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a1";
    let daemon_uri =
        "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-0000000000b1";
    for uris in [
        vec![],
        vec![daemon_uri],
        vec![broker_uri, broker_uri],
        vec![broker_uri, daemon_uri],
    ] {
        let temp = tempfile::tempdir().unwrap();
        let certs = write_test_certs(temp.path());
        let workdir = temp.path().join("workdir");
        std::fs::create_dir(&workdir).unwrap();
        remote_exec_test_support::certs::replace_broker_uri_sans(&certs, &uris);
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let config = config_for_listener(&listener, &workdir, &certs)
            .into_validated()
            .unwrap();
        let tls = support::fixture::TlsClientConfig::from_certs(&certs, "localhost");
        let (shutdown, stopped) = tokio::sync::oneshot::channel();
        let server = remote_exec_daemon::run_until_on_listener(config, listener, async {
            let _ = stopped.await;
        });
        let client = async {
            let result = async {
                let io = support::fixture::connect_io(addr, Some(&tls)).await?;
                support::mux_client::try_connect_io(
                    io,
                    remote_exec_test_support::certs::TEST_BROKER_ID,
                )
                .await?;
                anyhow::Ok(())
            }
            .await;
            assert!(
                result.is_err(),
                "accepted invalid broker principal {uris:?}"
            );
            let _ = shutdown.send(());
        };
        let (server, ()) = tokio::time::timeout(Duration::from_secs(5), async {
            tokio::join!(server, client)
        })
        .await
        .unwrap();
        server.unwrap();
    }
}

#[tokio::test]
async fn expected_broker_id_filters_direct_plaintext_and_tls_connections() {
    remote_exec_daemon::install_crypto_provider().unwrap();
    for transport in [DaemonTransport::Http, DaemonTransport::Tls] {
        for matches in [false, true] {
            let temp = tempfile::tempdir().unwrap();
            let workdir = temp.path().join("workdir");
            std::fs::create_dir(&workdir).unwrap();
            let certs = write_test_certs(temp.path());
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            let mut config = config_for_listener(&listener, &workdir, &certs);
            config.transport = transport;
            config.expected_broker_id = Some(if matches {
                remote_exec_test_support::certs::TEST_BROKER_ID.into()
            } else {
                "00000000-0000-4000-8000-0000000000ff".into()
            });
            let tls = (transport == DaemonTransport::Tls)
                .then(|| support::fixture::TlsClientConfig::from_certs(&certs, "localhost"));
            if tls.is_none() {
                config.tls = None;
            }
            let config = config.into_validated().unwrap();
            let (shutdown, stopped) = tokio::sync::oneshot::channel();
            let server = remote_exec_daemon::run_until_on_listener(config, listener, async {
                let _ = stopped.await;
            });
            let client = async {
                let result = async {
                    let io = support::fixture::connect_io(addr, tls.as_ref()).await?;
                    let mux = support::mux_client::try_connect_io(
                        io,
                        remote_exec_test_support::certs::TEST_BROKER_ID,
                    )
                    .await?;
                    drop(mux);
                    anyhow::Ok(())
                }
                .await;
                assert_eq!(result.is_ok(), matches, "{transport:?}: {result:?}");
                let _ = shutdown.send(());
            };
            let (server, ()) = tokio::time::timeout(Duration::from_secs(5), async {
                tokio::join!(server, client)
            })
            .await
            .unwrap();
            server.unwrap();
        }
    }
}
