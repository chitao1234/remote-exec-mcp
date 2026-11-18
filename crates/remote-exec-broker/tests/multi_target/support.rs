use std::path::{Path, PathBuf};
use std::time::Duration;

use remote_exec_test_support::test_helpers;
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use rmcp::{RoleClient, ServiceExt, model::CallToolRequestParams, service::RunningService};
use tempfile::TempDir;
use tokio::task::JoinHandle;

#[path = "../support/mod.rs"]
mod shared;
pub use shared::assert_stream_closed;
use shared::blocking_child_process::BlockingChildProcess;
use shared::fixture::mcp_tool_name;
use shared::tunnel_drop_proxy::TunnelDropProxy;
const BROKER_TOOL_CALL_TIMEOUT: Duration = Duration::from_secs(30);
const BROKER_CLOSE_TIMEOUT: Duration = Duration::from_secs(5);
const MULTI_TARGET_READY_TIMEOUT: Duration = Duration::from_secs(20);
const MULTI_TARGET_READY_POLL: Duration = Duration::from_millis(50);

pub struct ClusterFixture {
    pub broker: BrokerFixture,
    pub daemon_a: DaemonFixture,
    pub daemon_b: DaemonFixture,
}

pub async fn spawn_cluster() -> ClusterFixture {
    let daemon_a = DaemonFixture::spawn(DEFAULT_TEST_TARGET).await;
    let daemon_b = DaemonFixture::spawn("builder-b").await;
    let broker = BrokerFixture::spawn(&daemon_a, &daemon_b).await;

    ClusterFixture {
        broker,
        daemon_a,
        daemon_b,
    }
}

pub async fn spawn_mux_cluster() -> ClusterFixture {
    let daemon_a = DaemonFixture::spawn_mux(DEFAULT_TEST_TARGET).await;
    let daemon_b = DaemonFixture::spawn_mux("builder-b").await;
    let broker = BrokerFixture::spawn(&daemon_a, &daemon_b).await;

    ClusterFixture {
        broker,
        daemon_a,
        daemon_b,
    }
}

pub async fn spawn_mux_cluster_with_extra_config(extra_top_level: &str) -> ClusterFixture {
    let daemon_a = DaemonFixture::spawn_mux(DEFAULT_TEST_TARGET).await;
    let daemon_b = DaemonFixture::spawn_mux("builder-b").await;
    let broker =
        BrokerFixture::spawn_with_extra_config(&daemon_a, &daemon_b, extra_top_level).await;

    ClusterFixture {
        broker,
        daemon_a,
        daemon_b,
    }
}

#[allow(dead_code, reason = "Used by Unix-only outage replay test")]
pub async fn spawn_mux_cluster_with_replay_window(
    extra_top_level: &str,
    replay_window_bytes: u64,
) -> ClusterFixture {
    let daemon_a =
        DaemonFixture::spawn_mux_with_replay_window(DEFAULT_TEST_TARGET, replay_window_bytes).await;
    let daemon_b = DaemonFixture::spawn_mux("builder-b").await;
    let broker =
        BrokerFixture::spawn_with_extra_config(&daemon_a, &daemon_b, extra_top_level).await;

    ClusterFixture {
        broker,
        daemon_a,
        daemon_b,
    }
}

fn apply_quiet_test_logging(command: &mut tokio::process::Command) {
    shared::apply_quiet_test_logging(command);
}

pub fn long_running_tty_exec_input(target: &str) -> serde_json::Value {
    #[cfg(windows)]
    let cmd = "echo hello & ping -n 30 127.0.0.1 >nul";
    #[cfg(not(windows))]
    let cmd = "printf hello; read line";

    #[cfg(windows)]
    let mut arguments = serde_json::json!({
        "target": target,
        "cmd": cmd,
        "login": false,
        "tty": true,
        "yield_time_ms": 250,
    });
    #[cfg(not(windows))]
    let arguments = serde_json::json!({
        "target": target,
        "cmd": cmd,
        "login": false,
        "shell": "/bin/sh",
        "tty": true,
        "yield_time_ms": 250,
    });

    #[cfg(windows)]
    {
        arguments.as_object_mut().unwrap().insert(
            "shell".to_string(),
            serde_json::Value::String("cmd.exe".to_string()),
        );
    }

    arguments
}

