use std::path::{Path, PathBuf};
use std::time::Duration;

use remote_exec_broker::{Connection, RemoteExecClient, ToolResponse};
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{ForwardPortProtocol, ForwardPortsInput};
use tempfile::TempDir;

use super::tunnel_drop_proxy::{TunnelDropProxy, TunnelDropProxyOptions};

#[cfg(feature = "broker-tls")]
use super::certs::TestCerts;

#[cfg(feature = "broker-tls")]
type TestCertWriter = fn(&Path, &remote_exec_pki::DevInitSpec) -> TestCerts;

#[cfg(feature = "broker-tls")]
fn write_rsa_test_certs(dir: &Path, spec: &remote_exec_pki::DevInitSpec) -> TestCerts {
    // Existing fixture keys are distinct RSA-2048 PKCS#8 keys. Certificates
    // are freshly signed so the RSA tests exercise current URI/name policies.
    remote_exec_test_support::certs::write_rsa_test_certs_for_spec(
        dir,
        spec,
        include_str!("../../../remote-exec-daemon-cpp/tests/fixtures/tls/other-client.key"),
        include_str!("../../../remote-exec-daemon-cpp/tests/fixtures/tls/client.key"),
        include_str!("../../../remote-exec-daemon-cpp/tests/fixtures/tls/server.key"),
    )
}

pub const CPP_TARGET: &str = "builder-cpp";
pub const CPP_MUX_TARGET_A: &str = "builder-cpp-a";
pub const CPP_MUX_TARGET_B: &str = "builder-cpp-b";

pub const FAST_YIELD_DAEMON_CONFIG: &str = "yield_time_exec_command_default_ms = 1\n\
yield_time_exec_command_max_ms = 5000\n\
yield_time_exec_command_min_ms = 1\n\
yield_time_write_stdin_poll_default_ms = 1\n\
yield_time_write_stdin_poll_max_ms = 5000\n\
yield_time_write_stdin_poll_min_ms = 1\n\
yield_time_write_stdin_input_default_ms = 1\n\
yield_time_write_stdin_input_max_ms = 5000\n\
yield_time_write_stdin_input_min_ms = 1\n";

const CPP_READY_TIMEOUT: Duration = Duration::from_secs(20);
const CPP_READY_POLL: Duration = Duration::from_millis(50);

// Every broker fixture owns its transcript directory as well as its state.
// Concurrent fixtures must not load/rotate the operator's default store.
fn write_broker_config(path: &Path, body: String) -> std::io::Result<()> {
    let mut config: toml::Table = toml::from_str(&body).expect("valid broker fixture config");
    let output = config
        .entry("exec_output")
        .or_insert_with(|| toml::Value::Table(toml::Table::new()))
        .as_table_mut()
        .expect("exec_output fixture table");
    output.entry("dir").or_insert_with(|| {
        toml::Value::String(
            path.parent()
                .expect("fixture directory")
                .join("broker-transcripts")
                .display()
                .to_string(),
        )
    });
    std::fs::write(
        path,
        toml::to_string(&config).expect("serialize broker fixture config"),
    )
}

fn merge_broker_config(base: &mut toml::Table, overrides: toml::Table) {
    for (key, value) in overrides {
        match value {
            toml::Value::Table(overrides) => {
                if let Some(toml::Value::Table(existing)) = base.get_mut(&key) {
                    merge_broker_config(existing, overrides);
                } else {
                    base.insert(key, toml::Value::Table(overrides));
                }
            }
            value => {
                base.insert(key, value);
            }
        }
    }
}

pub struct CppDaemonBrokerFixture {
    _tempdir: TempDir,
    #[cfg(feature = "broker-tls")]
    _cert_tempdir: Option<TempDir>,
    #[cfg(feature = "broker-tls")]
    tls_certs: Option<TestCerts>,
    pub client: RemoteExecClient,
    proxy: TunnelDropProxy,
    daemon: tokio::process::Child,
    daemon_workdir: PathBuf,
    local_workdir: PathBuf,
}

impl CppDaemonBrokerFixture {
    /// Use the transport directly to exercise peer rejection without the
    /// production broker rejecting its own deliberately invalid identity first.
    #[cfg(feature = "broker-tls")]
    pub async fn connect_raw_tls(
        &self,
        broker_uris: Option<&[&str]>,
    ) -> anyhow::Result<tokio_rustls::client::TlsStream<tokio::net::TcpStream>> {
        let mut certs = self.tls_certs.clone().expect("TLS fixture");
        if let Some(uris) = broker_uris {
            certs.client_cert = self._tempdir.path().join("raw-client.pem");
            remote_exec_test_support::certs::replace_broker_uri_sans(&certs, uris);
        }
        let mut roots = rustls::RootCertStore::empty();
        for certificate in rustls_pemfile::certs(&mut std::fs::read(&certs.ca_cert)?.as_slice()) {
            roots.add(certificate?)?;
        }
        let certificates =
            rustls_pemfile::certs(&mut std::fs::read(&certs.client_cert)?.as_slice())
                .collect::<Result<Vec<_>, _>>()?;
        let key = rustls_pemfile::private_key(&mut std::fs::read(&certs.client_key)?.as_slice())?
            .expect("client key");
        let config = rustls::ClientConfig::builder()
            .with_root_certificates(roots)
            .with_client_auth_cert(certificates, key)?;
        let connector = tokio_rustls::TlsConnector::from(std::sync::Arc::new(config));
        let stream = tokio::net::TcpStream::connect(self.proxy.listen_addr).await?;
        Ok(connector
            .connect(
                rustls::pki_types::ServerName::try_from("localhost")?,
                stream,
            )
            .await?)
    }

