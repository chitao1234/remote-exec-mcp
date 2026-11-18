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
        claimed_broker,
        certificate_broker,
        daemon_id,
        &allowlist,
    )
    .await;
    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": support::cpp_daemon::CPP_TARGET,
                "cmd": "echo must-not-run",
                "login": false,
                "yield_time_ms": 1000,
            }),
        )
        .await
        .unwrap();
    assert!(result.is_error, "{}", result.text_output());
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
            claimed_broker,
            certificate_broker,
            daemon_id,
            &allowlist,
        )
        .await;

    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: support::cpp_daemon::CPP_TARGET.to_string(),
                cmd: "echo must-not-run".to_string(),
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
        result.is_error,
        "Hello broker id must match the certificate principal: {:?}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_daemon_rejects_a_client_certificate_without_a_broker_principal() {
    let fixture = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_daemon_config(
        "allowed_brokers = 00000000-0000-4000-8000-0000000000a1\n",
    )
    .await;

    let result = fixture
        .client
        .call_tool(
            "exec_command",
            &ExecCommandInput {
                target: support::cpp_daemon::CPP_TARGET.to_string(),
                cmd: "echo must-not-run".to_string(),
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
        result.is_error,
        "a certificate without a broker principal must be rejected: {:?}",
        result.text_output()
    );
    fixture.shutdown().await;
}
