//! Real Rust reverse endpoints. Broker listeners bind once on port zero; tests
//! keep any delayed/proxied listener owned until its relay is enabled.

use std::net::SocketAddr;
use std::path::Path;
use std::time::Duration;

use remote_exec_test_support::certs::TestCerts;
use tokio_util::sync::CancellationToken;

use super::broker_process::BrokerProcess;
use super::test_helpers::{DEFAULT_TEST_TARGET, toml_string};

pub const BROKER_ID: &str = "00000000-0000-4000-8000-0000000000a1";
pub const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000b2";
const READY_TIMEOUT: Duration = Duration::from_secs(15);

pub struct RustReverseBroker {
    pub addr: SocketAddr,
    process: BrokerProcess,
}

impl RustReverseBroker {
    pub async fn spawn(
        root: &Path,
        broker_id: &str,
        expected_daemon_id: Option<&str>,
        tls: Option<&TestCerts>,
    ) -> Self {
        Self::spawn_with_extra_config(root, broker_id, expected_daemon_id, tls, "").await
    }

    pub async fn spawn_with_extra_config(
        root: &Path,
        broker_id: &str,
        expected_daemon_id: Option<&str>,
        tls: Option<&TestCerts>,
        extra_config: &str,
    ) -> Self {
        let identity = expected_daemon_id
            .map(|id| format!("expected_daemon_id = {}\n", toml_string(id)))
            .unwrap_or_default();
        let targets =
            format!("[targets.{DEFAULT_TEST_TARGET}]\nbase_url = \"reverse://\"\n{identity}");
        Self::spawn_broker(root, broker_id, &targets, "", tls, extra_config).await
    }

    pub async fn spawn_dynamic(root: &Path, tls: Option<&TestCerts>, extra_config: &str) -> Self {
        Self::spawn_broker(
            root,
            BROKER_ID,
            "",
            "dynamic_registration = true\n",
            tls,
            extra_config,
        )
        .await
    }

    async fn spawn_broker(
        root: &Path,
        broker_id: &str,
        targets: &str,
        listener_options: &str,
        tls: Option<&TestCerts>,
        extra_config: &str,
    ) -> Self {
        std::fs::create_dir_all(root).unwrap();
        let config_path = root.join("broker.toml");
        let transport = match tls {
            Some(certs) => format!(
                "transport = \"tls\"\n[reverse.tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\n",
                toml_string(&certs.client_cert.display().to_string()),
                toml_string(&certs.client_key.display().to_string()),
                toml_string(&certs.ca_cert.display().to_string()),
            ),
            None => "transport = \"http\"\nallow_insecure_http = true\n".into(),
        };
        std::fs::write(
            &config_path,
            format!(
                "broker_id = {}\nstate_dir = {}\n[exec_output]\ndir = {}\n{targets}[reverse]\nlisten = \"127.0.0.1:0\"\n{listener_options}{transport}\n{extra_config}",
                toml_string(broker_id),
                toml_string(&root.join("state").display().to_string()),
                toml_string(&root.join("transcripts").display().to_string()),
            ),
        )
        .unwrap();
        let process = BrokerProcess::spawn(&config_path, &root.join("broker.log")).await;
        let addr = process.reverse_addr();
        Self { addr, process }
    }

    pub fn listener_addr(&self, name: &str) -> SocketAddr {
        self.process.reverse_listener_addr(name)
    }

    pub async fn call_tool(
        &self,
        name: &str,
        arguments: serde_json::Value,
    ) -> remote_exec_broker::ToolResponse {
        self.process.call_tool(name, &arguments).await.unwrap()
    }

    pub async fn target_healthy(&self) -> bool {
        let result = self.call_tool("list_targets", serde_json::json!({})).await;
        assert!(!result.is_error, "{}", result.text_output());
        result.structured_content["targets"]
            .as_array()
            .unwrap()
            .iter()
            .any(|target| target["name"] == DEFAULT_TEST_TARGET && target["healthy"] == true)
    }

    pub async fn assert_exec(&self, marker: &str) {
        self.assert_exec_on(DEFAULT_TEST_TARGET, marker).await;
    }

