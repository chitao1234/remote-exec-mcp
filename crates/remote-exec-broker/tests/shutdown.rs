#![cfg(unix)]

#[path = "support/mod.rs"]
mod support;

use std::process::Stdio;
use std::time::Duration;

use serde_json::{Value, json};
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader, Lines};
use tokio::process::{Child, ChildStderr, ChildStdin, ChildStdout, Command};

const TIMEOUT: Duration = Duration::from_secs(10);

struct StdioBroker {
    _config: support::spawners::BrokerConfigFixture,
    child: Child,
    stdin: Option<ChildStdin>,
    stdout: Lines<BufReader<ChildStdout>>,
    stderr: Lines<BufReader<ChildStderr>>,
}

impl StdioBroker {
    async fn spawn() -> Self {
        let config = support::spawners::spawn_broker_config_local_only().await;
        Self::spawn_with_config(config).await
    }

    async fn spawn_with_config(config: support::spawners::BrokerConfigFixture) -> Self {
        let mut child = Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"))
            .arg(&config.config_path)
            .env("REMOTE_EXEC_LOG", "warn,remote_exec_broker=info")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true)
            .spawn()
            .unwrap();
        let stdin = child.stdin.take();
        let stdout = BufReader::new(child.stdout.take().unwrap()).lines();
        let stderr = BufReader::new(child.stderr.take().unwrap()).lines();
        let mut broker = Self {
            _config: config,
            child,
            stdin,
            stdout,
            stderr,
        };
        broker
            .wait_for_log("starting broker MCP stdio service")
            .await;
        broker
    }

    async fn wait_for_log(&mut self, expected: &str) {
        tokio::time::timeout(TIMEOUT, async {
            while let Some(line) = self.stderr.next_line().await.unwrap() {
                if line.contains(expected) {
                    return;
                }
            }
            panic!("broker exited before logging {expected}");
        })
        .await
        .expect("broker lifecycle log");
    }

    async fn send(&mut self, message: Value) {
        let mut bytes = serde_json::to_vec(&message).unwrap();
        bytes.push(b'\n');
        self.stdin
            .as_mut()
            .unwrap()
            .write_all(&bytes)
            .await
            .unwrap();
    }

    async fn request(&mut self, id: u64, method: &str, params: Value) -> Value {
        self.send(json!({"jsonrpc":"2.0", "id":id, "method":method, "params":params}))
            .await;
        self.response(id).await
    }

    async fn response(&mut self, id: u64) -> Value {
        tokio::time::timeout(TIMEOUT, async {
            loop {
                let line = self
                    .stdout
                    .next_line()
                    .await
                    .unwrap()
                    .expect("MCP response");
                let message: Value = serde_json::from_str(&line).unwrap();
                if message["id"] == id {
                    assert!(message.get("error").is_none(), "{message}");
                    return message["result"].clone();
                }
            }
        })
        .await
        .expect("MCP request completed")
    }

    async fn initialize(&mut self) {
        self.request(
            1,
            "initialize",
            json!({
                "protocolVersion":"2025-11-25", "capabilities":{},
                "clientInfo":{"name":"shutdown-test", "version":"1.0"},
            }),
        )
        .await;
        self.send(json!({"jsonrpc":"2.0", "method":"notifications/initialized"}))
            .await;
    }

    async fn assert_clean_exit(&mut self) {
        let status = tokio::time::timeout(TIMEOUT, self.child.wait())
            .await
            .expect("broker must exit even with stdin still open")
            .unwrap();
        let mut logs = String::new();
        while let Some(line) = self.stderr.next_line().await.unwrap() {
            logs.push_str(&line);
            logs.push('\n');
        }
        assert!(status.success(), "broker failed: {status}\n{logs}");
        assert!(logs.contains("broker MCP stdio service stopped"), "{logs}");
    }
}

async fn signal(child: &Child, name: &str) {
    assert!(
        Command::new("kill")
            .arg(format!("-{name}"))
            .arg(child.id().unwrap().to_string())
            .status()
            .await
            .unwrap()
            .success()
    );
}

#[tokio::test]
async fn stdio_eof_before_initialize_is_a_normal_exit() {
    let mut broker = StdioBroker::spawn().await;
    broker.stdin.take();
    broker.assert_clean_exit().await;
}

#[tokio::test]
async fn stdio_shutdown_cancels_a_pending_first_target_connection() {
    for initialize in [false, true] {
        let (addr, daemon) = support::stub_daemon::spawn_named_plain_mux_stub_daemon("slow").await;
        daemon.block_handshake(true);
        let config =
            support::spawners::spawn_broker_config_local_with_targets(&[("slow", addr)]).await;
        let mut broker = StdioBroker::spawn_with_config(config).await;
        tokio::time::timeout(TIMEOUT, daemon.wait_for_handshakes(1))
            .await
            .expect("initial target handshake started");
        if initialize {
            broker.initialize().await;
        }
        broker.stdin.take();
        broker.assert_clean_exit().await;
        tokio::time::timeout(TIMEOUT, daemon.wait_for_closed_handshakes(1))
            .await
            .expect("shutdown must close the pending target connection");
        assert_eq!(daemon.handshake_counts(), (1, 1));
    }
}

