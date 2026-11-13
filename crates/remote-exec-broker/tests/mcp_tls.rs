#![cfg(feature = "broker-tls")]

#[path = "support/mod.rs"]
mod support;

#[cfg(all(feature = "broker-tls", not(windows)))]
use remote_exec_proto::public::{ExecCommandInput, ListTargetsInput};

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
async fn rustls_broker_executes_command_through_cpp_openssl_tls_daemon() {
    let Some(fixture) = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls().await else {
        return;
    };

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
        result.text_output.contains("openssl-rustls"),
        "unexpected response: {}",
        result.text_output
    );
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
async fn cpp_daemon_accepts_a_certificate_bound_broker_principal() {
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let Some(fixture) = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_principals(
        broker_id, daemon_id,
    )
    .await
    else {
        return;
    };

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
        result.text_output.contains("principal-ok"),
        "unexpected response: {}",
        result.text_output
    );

    let targets = fixture
        .client
        .call_tool("list_targets", &ListTargetsInput {})
        .await
        .unwrap();
    assert!(
        targets.structured_content["targets"]
            .as_array()
            .unwrap()
            .iter()
            .any(|target| target["name"] == support::cpp_daemon::CPP_TARGET
                && target["identity_verified"] == serde_json::json!(true)),
        "expected verified target metadata: {:?}",
        targets.structured_content
    );
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
async fn cpp_daemon_rejects_an_allowlisted_hello_that_differs_from_the_certificate() {
    let certificate_broker = "00000000-0000-4000-8000-0000000000a1";
    let claimed_broker = "00000000-0000-4000-8000-0000000000c3";
    let daemon_id = "00000000-0000-4000-8000-0000000000b2";
    let allowlist = format!("{certificate_broker};{claimed_broker}");
    let Some(fixture) =
        support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_principals_and_allowlist(
            claimed_broker,
            certificate_broker,
            daemon_id,
            &allowlist,
        )
        .await
    else {
        return;
    };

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
        result.text_output
    );
}

#[cfg(all(feature = "broker-tls", not(windows)))]
#[tokio::test]
async fn cpp_daemon_rejects_a_client_certificate_without_a_broker_principal() {
    let Some(fixture) = support::cpp_daemon::CppDaemonBrokerFixture::spawn_tls_with_daemon_config(
        "allowed_brokers = 00000000-0000-4000-8000-0000000000a1\n",
    )
    .await
    else {
        return;
    };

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
        result.text_output
    );
}
