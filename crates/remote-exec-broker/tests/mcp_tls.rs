#![cfg(feature = "broker-tls")]

#[path = "support/mod.rs"]
mod support;

#[cfg(all(feature = "broker-tls", not(windows)))]
use remote_exec_proto::public::ExecCommandInput;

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