pub struct BrokerFixture {
    pub _tempdir: TempDir,
    pub client: RunningService<RoleClient, DummyClientHandler>,
}

impl BrokerFixture {
    pub async fn spawn(daemon_a: &DaemonFixture, daemon_b: &DaemonFixture) -> Self {
        Self::spawn_with_extra_config(daemon_a, daemon_b, "").await
    }

    pub async fn spawn_with_extra_config(
        daemon_a: &DaemonFixture,
        daemon_b: &DaemonFixture,
        extra_top_level: &str,
    ) -> Self {
        let tempdir = tempfile::tempdir().unwrap();
        let config_path = tempdir.path().join("broker.toml");
        std::fs::write(
            &config_path,
            format!(
                "state_dir = {}\n{}\n{}\n{}\n[exec_output]\ndir = {}",
                test_helpers::toml_string(&tempdir.path().join("state").display().to_string()),
                extra_top_level,
                daemon_a.target_config_fragment(),
                daemon_b.target_config_fragment(),
                test_helpers::toml_string(
                    &tempdir.path().join("transcripts").display().to_string()
                ),
            ),
        )
        .unwrap();

        let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        command.arg(&config_path);
        apply_quiet_test_logging(&mut command);
        let client = serve_broker_child_stdio(command).await;

        Self {
            _tempdir: tempdir,
            client,
        }
    }

    pub async fn call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            !result.is_error,
            "expected successful tool call, got {}",
            result.text_output
        );
        result
    }

    /// Rotation can occur before a test has created its first session/forward.
    /// Retry only the explicit no-link error, raised before dispatch. Never
    /// replay a request that may have reached the daemon or hide a later loss.
    pub async fn call_tool_when_connected(
        &self,
        name: &str,
        arguments: serde_json::Value,
    ) -> ToolResult {
        let deadline = tokio::time::Instant::now() + MULTI_TARGET_READY_TIMEOUT;
        loop {
            let result = self.raw_call_tool(name, arguments.clone()).await;
            if !result.is_error {
                return result;
            }
            let message = result.structured_content["error"]["message"]
                .as_str()
                .unwrap_or("");
            let not_dispatched = message
                .starts_with("daemon transport error: daemon mux connection to `")
                && message.ends_with(" is reconnecting");
            assert!(
                not_dispatched && tokio::time::Instant::now() < deadline,
                "tool did not reach its connected setup state: {}",
                result.text_output
            );
            tokio::time::sleep(MULTI_TARGET_READY_POLL).await;
        }
    }

    pub async fn call_tool_error(&self, name: &str, arguments: serde_json::Value) -> String {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            result.is_error,
            "expected tool error, text={}, structured={}, raw={}",
            result.text_output,
            result.structured_content,
            serde_json::Value::Array(result.raw_content.clone())
        );
        result.text_output
    }

    pub async fn open_tcp_forward(
        &self,
        listen_side: &str,
        connect_side: &str,
        listen_endpoint: &str,
        connect_endpoint: &str,
    ) -> ToolResult {
        self.call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "open",
                "listen_side": listen_side,
                "connect_side": connect_side,
                "forwards": [{
                    "listen_endpoint": listen_endpoint,
                    "connect_endpoint": connect_endpoint,
                    "protocol": "tcp"
                }]
            }),
        )
        .await
    }

    pub async fn open_udp_forward(
        &self,
        listen_side: &str,
        connect_side: &str,
        listen_endpoint: &str,
        connect_endpoint: &str,
    ) -> ToolResult {
        self.call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "open",
                "listen_side": listen_side,
                "connect_side": connect_side,
                "forwards": [{
                    "listen_endpoint": listen_endpoint,
                    "connect_endpoint": connect_endpoint,
                    "protocol": "udp"
                }]
            }),
        )
        .await
    }

    pub async fn stop(&mut self) {
        let closed = self
            .client
            .close_with_timeout(BROKER_CLOSE_TIMEOUT)
            .await
            .unwrap();
        assert!(
            closed.is_some(),
            "broker MCP child did not close within {BROKER_CLOSE_TIMEOUT:?}"
        );
    }

    pub async fn restart(&mut self) {
        self.stop().await;
        let config_path = self._tempdir.path().join("broker.toml");
        let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        command.arg(&config_path);
        apply_quiet_test_logging(&mut command);
        self.client = serve_broker_child_stdio(command).await;
    }

    pub async fn raw_call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let mcp_name = mcp_tool_name(name);
        let params = CallToolRequestParams::new(mcp_name)
            .with_arguments(arguments.as_object().unwrap().clone());
        let result = tokio::time::timeout(BROKER_TOOL_CALL_TIMEOUT, self.client.call_tool(params))
            .await
            .unwrap_or_else(|_| {
                panic!(
                    "tool call `{name}` timed out after {BROKER_TOOL_CALL_TIMEOUT:?}; arguments={arguments}"
                )
            })
            .unwrap_or_else(|err| panic!("tool call `{name}` failed: {err}; arguments={arguments}"));

        ToolResult::from_call_tool_result(result)
    }
}