    pub async fn assert_exec_on(&self, target: &str, marker: &str) {
        let mut last_error = String::new();
        let result = tokio::time::timeout(READY_TIMEOUT, async {
            loop {
                let result = self
                    .call_tool(
                        "exec_command",
                        serde_json::json!({
                            "target": target,
                            "cmd": format!("echo {marker}"),
                            "tty": false,
                            "login": false,
                            "yield_time_ms": 5000,
                        }),
                    )
                    .await;
                if !result.is_error {
                    return result;
                }
                last_error = result.text_output().into_owned();
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
        })
        .await
        .unwrap_or_else(|_| {
            panic!(
                "reverse daemon did not execute {marker}: {last_error}\n{}",
                self.process.logs()
            )
        });
        assert_eq!(
            result.structured_content["exit_code"],
            0,
            "{}",
            result.text_output()
        );
        assert!(
            result.structured_content["session_id"].is_null(),
            "{}",
            result.text_output()
        );
        assert!(
            result.text_output().contains(marker),
            "{}",
            result.text_output()
        );
    }

    pub async fn shutdown(&mut self) {
        self.process.close().await.unwrap();
    }
}

pub struct RustReverseDaemon {
    stop: CancellationToken,
    task: Option<tokio::task::JoinHandle<anyhow::Result<()>>>,
}

impl RustReverseDaemon {
    pub fn spawn(
        root: &Path,
        address: SocketAddr,
        alternatives: &[SocketAddr],
        expected_broker_id: Option<&str>,
        tls: Option<&TestCerts>,
        registration_timeout_ms: u64,
    ) -> Self {
        Self::spawn_for_target(
            root,
            (DEFAULT_TEST_TARGET, DAEMON_ID),
            address,
            alternatives,
            expected_broker_id,
            tls,
            registration_timeout_ms,
        )
    }

    pub fn spawn_for_target(
        root: &Path,
        (target, daemon_id): (&str, &str),
        address: SocketAddr,
        alternatives: &[SocketAddr],
        expected_broker_id: Option<&str>,
        tls: Option<&TestCerts>,
        registration_timeout_ms: u64,
    ) -> Self {
        Self::spawn_for_route(
            root,
            (target, daemon_id, target),
            address,
            alternatives,
            expected_broker_id,
            tls,
            registration_timeout_ms,
        )
    }

    pub fn spawn_for_route(
        root: &Path,
        (target, daemon_id, route): (&str, &str, &str),
        address: SocketAddr,
        alternatives: &[SocketAddr],
        expected_broker_id: Option<&str>,
        tls: Option<&TestCerts>,
        registration_timeout_ms: u64,
    ) -> Self {
        std::fs::create_dir_all(root).unwrap();
        let identity = expected_broker_id
            .map(|id| format!("expected_broker_id = {}\n", toml_string(id)))
            .unwrap_or_default();
        let transport = match tls {
            Some(certs) => format!(
                "transport = \"tls\"\n[reverse.tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\n",
                toml_string(&certs.daemon_cert.display().to_string()),
                toml_string(&certs.daemon_key.display().to_string()),
                toml_string(&certs.ca_cert.display().to_string()),
            ),
            None => "transport = \"http\"\nallow_insecure_http = true\n".into(),
        };
        let alternatives = toml::Value::Array(
            alternatives
                .iter()
                .map(|address| toml::Value::String(address.to_string()))
                .collect(),
        );
        let config: remote_exec_daemon::config::DaemonConfig = toml::from_str(&format!(
            "target = {}\ndaemon_id = {}\nstate_dir = {}\ndefault_workdir = {}\npty = \"none\"\nconnection_mode = \"reverse\"\n{identity}[exec_replay]\ndir = {}\n[exec_output]\ndir = {}\n[reverse]\nroute = {}\nbroker_addr = \"{address}\"\nalternative_addresses = {alternatives}\nconnect_timeout_ms = 1000\nregistration_timeout_ms = {registration_timeout_ms}\nreconnect_min_ms = 50\nreconnect_max_ms = 100\n{transport}",
            toml_string(target),
            toml_string(daemon_id),
            toml_string(&root.join("state").display().to_string()),
            toml_string(&root.display().to_string()),
            toml_string(&root.join("replay").display().to_string()),
            toml_string(&root.join("transcripts").display().to_string()),
            toml_string(route),
        ))
        .unwrap();
        assert_eq!(config.expected_broker_id.as_deref(), expected_broker_id);
        let stop = CancellationToken::new();
        let shutdown = stop.clone();
        let task = tokio::spawn(remote_exec_daemon::run_until(
            config.into_validated().unwrap(),
            async move { shutdown.cancelled().await },
        ));
        Self {
            stop,
            task: Some(task),
        }
    }

