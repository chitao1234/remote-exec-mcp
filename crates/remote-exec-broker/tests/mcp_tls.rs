#![cfg(feature = "broker-tls")]

#[path = "support/mod.rs"]
mod support;

#[cfg(all(feature = "broker-tls", not(windows)))]
use remote_exec_proto::public::ExecCommandInput;

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_reverse_mtls_uses_production_keys_names_and_optional_broker_identity() {
    for (server_name, require_broker_id) in [("localhost", true), ("127.0.0.1", false)] {
        let fixture =
            support::cpp_daemon::CppReverseBrokerFixture::spawn_tls(server_name, require_broker_id)
                .await;
        assert_reverse_mtls_command(&fixture).await;
        fixture.shutdown().await;
    }
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_reverse_rsa_mtls_verifies_names_and_optional_broker_identity() {
    for (server_name, require_broker_id) in [("localhost", true), ("127.0.0.1", false)] {
        let fixture = support::cpp_daemon::CppReverseBrokerFixture::spawn_rsa_tls(
            server_name,
            require_broker_id,
        )
        .await;
        assert_reverse_mtls_command(&fixture).await;
        fixture.shutdown().await;
    }
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_reverse_ca_identity_routes_independently_of_metadata_cn_and_endpoint_names() {
    let fixture = support::cpp_daemon::CppReverseBrokerFixture::spawn_tls_with_separate_route(
        "reported-cpp-daemon",
    )
    .await;
    assert_reverse_mtls_command(&fixture).await;
    fixture.shutdown().await;
}

#[cfg(not(windows))]
async fn assert_reverse_mtls_command(fixture: &support::cpp_daemon::CppReverseBrokerFixture) {
    use std::sync::atomic::Ordering;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": support::cpp_daemon::CPP_TARGET,
                "cmd": "echo reverse-mtls-ok",
                "login": false,
                "yield_time_ms": 1000,
            }),
        )
        .await
        .unwrap();
    assert!(!result.is_error, "{}", result.text_output());
    assert!(result.text_output().contains("reverse-mtls-ok"));
    assert!(
        fixture.rejecting_peer.attempts.load(Ordering::SeqCst) > 0,
        "TLS failure on the first address must recover on the next candidate"
    );
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_rsa_mtls_accepts_a_certificate_bound_broker_principal() {
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let fixture = support::cpp_daemon::CppDaemonBrokerFixture::spawn_rsa_tls_with_principals(
        broker_id, broker_id, daemon_id, broker_id,
    )
    .await;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": support::cpp_daemon::CPP_TARGET,
                "cmd": "echo rsa-principal-ok",
                "login": false,
                "yield_time_ms": 1000,
            }),
        )
        .await
        .unwrap();
    assert!(!result.is_error, "{}", result.text_output());
    assert!(result.text_output().contains("rsa-principal-ok"));
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_rsa_mtls_rejects_a_hello_with_a_different_broker_principal() {
    let certificate_broker = "00000000-0000-4000-8000-0000000000a1";
    let claimed_broker = "00000000-0000-4000-8000-0000000000c3";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let allowlist = format!("{certificate_broker};{claimed_broker}");
    let fixture = support::cpp_daemon::CppDaemonBrokerFixture::spawn_rsa_tls_with_principals(
        certificate_broker,
        certificate_broker,
        daemon_id,
        &allowlist,
    )
    .await;
    assert_rejected_raw_broker(&fixture, claimed_broker, None).await;
    fixture.shutdown().await;
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn rustls_broker_executes_command_through_cpp_openssl_tls_daemon() {
    let fixture = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls().await;

    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: support::cpp_daemon::CPP_TARGET.to_string(),
                cmd: "echo openssl-rustls".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(5_000),
                max_output_tokens: None,
                login: None,
            },
        )
        .await
        .unwrap();

    assert!(
        result.text_output().contains("openssl-rustls"),
        "unexpected response: {}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_accepts_a_certificate_bound_broker_principal() {
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let fixture = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_principals(
        broker_id, daemon_id,
    )
    .await;

    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: support::cpp_daemon::CPP_TARGET.to_string(),
                cmd: "echo principal-ok".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                yield_time_ms: Some(5_000),
                max_output_tokens: None,
                login: None,
            },
        )
        .await
        .unwrap();
    assert!(
        result.text_output().contains("principal-ok"),
        "unexpected response: {}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_rejects_an_allowlisted_hello_that_differs_from_the_certificate() {
    let certificate_broker = "00000000-0000-4000-8000-0000000000a1";
    let claimed_broker = "00000000-0000-4000-8000-0000000000c3";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let allowlist = format!("{certificate_broker};{claimed_broker}");
    let fixture =
        support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_principals_and_allowlist(
            certificate_broker,
            certificate_broker,
            daemon_id,
            &allowlist,
        )
        .await;

    assert_rejected_raw_broker(&fixture, claimed_broker, None).await;
    fixture.shutdown().await;
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_without_allowlist_rejects_missing_duplicate_mixed_and_wrong_role_principals() {
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let fixture =
        support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_principals_and_allowlist(
            broker_id,
            broker_id,
            "00000000-0000-4000-8000-0000000000b2",
            "",
        )
        .await;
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
        assert_rejected_raw_broker(&fixture, broker_id, Some(&uris)).await;
    }
    assert_rejected_raw_broker(&fixture, "00000000-0000-4000-8000-0000000000c3", None).await;
    fixture.shutdown().await;
}

#[cfg(not(windows))]
async fn assert_rejected_raw_broker(
    fixture: &support::cpp_daemon::CppDaemonBrokerFixture,
    claimed_broker: &str,
    uris: Option<&[&str]>,
) {
    // Keep a production broker connected with matching credentials; the raw
    // client bypasses local credential validation to exercise daemon admission.
    let assert_healthy = || async {
        let result = fixture
            .client
            .call_tool(
                "exec_command",
                &serde_json::json!({
                    "target": support::cpp_daemon::CPP_TARGET,
                    "cmd": "echo authenticated-incumbent",
                    "login": false,
                    "yield_time_ms": 1000,
                }),
            )
            .await
            .unwrap();
        assert!(!result.is_error, "{}", result.text_output());
        assert!(result.text_output().contains("authenticated-incumbent"));
    };
    assert_healthy().await;
    tokio::time::timeout(std::time::Duration::from_secs(5), async {
        let Ok(stream) = fixture.connect_raw_tls(uris).await else {
            return;
        };
        let (mux, _inbound, _) =
            remote_exec_mux::start_client(Box::new(stream), yamux::Config::default());
        let Ok(mut control) = mux.open_stream().await else {
            return;
        };
        if remote_exec_mux::write_hello(
            &mut control,
            &remote_exec_proto::wire_contract::Hello {
                min_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
                max_minor: remote_exec_proto::generated::contract::MAX_PROTOCOL_MINOR,
                broker_id: claimed_broker.into(),
            },
        )
        .await
        .is_err()
        {
            return;
        }
        assert!(
            remote_exec_mux::read_welcome(&mut control).await.is_err(),
            "daemon accepted a certificate/Hello identity violation"
        );
    })
    .await
    .expect("daemon did not reject the invalid TLS peer");
    assert_healthy().await;
}