    pub async fn shutdown(mut self) {
        tokio::time::timeout(Duration::from_secs(15), self.client.close())
            .await
            .expect("C++ fixture broker shutdown timed out")
            .unwrap();
        remote_exec_test_support::process::shutdown_child(&mut self.daemon).await;
        self.proxy.stop();
    }

    pub async fn spawn() -> Self {
        Self::spawn_mux().await
    }

    pub async fn spawn_with_daemon_config(extra_daemon_config: &str) -> Self {
        Self::spawn_mux_with_daemon_config(extra_daemon_config).await
    }

    /// Merge extra broker TOML from the root, including local relay selection
    /// or nested overrides such as `[local.transfer_limits]`.
    pub async fn spawn_with_daemon_and_broker_config(
        extra_daemon_config: &str,
        extra_broker_config: &str,
    ) -> Self {
        Self::spawn_with_transport(extra_daemon_config, extra_broker_config, None, None, None).await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_tls() -> Self {
        Self::spawn_tls_with_daemon_config("").await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_tls_with_daemon_config(extra_daemon_config: &str) -> Self {
        let cert_dir = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../remote-exec-daemon-cpp/tests/fixtures/tls");
        let certs = TestCerts {
            ca_cert: cert_dir.join("ca.pem"),
            client_cert: cert_dir.join("client.pem"),
            client_key: cert_dir.join("client.key"),
            daemon_cert: cert_dir.join("server.pem"),
            daemon_key: cert_dir.join("server.key"),
        };
        Self::spawn_with_transport(extra_daemon_config, "", Some((None, certs)), None, None).await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_tls_with_principals(broker_id: &str, daemon_id: &str) -> Self {
        Self::spawn_tls_with_principals_and_allowlist(broker_id, broker_id, daemon_id, broker_id)
            .await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_tls_with_principals_and_allowlist(
        broker_id: &str,
        certificate_broker_id: &str,
        daemon_id: &str,
        allowed_brokers: &str,
    ) -> Self {
        Self::spawn_tls_with_principals_using(
            broker_id,
            certificate_broker_id,
            daemon_id,
            allowed_brokers,
            remote_exec_test_support::certs::write_test_certs_for_spec,
        )
        .await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_rsa_tls_with_principals(
        broker_id: &str,
        certificate_broker_id: &str,
        daemon_id: &str,
        allowed_brokers: &str,
    ) -> Self {
        Self::spawn_tls_with_principals_using(
            broker_id,
            certificate_broker_id,
            daemon_id,
            allowed_brokers,
            write_rsa_test_certs,
        )
        .await
    }

    #[cfg(feature = "broker-tls")]
    async fn spawn_tls_with_principals_using(
        broker_id: &str,
        certificate_broker_id: &str,
        daemon_id: &str,
        allowed_brokers: &str,
        write_certs: TestCertWriter,
    ) -> Self {
        let cert_dir = tempfile::tempdir().expect("create certificate fixture directory");
        let spec = remote_exec_pki::DevInitSpec {
            broker_id: Some(certificate_broker_id.to_string()),
            ca_common_name: "remote-exec-ca".to_string(),
            broker_common_name: "remote-exec-broker".to_string(),
            daemon_specs: vec![remote_exec_pki::DaemonCertSpec::localhost(
                CPP_TARGET, daemon_id,
            )],
        };
        let certs = write_certs(cert_dir.path(), &spec);
        let daemon_extra = format!(
            "daemon_id = {daemon_id}\n{}",
            if allowed_brokers.is_empty() {
                String::new()
            } else {
                format!("allowed_brokers = {allowed_brokers}\n")
            }
        );
        Self::spawn_with_transport(
            &daemon_extra,
            "",
            Some((Some(cert_dir), certs)),
            Some(daemon_id),
            Some(broker_id),
        )
        .await
    }

    pub async fn spawn_mux() -> Self {
        Self::spawn_with_transport("", "", None, None, None).await
    }

    pub async fn spawn_mux_with_daemon_config(extra_daemon_config: &str) -> Self {
        Self::spawn_with_transport(extra_daemon_config, "", None, None, None).await
    }

    pub async fn spawn_mux_with_daemon_config_for_workdir(
        config: impl FnOnce(&Path) -> String,
    ) -> Self {
        Self::spawn_with_transport_config(config, "", None, None, None).await
    }

    pub async fn spawn_mux_with_broker_config(extra_broker_config: &str) -> Self {
        Self::spawn_with_transport("", extra_broker_config, None, None, None).await
    }

    async fn spawn_with_transport(
        extra_daemon_config: &str,
        extra_broker_config: &str,
        #[cfg(feature = "broker-tls")] tls: Option<(Option<TempDir>, TestCerts)>,
        #[cfg(not(feature = "broker-tls"))] _tls: Option<()>,
        expected_daemon_id: Option<&str>,
        broker_id: Option<&str>,
    ) -> Self {
        Self::spawn_with_transport_config(
            |_| extra_daemon_config.to_string(),
            extra_broker_config,
            #[cfg(feature = "broker-tls")]
            tls,
            #[cfg(not(feature = "broker-tls"))]
            _tls,
            expected_daemon_id,
            broker_id,
        )
        .await
    }

    async fn spawn_with_transport_config(
        build_daemon_config: impl FnOnce(&Path) -> String,
        extra_broker_config: &str,
        #[cfg(feature = "broker-tls")] tls: Option<(Option<TempDir>, TestCerts)>,
        #[cfg(not(feature = "broker-tls"))] _tls: Option<()>,
        expected_daemon_id: Option<&str>,
        broker_id: Option<&str>,
    ) -> Self {
        let daemon_binary = cpp_daemon_binary();
        remote_exec_broker::install_crypto_provider().unwrap();

        #[cfg(not(feature = "broker-tls"))]
        let _ = expected_daemon_id;

        #[cfg(feature = "broker-tls")]
        let (cert_tempdir, certs) = tls
            .map(|(tempdir, certs)| (tempdir, Some(certs)))
            .unwrap_or((None, None));
        let tempdir = tempfile::tempdir().unwrap();
        let daemon_binary = stage_cpp_daemon_binary(&daemon_binary, tempdir.path());
        let broker_config = tempdir.path().join("broker.toml");
        let daemon_config = tempdir.path().join("daemon-cpp.ini");
        let daemon_workdir = tempdir.path().join("daemon-workdir");
        let local_workdir = tempdir.path().join("local-work");
        std::fs::create_dir_all(&daemon_workdir).unwrap();
        std::fs::create_dir_all(&local_workdir).unwrap();

        let extra_daemon_config = build_daemon_config(&daemon_workdir);
        let daemon_bound_addr_file = tempdir.path().join("daemon-bound-addr.txt");
        #[cfg(feature = "broker-tls")]
        let tls_config = certs
            .as_ref()
            .map(|certs| {
                format!(
                    "transport = tls\ntls_cert_pem = {}\ntls_key_pem = {}\ntls_ca_pem = {}\n",
                    cpp_config_path(&certs.daemon_cert),
                    cpp_config_path(&certs.daemon_key),
                    cpp_config_path(&certs.ca_cert),
                )
            })
            .unwrap_or_default();
        #[cfg(not(feature = "broker-tls"))]
        let tls_config = String::new();
        let replay_dir = tempdir.path().join("daemon-replay");
        let state_dir = tempdir.path().join("daemon-state");
        let daemon_config_body = format!(
            "target = {CPP_TARGET}\nlisten_host = 127.0.0.1\nlisten_port = 0\ndefault_workdir = {}\ntest_bound_addr_file = {}\nexec_replay_dir = {}\nstate_dir = {}\n{}{}",
            cpp_config_path(&daemon_workdir),
            cpp_config_path(&daemon_bound_addr_file),
            cpp_config_path(&replay_dir),
            cpp_config_path(&state_dir),
            tls_config,
            extra_daemon_config,
        );
        let (daemon, backend_addr) = spawn_cpp_daemon_with_bound_addr(
            &daemon_binary,
            &daemon_config,
            &daemon_bound_addr_file,
            daemon_config_body,
            #[cfg(feature = "broker-tls")]
            certs.is_none(),
            #[cfg(not(feature = "broker-tls"))]
            true,
        )
        .await;
        let proxy = TunnelDropProxy::spawn(
            backend_addr,
            TunnelDropProxyOptions {
                panic_context: "C++ tunnel-drop proxy",
            },
        )
        .await;
        let daemon_addr = proxy.listen_addr;

        #[cfg(feature = "broker-tls")]
        let broker_target = if let Some(certs) = certs.as_ref() {
            format!(
                "base_url = \"https://localhost:{}\"\nca_pem = {}\nclient_cert_pem = {}\nclient_key_pem = {}\nverify_server_name = false\n{}",
                daemon_addr.port(),
                super::test_helpers::toml_string(&certs.ca_cert.display().to_string()),
                super::test_helpers::toml_string(&certs.client_cert.display().to_string()),
                super::test_helpers::toml_string(&certs.client_key.display().to_string()),
                expected_daemon_id
                    .map(|id| format!("expected_daemon_id = \"{id}\""))
                    .unwrap_or_else(|| format!("expected_daemon_name = \"{CPP_TARGET}\"")),
            )
        } else {
            format!(
                "base_url = \"http://{daemon_addr}\"\nallow_insecure_http = true\nexpected_daemon_name = \"{CPP_TARGET}\""
            )
        };
        #[cfg(not(feature = "broker-tls"))]
        let broker_target = format!(
            "base_url = \"http://{daemon_addr}\"\nallow_insecure_http = true\nexpected_daemon_name = \"{CPP_TARGET}\""
        );

        let broker_config_body = format!(
            r#"{broker_id_line}state_dir = {state_dir}
[targets.{target}]
{broker_target}

[local]
default_workdir = {local_workdir}
pty = "none"
"#,
            target = CPP_TARGET,
            broker_target = broker_target,
            // state_dir is emitted at top level below
            local_workdir = super::test_helpers::toml_string(&local_workdir.display().to_string()),
            state_dir = super::test_helpers::toml_string(
                &tempdir.path().join("broker-state").display().to_string()
            ),
            broker_id_line = broker_id
                .map(|id| format!("broker_id = \"{id}\"\n"))
                .unwrap_or_default(),
        );
        let mut broker_options: toml::Table = toml::from_str(&broker_config_body).unwrap();
        merge_broker_config(
            &mut broker_options,
            toml::from_str(extra_broker_config).unwrap(),
        );
        write_broker_config(&broker_config, toml::to_string(&broker_options).unwrap()).unwrap();

        let client = RemoteExecClient::connect(Connection::Config {
            config_path: broker_config,
        })
        .await
        .unwrap();

        Self {
            _tempdir: tempdir,
            #[cfg(feature = "broker-tls")]
            _cert_tempdir: cert_tempdir,
            #[cfg(feature = "broker-tls")]
            tls_certs: certs,
            client,
            proxy,
            daemon,
            daemon_workdir,
            local_workdir,
        }
    }

    pub async fn wait_for_metadata(&self) {
        tokio::time::timeout(CPP_READY_TIMEOUT, async {
            loop {
                let result = self
                    .client
                    .call_tool("list_targets", &serde_json::json!({}))
                    .await
                    .unwrap();
                if result.structured_content["targets"]
                    .as_array()
                    .is_some_and(|targets| {
                        targets
                            .iter()
                            .any(|target| target["name"] == CPP_TARGET && target["healthy"] == true)
                    })
                {
                    return;
                }
                tokio::time::sleep(CPP_READY_POLL).await;
            }
        })
        .await
        .expect("C++ target metadata must finish background initialization");
    }

    pub fn daemon_workdir(&self) -> &Path {
        &self.daemon_workdir
    }

    pub fn local_workdir(&self) -> &Path {
        &self.local_workdir
    }

    /// Drop every proxied broker-daemon connection without stopping the daemon.
    pub async fn drop_connections(&self) {
        self.proxy.drop_connections().await;
    }

    pub async fn open_forward(
        &self,
        listen_side: &str,
        connect_side: &str,
        listen_endpoint: String,
        connect_endpoint: String,
        protocol: ForwardPortProtocol,
    ) -> ToolResponse {
        self.client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::Open {
                    listen_side: listen_side.to_string(),
                    connect_side: connect_side.to_string(),
                    forwards: vec![remote_exec_proto::public::ForwardPortSpec {
                        listen_endpoint,
                        connect_endpoint,
                        protocol,
                    }],
                },
            )
            .await
            .unwrap()
    }

    pub async fn open_tcp_forward(&self, connect_endpoint: &str) -> ToolResponse {
        self.open_forward(
            CPP_TARGET,
            "local",
            "127.0.0.1:0".to_string(),
            connect_endpoint.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await
    }

    pub async fn close_forward(&self, forward_id: String) -> ToolResponse {
        self.client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::Close {
                    forward_ids: vec![forward_id.into()],
                },
            )
            .await
            .unwrap()
    }
}

impl Drop for CppDaemonBrokerFixture {
    fn drop(&mut self) {
        self.proxy.stop();
        let _ = self.daemon.start_kill();
    }
}

/// Two real C++ daemons behind one broker with yamux links enabled, so a
/// forward can use listener-mode mux forwarding on both sides.
pub struct CppMuxPairBrokerFixture {
    _tempdir: TempDir,
    pub client: RemoteExecClient,
    proxies: Vec<TunnelDropProxy>,
    daemons: Vec<tokio::process::Child>,
    workdirs: Vec<PathBuf>,
}

impl CppMuxPairBrokerFixture {
    pub async fn shutdown(mut self) {
        tokio::time::timeout(Duration::from_secs(15), self.client.close())
            .await
            .expect("C++ pair broker shutdown timed out")
            .unwrap();
        for daemon in &mut self.daemons {
            remote_exec_test_support::process::shutdown_child(daemon).await;
        }
        for proxy in &mut self.proxies {
            proxy.stop();
        }
    }

    pub async fn spawn() -> Self {
        Self::spawn_with_extra_config("", "").await
    }

    pub async fn spawn_with_extra_config(target_a_extra: &str, target_b_extra: &str) -> Self {
        let daemon_binary = cpp_daemon_binary();
        remote_exec_broker::install_crypto_provider().unwrap();

        let tempdir = tempfile::tempdir().unwrap();
        let daemon_binary = stage_cpp_daemon_binary(&daemon_binary, tempdir.path());
        let mut proxies = Vec::new();
        let mut daemons = Vec::new();
        let mut workdirs = Vec::new();
        let mut target_configs = Vec::new();

        for target in [CPP_MUX_TARGET_A, CPP_MUX_TARGET_B] {
            let daemon_config = tempdir.path().join(format!("daemon-{target}.ini"));
            let daemon_workdir = tempdir.path().join(format!("daemon-workdir-{target}"));
            std::fs::create_dir_all(&daemon_workdir).unwrap();
            workdirs.push(daemon_workdir.clone());
            let daemon_bound_addr_file = tempdir.path().join(format!("daemon-{target}.addr"));
            let replay_dir = tempdir.path().join(format!("daemon-{target}-replay"));
            let state_dir = tempdir.path().join(format!("daemon-{target}-state"));
            let extra = if target == CPP_MUX_TARGET_A {
                target_a_extra
            } else {
                target_b_extra
            };
            let daemon_config_body = format!(
                "target = {target}\nlisten_host = 127.0.0.1\nlisten_port = 0\ndefault_workdir = {}\ntest_bound_addr_file = {}\nexec_replay_dir = {}\nstate_dir = {}\n{extra}\n",
                cpp_config_path(&daemon_workdir),
                cpp_config_path(&daemon_bound_addr_file),
                cpp_config_path(&replay_dir),
                cpp_config_path(&state_dir),
            );
            let (daemon, backend_addr) = spawn_cpp_daemon_with_bound_addr(
                &daemon_binary,
                &daemon_config,
                &daemon_bound_addr_file,
                daemon_config_body,
                true,
            )
            .await;
            daemons.push(daemon);
            let proxy = TunnelDropProxy::spawn(
                backend_addr,
                TunnelDropProxyOptions {
                    panic_context: "C++ mux pair tunnel-drop proxy",
                },
            )
            .await;
            target_configs.push(format!(
                "[targets.{target}]\nbase_url = \"http://{}\"\nallow_insecure_http = true\nexpected_daemon_name = \"{target}\"",
                proxy.listen_addr
            ));
            proxies.push(proxy);
        }

        let broker_config = tempdir.path().join("broker.toml");
        let state_dir = super::test_helpers::toml_string(
            &tempdir.path().join("broker-state").display().to_string(),
        );
        write_broker_config(
            &broker_config,
            format!("state_dir = {state_dir}\n") + &target_configs.join("\n\n") + "\n",
        )
        .unwrap();
        let client = RemoteExecClient::connect(Connection::Config {
            config_path: broker_config,
        })
        .await
        .unwrap();

        Self {
            _tempdir: tempdir,
            client,
            proxies,
            daemons,
            workdirs,
        }
    }

    pub fn workdir(&self, index: usize) -> &Path {
        &self.workdirs[index]
    }

    /// Drop every proxied broker-daemon connection without stopping either daemon.
    pub async fn drop_connections(&self) {
        for proxy in &self.proxies {
            proxy.drop_connections().await;
        }
    }

    /// Drop one target's proxied broker-daemon connections.
    pub async fn drop_target_connections(&self, index: usize) {
        self.proxies[index].drop_connections().await;
    }

    /// Stop one target's proxy listener while leaving its daemon alive.
    pub fn stop_target_proxy(&mut self, index: usize) {
        self.proxies[index].stop();
    }

    /// Restart one target's proxy listener on the same address.
    pub async fn start_target_proxy(&mut self, index: usize) {
        let listen_addr = self.proxies[index].listen_addr;
        let daemon_addr = *self.proxies[index].daemon_addr.lock().await;
        for _ in 0..100 {
            if let Ok(proxy) = TunnelDropProxy::try_spawn_on(
                listen_addr,
                daemon_addr,
                TunnelDropProxyOptions {
                    panic_context: "C++ mux pair tunnel-drop proxy",
                },
            )
            .await
            {
                self.proxies[index] = proxy;
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
        }
        panic!("could not restart C++ tunnel-drop proxy");
    }

    pub async fn open_forward(
        &self,
        listen_side: &str,
        connect_side: &str,
        listen_endpoint: String,
        connect_endpoint: String,
        protocol: ForwardPortProtocol,
    ) -> ToolResponse {
        self.client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::Open {
                    listen_side: listen_side.to_string(),
                    connect_side: connect_side.to_string(),
                    forwards: vec![remote_exec_proto::public::ForwardPortSpec {
                        listen_endpoint,
                        connect_endpoint,
                        protocol,
                    }],
                },
            )
            .await
            .unwrap()
    }

    pub async fn close_forward(&self, forward_id: String) -> ToolResponse {
        self.client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::Close {
                    forward_ids: vec![forward_id.into()],
                },
            )
            .await
            .unwrap()
    }
}

impl Drop for CppMuxPairBrokerFixture {
    fn drop(&mut self) {
        for proxy in &mut self.proxies {
            proxy.stop();
        }
        for daemon in &mut self.daemons {
            let _ = daemon.start_kill();
        }
    }
}

pub async fn wait_for_forward_ready(
    client: &RemoteExecClient,
    forward_id: &str,
    timeout: Duration,
) -> serde_json::Value {
    let started = std::time::Instant::now();
    loop {
        let response = client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::List {
                    forward_ids: vec![ForwardId::new(forward_id)],
                    listen_side: None,
                    connect_side: None,
                },
            )
            .await
            .unwrap();
        let entry = response.structured_content["forwards"][0].clone();
        if entry["phase"] == "ready" {
            return entry;
        }
        if started.elapsed() >= timeout {
            panic!("forward `{forward_id}` did not become ready within {timeout:?}; last={entry}");
        }
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
}

pub struct CrashableCppDaemonBrokerFixture {
    _tempdir: TempDir,
    broker_config: PathBuf,
    pub client: RemoteExecClient,
    broker: tokio::process::Child,
    daemon: tokio::process::Child,
}

impl CrashableCppDaemonBrokerFixture {
    pub async fn spawn_with_daemon_config(extra_daemon_config: &str) -> Self {
        let daemon_binary = cpp_daemon_binary();
        remote_exec_broker::install_crypto_provider().unwrap();

        let tempdir = tempfile::tempdir().unwrap();
        let daemon_binary = stage_cpp_daemon_binary(&daemon_binary, tempdir.path());
        let broker_config = tempdir.path().join("broker-http.toml");
        let daemon_config = tempdir.path().join("daemon-cpp.ini");
        let daemon_workdir = tempdir.path().join("daemon-workdir");
        let local_workdir = tempdir.path().join("local-work");
        std::fs::create_dir_all(&daemon_workdir).unwrap();
        std::fs::create_dir_all(&local_workdir).unwrap();
        let daemon_bound_addr_file = tempdir.path().join("daemon-bound-addr.txt");
        let replay_dir = tempdir.path().join("daemon-replay");
        let state_dir = tempdir.path().join("daemon-state");
        let daemon_config_body = format!(
            "target = {CPP_TARGET}\nlisten_host = 127.0.0.1\nlisten_port = 0\ndefault_workdir = {}\ntest_bound_addr_file = {}\nexec_replay_dir = {}\nstate_dir = {}\n{extra_daemon_config}",
            cpp_config_path(&daemon_workdir),
            cpp_config_path(&daemon_bound_addr_file),
            cpp_config_path(&replay_dir),
            cpp_config_path(&state_dir)
        );
        let (daemon, daemon_addr) = spawn_cpp_daemon_with_bound_addr(
            &daemon_binary,
            &daemon_config,
            &daemon_bound_addr_file,
            daemon_config_body,
            true,
        )
        .await;

        write_broker_config(
            &broker_config,
            format!(
                r#"[targets.{target}]
base_url = "http://{daemon_addr}"
allow_insecure_http = true
expected_daemon_name = "{target}"

[local]
default_workdir = {local_workdir}
pty = "none"

[mcp]
transport = "streamable_http"
listen = {broker_listen}
path = "/mcp"
"#,
                target = CPP_TARGET,
                daemon_addr = daemon_addr,
                local_workdir =
                    super::test_helpers::toml_string(&local_workdir.display().to_string()),
                broker_listen = super::test_helpers::toml_string("127.0.0.1:0"),
            ),
        )
        .unwrap();

        let mut broker = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        broker.arg(&broker_config);
        super::apply_quiet_test_logging(&mut broker);
        super::streamable_http_child::configure_streamable_http_broker_child(&mut broker);
        broker.kill_on_drop(true);
        let mut broker = broker.spawn().unwrap();
        let broker_addr = super::streamable_http_child::wait_for_streamable_http_bound_addr(
            &mut broker,
            "C++ broker",
        )
        .await;
        let broker_url = format!("http://{broker_addr}/mcp");
        wait_until_ready_mcp_http(&broker_url).await;
        let client = RemoteExecClient::connect(Connection::StreamableHttp { url: broker_url })
            .await
            .unwrap();

        Self {
            _tempdir: tempdir,
            broker_config,
            client,
            broker,
            daemon,
        }
    }

    pub async fn kill_broker(&mut self) {
        let _ = self.broker.start_kill();
        let _ = self.broker.wait().await;
    }
}

impl Drop for CrashableCppDaemonBrokerFixture {
    fn drop(&mut self) {
        let _ = self.broker.start_kill();
        let _ = self.daemon.start_kill();
    }
}

pub struct CppReverseBrokerFixture {
    _tempdir: TempDir,
    pub rejecting_peer: super::reverse_peer::RejectingReversePeer,
    pub client: super::broker_process::BrokerProcess,
    daemon: tokio::process::Child,
}

impl CppReverseBrokerFixture {
    pub async fn shutdown(mut self) {
        tokio::time::timeout(Duration::from_secs(15), self.client.close())
            .await
            .expect("C++ reverse broker shutdown timed out")
            .unwrap();
        remote_exec_test_support::process::shutdown_child(&mut self.daemon).await;
    }

    pub async fn spawn() -> Self {
        Self::spawn_with_target(CPP_TARGET).await
    }

    pub async fn spawn_with_target(target: &str) -> Self {
        Self::spawn_with_transport(target, target, false, None).await
    }

    pub async fn spawn_dynamic() -> Self {
        Self::spawn_with_transport(CPP_TARGET, "cpp-daemon-label", true, None).await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_tls(server_name: &str, require_broker_id: bool) -> Self {
        Self::spawn_with_transport(
            CPP_TARGET,
            CPP_TARGET,
            false,
            Some((
                server_name,
                require_broker_id,
                remote_exec_test_support::certs::write_test_certs_for_spec,
            )),
        )
        .await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_rsa_tls(server_name: &str, require_broker_id: bool) -> Self {
        Self::spawn_with_transport(
            CPP_TARGET,
            CPP_TARGET,
            false,
            Some((server_name, require_broker_id, write_rsa_test_certs)),
        )
        .await
    }

    #[cfg(feature = "broker-tls")]
    pub async fn spawn_dynamic_tls(advertised_name: &str) -> Self {
        Self::spawn_with_transport(
            CPP_TARGET,
            advertised_name,
            true,
            Some((
                "",
                false,
                remote_exec_test_support::certs::write_test_certs_for_spec,
            )),
        )
        .await
    }

    async fn spawn_with_transport(
        target: &str,
        advertised_name: &str,
        dynamic: bool,
        #[cfg(feature = "broker-tls")] tls: Option<(&str, bool, TestCertWriter)>,
        #[cfg(not(feature = "broker-tls"))] _tls: Option<()>,
    ) -> Self {
        let daemon_binary = cpp_daemon_binary();
        remote_exec_broker::install_crypto_provider().unwrap();

        let rejecting_peer = super::reverse_peer::RejectingReversePeer::spawn().await;
        let rejected_reverse_port = rejecting_peer.addr.port();

        let tempdir = tempfile::tempdir().unwrap();
        let daemon_binary = stage_cpp_daemon_binary(&daemon_binary, tempdir.path());
        let broker_config = tempdir.path().join("broker.toml");
        let daemon_config = tempdir.path().join("daemon-cpp.ini");
        let daemon_workdir = tempdir.path().join("daemon-workdir");
        std::fs::create_dir_all(&daemon_workdir).unwrap();
        #[cfg(feature = "broker-tls")]
        let tls_settings = tls.map(|(server_name, require_broker_id, write_certs)| {
            let broker_id = "00000000-0000-4000-8000-0000000000a1";
            let daemon_id = "00000000-0000-4000-8000-0000000000b2";
            let certs = write_certs(
                tempdir.path(),
                &remote_exec_pki::DevInitSpec {
                    broker_id: Some(broker_id.into()),
                    ca_common_name: "reverse-tls-test-ca".into(),
                    broker_common_name: if server_name.is_empty() { "broker-certificate-label" } else { server_name }.into(),
                    daemon_specs: vec![remote_exec_pki::DaemonCertSpec::localhost("daemon-certificate-label", daemon_id)],
                },
            );
            let broker_identity = format!("broker_id = \"{broker_id}\"\n");
            let target_identity = if require_broker_id {
                format!("expected_daemon_id = \"{daemon_id}\"\n")
            } else {
                String::new()
            };
            let broker_transport = format!(
                "transport = \"tls\"\n[reverse.tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\n",
                super::test_helpers::toml_string(&certs.client_cert.display().to_string()),
                super::test_helpers::toml_string(&certs.client_key.display().to_string()),
                super::test_helpers::toml_string(&certs.ca_cert.display().to_string()),
            );
            let daemon_transport = format!(
                "daemon_id = {daemon_id}\nreverse_transport = tls\nreverse_tls_cert_pem = {}\nreverse_tls_key_pem = {}\nreverse_tls_ca_pem = {}\nreverse_tls_server_name = {server_name}\nreverse_tls_verify_server_name = {}\n{}",
                cpp_config_path(&certs.daemon_cert),
                cpp_config_path(&certs.daemon_key),
                cpp_config_path(&certs.ca_cert),
                !server_name.is_empty(),
                if require_broker_id {
                    format!("expected_broker_id = {broker_id}\n")
                } else {
                    String::new()
                },
            );
            (broker_identity, target_identity, broker_transport, daemon_transport)
        });
        let plain_settings = (
            String::new(),
            String::new(),
            "transport = \"http\"\nallow_insecure_http = true\n".to_string(),
            "reverse_transport = http\nreverse_allow_insecure_http = true\n".to_string(),
        );
        #[cfg(feature = "broker-tls")]
        let (broker_identity, target_identity, broker_transport, daemon_transport) =
            tls_settings.unwrap_or(plain_settings);
        #[cfg(not(feature = "broker-tls"))]
        let (broker_identity, target_identity, broker_transport, daemon_transport) = plain_settings;
        let broker_state_dir = super::test_helpers::toml_string(
            &tempdir.path().join("broker-state").display().to_string(),
        );
        let quoted_target = super::test_helpers::toml_string(target);
        let quoted_advertised_name = super::test_helpers::toml_string(advertised_name);
        let (target_config, listener_options) = if dynamic {
            (String::new(), "dynamic_registration = true\n")
        } else {
            (
                format!(
                    "[targets.{quoted_target}]\nbase_url = \"reverse://\"\nexpected_daemon_name = {quoted_advertised_name}\n{target_identity}"
                ),
                "",
            )
        };
        write_broker_config(
            &broker_config,
            format!(
                r#"{broker_identity}state_dir = {broker_state_dir}

{target_config}
[reverse]
listen = "127.0.0.1:0"
{listener_options}{broker_transport}
"#
            ),
        )
        .unwrap();

        let client = super::broker_process::BrokerProcess::spawn(
            &broker_config,
            &tempdir.path().join("broker.log"),
        )
        .await;
        let reverse_addr = client.reverse_addr();

        let replay_dir = tempdir.path().join("daemon-replay");
        let state_dir = tempdir.path().join("daemon-state");
        let daemon_body = format!(
            "target = {advertised_name}\nreverse_route = {target}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {rejected_reverse_port}\nreverse_broker_alternative_addresses = 127.0.0.1:{}\n{daemon_transport}reverse_reconnect_ms = 50\ndefault_workdir = {}\nexec_replay_dir = {}\nstate_dir = {}\n",
            reverse_addr.port(),
            cpp_config_path(&daemon_workdir),
            cpp_config_path(&replay_dir),
            cpp_config_path(&state_dir),
        );
        std::fs::write(&daemon_config, daemon_body).unwrap();

        let mut command = tokio::process::Command::new(&daemon_binary);
        command.arg(&daemon_config);
        super::apply_quiet_test_logging(&mut command);
        let daemon = spawn_cpp_daemon_process(&mut command).await;

        let fixture = Self {
            _tempdir: tempdir,
            rejecting_peer,
            client,
            daemon,
        };
        fixture.wait_until_ready(target).await;
        fixture
    }

    async fn wait_until_ready(&self, target_name: &str) {
        tokio::time::timeout(CPP_READY_TIMEOUT, async {
            loop {
                let result = self
                    .client
                    .call_tool("list_targets", &serde_json::json!({}))
                    .await
                    .unwrap();
                assert!(!result.is_error, "{}", result.text_output());
                if result.structured_content["targets"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .any(|target| target["name"] == target_name && target["healthy"] == true)
                {
                    return;
                }
                tokio::time::sleep(CPP_READY_POLL).await;
            }
        })
        .await
        .unwrap_or_else(|_| {
            panic!(
                "C++ reverse daemon did not become healthy:\n{}",
                self.client.logs()
            )
        });
    }
}

impl Drop for CppReverseBrokerFixture {
    fn drop(&mut self) {
        let _ = self.daemon.start_kill();
    }
}

fn cpp_daemon_binary() -> PathBuf {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_CPP_DAEMON").map(PathBuf::from) {
        assert!(
            path.is_file(),
            "REMOTE_EXEC_CPP_DAEMON is not a file: {}",
            path.display()
        );
        return path;
    }
    let name = if cfg!(windows) {
        "remote-exec-daemon-cpp.exe"
    } else {
        "remote-exec-daemon-cpp"
    };
    let path = cpp_daemon_dir().join("build").join(name);
    assert!(
        path.is_file(),
        "C++ integration tests require a built daemon at {} or a REMOTE_EXEC_CPP_DAEMON override",
        path.display()
    );
    path
}

fn cpp_daemon_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../remote-exec-daemon-cpp")
}

fn stage_cpp_daemon_binary(source: &Path, tempdir: &Path) -> PathBuf {
    let staged_name = if cfg!(windows) {
        "remote-exec-daemon-cpp.exe"
    } else {
        "remote-exec-daemon-cpp"
    };
    let staged = tempdir.join(staged_name);
    std::fs::copy(source, &staged).unwrap();
    stage_cpp_daemon_companion(source, tempdir, "winpty-agent.exe");
    staged
}

fn stage_cpp_daemon_companion(source: &Path, tempdir: &Path, file_name: &str) {
    let Some(source_dir) = source.parent() else {
        return;
    };
    let companion = source_dir.join(file_name);
    if companion.exists() {
        std::fs::copy(&companion, tempdir.join(file_name)).unwrap();
    }
}

async fn spawn_cpp_daemon_process(command: &mut tokio::process::Command) -> tokio::process::Child {
    remote_exec_test_support::process::configure_process_group(command);
    const ETXTBSY: i32 = 26;
    for attempt in 0..5 {
        match command.spawn() {
            Ok(child) => return child,
            Err(error) if error.raw_os_error() == Some(ETXTBSY) && attempt + 1 < 5 => {
                tokio::time::sleep(Duration::from_millis(50)).await;
            }
            Err(error) => panic!("failed to spawn staged C++ daemon: {error}"),
        }
    }
    unreachable!("spawn retry loop returns or panics");
}

async fn wait_for_bound_addr_file(path: &Path, resource: &str) -> std::net::SocketAddr {
    let started = std::time::Instant::now();
    loop {
        let last = match tokio::fs::read_to_string(path).await {
            Ok(value) => match value.trim().parse() {
                Ok(addr) => return addr,
                Err(err) => format!("invalid address `{}`: {err}", value.trim()),
            },
            Err(err) => err.to_string(),
        };
        if started.elapsed() >= Duration::from_secs(5) {
            panic!(
                "{resource} did not write bound address file {}; last={last}",
                path.display()
            );
        }
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
}

async fn spawn_cpp_daemon_with_bound_addr(
    daemon_binary: &Path,
    daemon_config: &Path,
    bound_addr_file: &Path,
    config_body: String,
    wait_for_http_ready: bool,
) -> (tokio::process::Child, std::net::SocketAddr) {
    std::fs::write(daemon_config, config_body).unwrap();
    let mut daemon = tokio::process::Command::new(daemon_binary);
    daemon.arg(daemon_config);
    super::apply_quiet_test_logging(&mut daemon);
    let child = spawn_cpp_daemon_process(&mut daemon).await;
    let daemon_addr = wait_for_bound_addr_file(bound_addr_file, "C++ daemon").await;
    if wait_for_http_ready {
        wait_until_ready_mux(daemon_addr).await;
    }
    (child, daemon_addr)
}

async fn wait_until_ready_mux(addr: std::net::SocketAddr) {
    super::wait_until_ready_mux(addr, CPP_READY_TIMEOUT, CPP_READY_POLL, "real C++ daemon").await;
}

async fn wait_until_ready_mcp_http(url: &str) {
    super::wait_until_ready_mcp_http(
        url,
        CPP_READY_TIMEOUT,
        CPP_READY_POLL,
        "broker MCP HTTP endpoint",
    )
    .await;
}

fn cpp_config_path(path: &Path) -> String {
    path.display().to_string()
}