    pub async fn shutdown(&mut self) {
        self.stop.cancel();
        if let Some(task) = self.task.take() {
            tokio::time::timeout(READY_TIMEOUT, task)
                .await
                .expect("reverse daemon did not shut down")
                .unwrap()
                .unwrap();
        }
    }
}

impl Drop for RustReverseDaemon {
    fn drop(&mut self) {
        self.stop.cancel();
    }
}

/// A TLS peer without production identity validation, for rejection tests that
/// must present malformed principals which a real broker refuses at startup.
#[cfg(feature = "broker-tls")]
pub struct InvalidTlsBroker {
    pub addr: SocketAddr,
    pub attempts: std::sync::Arc<std::sync::atomic::AtomicUsize>,
    pub registrations: std::sync::Arc<std::sync::atomic::AtomicUsize>,
    task: tokio::task::JoinHandle<()>,
}

#[cfg(feature = "broker-tls")]
impl InvalidTlsBroker {
    pub async fn spawn(certs: &TestCerts) -> Self {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicUsize, Ordering};
        use tokio::io::AsyncReadExt;

        remote_exec_broker::install_crypto_provider().unwrap();
        let mut roots = rustls::RootCertStore::empty();
        for certificate in
            rustls_pemfile::certs(&mut std::fs::read(&certs.ca_cert).unwrap().as_slice())
        {
            roots.add(certificate.unwrap()).unwrap();
        }
        let certificates =
            rustls_pemfile::certs(&mut std::fs::read(&certs.client_cert).unwrap().as_slice())
                .collect::<Result<Vec<_>, _>>()
                .unwrap();
        let key =
            rustls_pemfile::private_key(&mut std::fs::read(&certs.client_key).unwrap().as_slice())
                .unwrap()
                .unwrap();
        let verifier = rustls::server::WebPkiClientVerifier::builder(Arc::new(roots))
            .build()
            .unwrap();
        let config = rustls::ServerConfig::builder()
            .with_client_cert_verifier(verifier)
            .with_single_cert(certificates, key)
            .unwrap();
        let acceptor = tokio_rustls::TlsAcceptor::from(Arc::new(config));
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let attempts = Arc::new(AtomicUsize::new(0));
        let registrations = Arc::new(AtomicUsize::new(0));
        let (accepted, registered) = (attempts.clone(), registrations.clone());
        let task = tokio::spawn(async move {
            let mut connections = tokio::task::JoinSet::new();
            loop {
                tokio::select! {
                    connection = listener.accept() => {
                        let Ok((stream, _)) = connection else { break };
                        if remote_exec_util::prevent_socket_inheritance(&stream).is_err() {
                            break;
                        }
                        accepted.fetch_add(1, Ordering::SeqCst);
                        let acceptor = acceptor.clone();
                        let registered = registered.clone();
                        connections.spawn(async move {
                            let _ = tokio::time::timeout(Duration::from_secs(5), async {
                                if let Ok(mut stream) = acceptor.accept(stream).await {
                                    if stream.read(&mut [0; 1]).await.is_ok_and(|n| n > 0) {
                                        registered.fetch_add(1, Ordering::SeqCst);
                                    }
                                }
                            }).await;
                        });
                    }
                    _ = connections.join_next(), if !connections.is_empty() => {}
                }
            }
        });
        Self {
            addr,
            attempts,
            registrations,
            task,
        }
    }
}

#[cfg(feature = "broker-tls")]
impl Drop for InvalidTlsBroker {
    fn drop(&mut self) {
        self.task.abort();
    }
}