async fn serve_broker_child_stdio(
    command: tokio::process::Command,
) -> RunningService<RoleClient, DummyClientHandler> {
    let transport = BlockingChildProcess::spawn(command).unwrap();
    DummyClientHandler.serve(transport).await.unwrap()
}

pub struct HttpBrokerFixture {
    _tempdir: TempDir,
    pub url: String,
    child: tokio::process::Child,
}

impl HttpBrokerFixture {
    pub async fn spawn(daemon_a: &DaemonFixture, daemon_b: &DaemonFixture) -> Self {
        let tempdir = tempfile::tempdir().unwrap();
        let config_path = tempdir.path().join("broker-http.toml");
        std::fs::write(
            &config_path,
            format!(
                "state_dir = {}\n{}\n{}\n[exec_output]\ndir = {}\n[mcp]\ntransport = \"streamable_http\"\nlisten = {}\npath = \"/mcp\"\n",
                test_helpers::toml_string(&tempdir.path().join("state").display().to_string()),
                daemon_a.target_config_fragment(),
                daemon_b.target_config_fragment(),
                test_helpers::toml_string(&tempdir.path().join("transcripts").display().to_string()),
                test_helpers::toml_string("127.0.0.1:0"),
            ),
        )
        .unwrap();

        let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        command.arg(&config_path);
        apply_quiet_test_logging(&mut command);
        shared::streamable_http_child::configure_streamable_http_broker_child(&mut command);
        command.kill_on_drop(true);
        let mut child = command.spawn().unwrap();
        let broker_addr = shared::streamable_http_child::wait_for_streamable_http_bound_addr(
            &mut child,
            "multi-target broker",
        )
        .await;
        let url = format!("http://{broker_addr}/mcp");
        wait_until_ready_mcp_http(&url).await;

        Self {
            _tempdir: tempdir,
            url,
            child,
        }
    }

    pub async fn kill(&mut self) {
        let _ = self.child.start_kill();
        let _ = self.child.wait().await;
    }
}

impl Drop for HttpBrokerFixture {
    fn drop(&mut self) {
        let _ = self.child.start_kill();
    }
}

pub use shared::fixture::{DummyClientHandler, ToolResult};