#[tokio::test]
async fn stdio_signal_interrupts_partial_initialize_with_stdin_still_open() {
    for name in ["INT", "TERM"] {
        let mut broker = StdioBroker::spawn().await;
        broker
            .stdin
            .as_mut()
            .unwrap()
            .write_all(b"{\"jsonrpc\":")
            .await
            .unwrap();
        signal(&broker.child, name).await;
        broker.assert_clean_exit().await;
    }
}

#[tokio::test]
async fn stdio_shutdown_closes_live_forward_connections() {
    for shutdown in ["EOF", "INT", "TERM"] {
        let mut broker = StdioBroker::spawn().await;
        broker.initialize().await;
        let echo = support::spawn_tcp_echo().await;
        let result = broker.request(2, "tools/call", json!({
            "name":"remote_forward_ports", "arguments": {
                "action":"open", "listen_side":"local", "connect_side":"local",
                "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":echo.to_string(), "protocol":"tcp"}],
            },
        })).await;
        assert_ne!(result["isError"], true, "{result}");
        let endpoint = result["structuredContent"]["forwards"][0]["listen_endpoint"]
            .as_str()
            .unwrap();
        let mut stream = tokio::net::TcpStream::connect(endpoint).await.unwrap();
        stream.write_all(b"ready").await.unwrap();
        let mut bytes = [0; 5];
        tokio::time::timeout(TIMEOUT, stream.read_exact(&mut bytes))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&bytes, b"ready");
        if shutdown == "EOF" {
            broker.stdin.take();
        } else {
            signal(&broker.child, shutdown).await;
        }
        broker.assert_clean_exit().await;
        let read = tokio::time::timeout(TIMEOUT, stream.read(&mut bytes))
            .await
            .unwrap();
        support::assert_stream_closed(read, "forward on broker shutdown");
        assert!(
            tokio::net::TcpListener::bind(endpoint).await.is_ok(),
            "listener must be released"
        );
    }
}

#[tokio::test]
async fn stdio_signal_exits_when_the_client_stops_reading_stdout() {
    let mut broker = StdioBroker::spawn().await;
    broker.initialize().await;
    // The schema responses together exceed the pipe's capacity. Receive one
    // response to establish that dispatch/write has started, then leave stdout
    // and stdin open without consuming any more output during shutdown.
    for id in 2..34 {
        broker
            .send(json!({"jsonrpc":"2.0", "id":id, "method":"tools/list", "params":{}}))
            .await;
    }
    let line = tokio::time::timeout(TIMEOUT, broker.stdout.next_line())
        .await
        .unwrap()
        .unwrap()
        .expect("first schema response");
    let response: Value = serde_json::from_str(&line).unwrap();
    assert!(!response["result"]["tools"].as_array().unwrap().is_empty());
    signal(&broker.child, "TERM").await;
    broker.assert_clean_exit().await;
}

#[tokio::test]
async fn stdio_eof_delivers_all_pending_responses_before_exit() {
    let mut broker = StdioBroker::spawn().await;
    broker.initialize().await;
    for id in 2..34 {
        broker
            .send(json!({"jsonrpc":"2.0", "id":id, "method":"tools/list", "params":{}}))
            .await;
    }
    broker.stdin.take();
    let mut ids = std::collections::BTreeSet::new();
    tokio::time::timeout(TIMEOUT, async {
        while let Some(line) = broker.stdout.next_line().await.unwrap() {
            let response: Value = serde_json::from_str(&line).unwrap();
            assert!(response.get("error").is_none(), "{response}");
            assert!(!response["result"]["tools"].as_array().unwrap().is_empty());
            ids.insert(response["id"].as_u64().unwrap());
        }
    })
    .await
    .expect("EOF must drain pending schema responses");
    assert_eq!(ids, (2..34).collect());
    broker.assert_clean_exit().await;
}

#[tokio::test]
async fn http_shutdown_ends_an_active_mcp_session() {
    let config = support::spawners::spawn_broker_config_local_only().await;
    let mut file = std::fs::OpenOptions::new()
        .append(true)
        .open(&config.config_path)
        .unwrap();
    std::io::Write::write_all(
        &mut file,
        b"\n[mcp]\ntransport = \"streamable_http\"\nlisten = \"127.0.0.1:0\"\npath = \"/mcp\"\n",
    )
    .unwrap();
    let mut command = Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
    command.arg(&config.config_path).kill_on_drop(true);
    support::streamable_http_child::configure_streamable_http_broker_child(&mut command);
    let mut child = command.spawn().unwrap();
    let addr = support::streamable_http_child::wait_for_streamable_http_bound_addr(
        &mut child,
        "shutdown broker",
    )
    .await;
    let client = remote_exec_broker::RemoteExecClient::connect(
        remote_exec_broker::Connection::StreamableHttp {
            url: format!("http://{addr}/mcp"),
        },
    )
    .await
    .unwrap();
    let targets = client.call_tool("list_targets", &json!({})).await.unwrap();
    assert!(!targets.is_error);
    signal(&child, "TERM").await;
    let status = tokio::time::timeout(TIMEOUT, child.wait())
        .await
        .expect("HTTP shutdown must end active MCP sessions")
        .unwrap();
    assert!(status.success(), "{status}");
    assert!(tokio::net::TcpListener::bind(addr).await.is_ok());
    drop(client);
}