pub struct DaemonFixture {
    _tempdir: TempDir,
    pub target: String,
    pub addr: std::net::SocketAddr,
    backend_addr: std::net::SocketAddr,
    pub workdir: PathBuf,
    mux: bool,
    replay_window_bytes: Option<u64>,
    disconnect_ttl_seconds: Option<u64>,
    session_limits: Option<(usize, usize)>,
    proxy: TunnelDropProxy,
    shutdown: Option<tokio::sync::oneshot::Sender<()>>,
    handle: Option<JoinHandle<anyhow::Result<()>>>,
}

impl DaemonFixture {
    pub async fn spawn(target: &str) -> Self {
        Self::spawn_with_mux(target, true).await
    }

    pub async fn spawn_mux(target: &str) -> Self {
        Self::spawn_with_mux(target, true).await
    }

    #[allow(dead_code, reason = "Used by Unix-only outage replay test")]
    pub async fn spawn_mux_with_replay_window(target: &str, window_bytes: u64) -> Self {
        Self::spawn_with_options(target, true, Some(window_bytes), None, None).await
    }

    async fn spawn_with_mux(target: &str, mux: bool) -> Self {
        Self::spawn_with_options(target, mux, None, None, None).await
    }

    pub async fn spawn_with_disconnect_ttl(target: &str, ttl_seconds: u64) -> Self {
        Self::spawn_with_options(target, true, None, Some(ttl_seconds), None).await
    }

    #[cfg(unix)]
    pub async fn spawn_with_session_limits(target: &str, global: usize, owner: usize) -> Self {
        Self::spawn_with_options(target, true, None, None, Some((global, owner))).await
    }

    async fn spawn_with_options(
        target: &str,
        mux: bool,
        replay_window_bytes: Option<u64>,
        disconnect_ttl_seconds: Option<u64>,
        session_limits: Option<(usize, usize)>,
    ) -> Self {
        let tempdir = tempfile::tempdir().unwrap();
        let backend_listener =
            bind_reusable_daemon_test_listener("127.0.0.1:0".parse().unwrap()).unwrap();
        let backend_addr = backend_listener.local_addr().unwrap();
        let workdir = tempdir.path().join("workdir");
        std::fs::create_dir_all(&workdir).unwrap();
        let proxy = TunnelDropProxy::spawn(
            backend_addr,
            shared::tunnel_drop_proxy::TunnelDropProxyOptions {
                panic_context: "multi-target tunnel-drop proxy",
            },
        )
        .await;
        let addr = proxy.listen_addr;

        let mut fixture = Self {
            _tempdir: tempdir,
            target: target.to_string(),
            addr,
            backend_addr,
            workdir,
            mux,
            replay_window_bytes,
            disconnect_ttl_seconds,
            session_limits,
            proxy,
            shutdown: None,
            handle: None,
        };
        fixture.start_on_listener(backend_listener).await;
        fixture
    }

    pub async fn restart(&mut self) {
        self.stop().await;
        self.start().await;
    }

    pub async fn target_info(&self) -> remote_exec_proto::rpc::TargetInfoResponse {
        use remote_exec_mux::{read_welcome, start_client, write_hello};
        let stream = tokio::net::TcpStream::connect(self.addr).await.unwrap();
        let (client, _inbound, _state) = start_client(Box::new(stream), yamux::Config::default());
        let mut control = client.open_stream().await.unwrap();
        write_hello(
            &mut control,
            &remote_exec_proto::wire_contract::Hello {
                min_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
                max_minor: remote_exec_proto::generated::contract::MAX_PROTOCOL_MINOR,
                broker_id: "daemon-test".to_string(),
            },
        )
        .await
        .unwrap();
        let welcome = read_welcome(&mut control).await.unwrap();
        client.close();
        client.wait_closed().await;
        welcome.metadata
    }

    pub fn transcript_dir(&self) -> PathBuf {
        self.workdir
            .parent()
            .unwrap_or(&self.workdir)
            .join("transcripts")
    }

    #[allow(dead_code, reason = "Used by Unix-only outage replay test")]
    pub fn stop_proxy(&mut self) {
        self.proxy.stop();
    }

    #[allow(dead_code, reason = "Used by Unix-only outage replay test")]
    pub async fn start_proxy(&mut self) {
        for _ in 0..100 {
            if let Ok(proxy) = TunnelDropProxy::try_spawn_on(
                self.addr,
                self.backend_addr,
                shared::tunnel_drop_proxy::TunnelDropProxyOptions {
                    panic_context: "multi-target tunnel-drop proxy",
                },
            )
            .await
            {
                self.proxy = proxy;
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
        }
        panic!("could not restart tunnel drop proxy");
    }

    pub async fn drop_connections(&self) {
        self.proxy.drop_connections().await;
        self.proxy.assert_no_task_panics().await;
    }

    pub fn target_config_fragment(&self) -> String {
        format!(
            r#"[targets.{target}]
base_url = {base_url}
allow_insecure_http = true
mux = {mux}
expected_daemon_name = {expected_daemon_name}
"#,
            target = self.target,
            base_url = test_helpers::toml_string(&format!("http://{}", self.addr)),
            mux = self.mux,
            expected_daemon_name = test_helpers::toml_string(&self.target),
        )
    }

    fn daemon_config(&self) -> remote_exec_daemon::config::DaemonConfig {
        remote_exec_daemon::config::DaemonConfig {
            target: self.target.clone(),
            daemon_id: Some(self.target.clone()),
            state_dir: Some(
                self.workdir
                    .parent()
                    .unwrap_or(&self.workdir)
                    .join("daemon-state"),
            ),
            allowed_brokers: None,
            expected_broker_id: None,
            max_sessions_per_broker: self.session_limits.map_or(64, |(_, owner)| owner),
            max_connections: 256,
            max_forward_streams_per_broker: 256,
            max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
            listen: self.backend_addr,
            connection_mode: remote_exec_daemon::config::DaemonConnectionMode::Listen,
            reverse: None,
            default_workdir: self.workdir.clone(),
            windows_posix_root: None,
            transport: remote_exec_daemon::config::DaemonTransport::Http,
            sandbox: None,
            enable_transfer_compression: true,
            transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
            max_open_sessions: self.session_limits.map_or(
                remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
                |(global, _)| global,
            ),
            allow_exec: true,
            allow_apply_patch: true,
            allow_login_shell: true,
            pty: remote_exec_daemon::config::PtyMode::Auto,
            default_shell: None,
            yield_time: remote_exec_daemon::config::YieldTimeConfig::default(),
            exec_replay: remote_exec_host::ExecReplayConfig {
                dir: self
                    .workdir
                    .parent()
                    .unwrap_or(&self.workdir)
                    .join("exec-replay"),
                window_bytes: self
                    .replay_window_bytes
                    .unwrap_or(remote_exec_host::config::DEFAULT_EXEC_REPLAY_WINDOW_BYTES),
                ..Default::default()
            },
            exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                dir: self
                    .workdir
                    .parent()
                    .unwrap_or(&self.workdir)
                    .join("transcripts"),
                ..Default::default()
            },
            port_forward_limits: remote_exec_daemon::config::HostPortForwardLimits::default(),
            request_timeout_ms: remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
            liveness: Default::default(),
            broker_disconnect_ttl_seconds: self.disconnect_ttl_seconds.unwrap_or(3600),
            experimental_apply_patch_target_encoding_autodetect: false,
            process_environment: remote_exec_daemon::config::ProcessEnvironment::capture_current(),
            tls: None,
        }
    }

    async fn start_on_listener(&mut self, listener: tokio::net::TcpListener) {
        let config = self.daemon_config();
        let (shutdown_tx, shutdown_rx) = tokio::sync::oneshot::channel();
        self.shutdown = Some(shutdown_tx);
        self.handle = Some(tokio::spawn(
            remote_exec_daemon::test_support::run_until_on_listener(config, listener, async move {
                let _ = shutdown_rx.await;
            }),
        ));
        shared::wait_until_ready_mux(
            self.addr,
            MULTI_TARGET_READY_TIMEOUT,
            MULTI_TARGET_READY_POLL,
            "daemon mux endpoint",
        )
        .await;
    }

    async fn start(&mut self) {
        let listener = bind_reusable_daemon_test_listener("127.0.0.1:0".parse().unwrap())
            .expect("bind daemon backend listener");
        self.backend_addr = listener
            .local_addr()
            .expect("read daemon backend listener addr");
        self.proxy.set_daemon_addr(self.backend_addr).await;
        self.start_on_listener(listener).await;
    }

    async fn stop(&mut self) {
        if let Some(shutdown) = self.shutdown.take() {
            let _ = shutdown.send(());
        }
        if let Some(handle) = self.handle.take() {
            let _ = handle.await;
        }
    }
}

impl Drop for DaemonFixture {
    fn drop(&mut self) {
        if let Some(shutdown) = self.shutdown.take() {
            let _ = shutdown.send(());
        }
        if let Some(handle) = self.handle.take() {
            handle.abort();
        }
        self.proxy.stop();
    }
}

pub async fn write_png(path: &Path, width: u32, height: u32) {
    let image = image::DynamicImage::new_rgba8(width, height);
    image.save(path).unwrap();
}

pub use shared::{spawn_tcp_echo, spawn_udp_echo};

async fn wait_until_ready_mcp_http(url: &str) {
    shared::wait_until_ready_mcp_http(
        url,
        MULTI_TARGET_READY_TIMEOUT,
        MULTI_TARGET_READY_POLL,
        "streamable HTTP broker",
    )
    .await;
}

fn bind_reusable_daemon_test_listener(
    addr: std::net::SocketAddr,
) -> std::io::Result<tokio::net::TcpListener> {
    let socket = if addr.is_ipv4() {
        tokio::net::TcpSocket::new_v4()?
    } else {
        tokio::net::TcpSocket::new_v6()?
    };
    socket.set_reuseaddr(true)?;
    socket.bind(addr)?;
    socket.listen(1024)
}

pub use shared::wait_for_daemon_listener_rebind;

#[cfg(test)]
mod tests {
    use std::path::PathBuf;
    use std::sync::Arc;

    use tokio::sync::Mutex;

    use super::DEFAULT_TEST_TARGET;
    use super::{DaemonFixture, TunnelDropProxy};

    #[test]
    fn target_config_fragment_renders_insecure_http_target() {
        let fixture = DaemonFixture {
            _tempdir: tempfile::tempdir().unwrap(),
            target: DEFAULT_TEST_TARGET.to_string(),
            addr: "127.0.0.1:9443".parse().unwrap(),
            backend_addr: "127.0.0.1:9444".parse().unwrap(),
            workdir: PathBuf::from("/tmp/workdir"),
            mux: false,
            replay_window_bytes: None,
            disconnect_ttl_seconds: None,
            session_limits: None,
            proxy: TunnelDropProxy {
                listen_addr: "127.0.0.1:9443".parse().unwrap(),
                daemon_addr: Arc::new(Mutex::new("127.0.0.1:9444".parse().unwrap())),
                active_connections: Arc::new(Mutex::new(Vec::new())),
                background_tasks: Arc::new(Mutex::new(Vec::new())),
                shutdown: None,
                handle: None,
            },
            shutdown: None,
            handle: None,
        };

        let parsed = fixture
            .target_config_fragment()
            .parse::<toml::Table>()
            .expect("config fragment should parse as TOML");

        assert_eq!(
            parsed["targets"][DEFAULT_TEST_TARGET]["base_url"].as_str(),
            Some("http://127.0.0.1:9443")
        );
        assert_eq!(
            parsed["targets"][DEFAULT_TEST_TARGET]["allow_insecure_http"].as_bool(),
            Some(true)
        );
    }
}
