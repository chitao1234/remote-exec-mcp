#[path = "multi_target/support.rs"]
mod support;

use std::time::Duration;

use remote_exec_broker::{Connection, RemoteExecClient};
use remote_exec_proto::public::{ForwardPortProtocol, ForwardPortSpec, ForwardPortsInput};
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
#[cfg(unix)]
use std::os::unix::fs::PermissionsExt;
use tokio::io::{AsyncReadExt, AsyncWriteExt};

#[cfg(unix)]
const PIPE_MODE_SHELL: &str = "/bin/sh";
#[cfg(windows)]
const PIPE_MODE_SHELL: &str = "cmd.exe";

#[cfg(unix)]
const PIPE_MODE_OUTPUT_CMD: &str =
    "printf 'marker\\n'; printf 'external\\n' | cat; printf 'done\\n'";
#[cfg(windows)]
const PIPE_MODE_OUTPUT_CMD: &str = r#"echo marker&echo external|findstr .&echo done"#;

#[tokio::test]
async fn sessions_are_isolated_per_target() {
    let cluster = support::spawn_cluster().await;

    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            support::long_running_tty_exec_input(DEFAULT_TEST_TARGET),
        )
        .await;

    let session_id = started.structured_content["session_id"].as_str().unwrap();
    let polled = cluster
        .broker
        .call_tool(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "target": DEFAULT_TEST_TARGET,
                "chars": "",
                "yield_time_ms": 250
            }),
        )
        .await;
    assert_eq!(polled.structured_content["target"], DEFAULT_TEST_TARGET);

    let mismatch = cluster
        .broker
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "target": "builder-b",
                "chars": ""
            }),
        )
        .await;
    assert!(mismatch.contains("does not belong"), "mismatch: {mismatch}");
}

#[tokio::test]
async fn patch_and_image_calls_only_touch_the_selected_target() {
    let cluster = support::spawn_cluster().await;
    support::write_png(&cluster.daemon_b.workdir.join("builder-b.png"), 12, 8).await;

    cluster
        .broker
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: marker.txt\n+builder-a\n*** End Patch\n"
            }),
        )
        .await;

    let image = cluster
        .broker
        .call_tool(
            "view_image",
            serde_json::json!({
                "target": "builder-b",
                "path": "builder-b.png",
                "detail": "original"
            }),
        )
        .await;

    assert!(cluster.daemon_a.workdir.join("marker.txt").exists());
    assert!(!cluster.daemon_b.workdir.join("marker.txt").exists());
    assert_eq!(image.structured_content["target"], "builder-b");
    assert_eq!(image.raw_content[0]["type"], "input_image");

    let wrong_target = cluster
        .broker
        .call_tool_error(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "path": "builder-b.png",
                "detail": "original"
            }),
        )
        .await;
    assert!(
        wrong_target.contains("No such file")
            || wrong_target.contains("os error 2")
            || wrong_target.contains("internal_error"),
        "wrong target error: {wrong_target}"
    );
}

#[tokio::test]
async fn sessions_are_invalidated_after_daemon_restart() {
    let mut cluster = support::spawn_cluster().await;
    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            support::long_running_tty_exec_input(DEFAULT_TEST_TARGET),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .unwrap()
        .to_string();

    cluster.daemon_a.restart().await;

    let invalidated = cluster
        .broker
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": session_id,
                "target": DEFAULT_TEST_TARGET,
                "chars": "",
                "yield_time_ms": 5000
            }),
        )
        .await;
    support::assert_correlated_tool_error(
        &invalidated,
        "write_stdin",
        Some(DEFAULT_TEST_TARGET),
        &format!("write_stdin failed: Unknown process id {session_id}"),
    );

    let unknown = cluster
        .broker
        .call_tool_error(
            "write_stdin",
            serde_json::json!({
                "session_id": started.structured_content["session_id"],
                "target": DEFAULT_TEST_TARGET,
                "chars": ""
            }),
        )
        .await;
    support::assert_correlated_tool_error(
        &unknown,
        "write_stdin",
        Some(DEFAULT_TEST_TARGET),
        &format!("write_stdin failed: Unknown process id {session_id}"),
    );
}

#[tokio::test]
async fn forward_ports_reports_daemon_listen_port_conflicts_cleanly() {
    let cluster = support::spawn_cluster().await;
    let occupied = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let occupied_addr = occupied.local_addr().unwrap();

    let error = cluster
        .broker
        .call_tool_error(
            "forward_ports",
            serde_json::json!({
                "action": "open",
                "listen_side": DEFAULT_TEST_TARGET,
                "connect_side": "local",
                "forwards": [{
                    "listen_endpoint": occupied_addr.to_string(),
                    "connect_endpoint": "127.0.0.1:9",
                    "protocol": "tcp"
                }]
            }),
        )
        .await;

    assert!(
        error.contains("opening tcp listener on `builder-a`")
            && error.contains(&occupied_addr.to_string()),
        "expected clean bind failure, got: {error}"
    );
}

#[tokio::test]
async fn forward_ports_relays_remote_udp_datagrams_from_two_peers_full_duplex() {
    let cluster = support::spawn_cluster().await;
    let echo_addr = support::spawn_udp_echo().await;

    let open = cluster
        .broker
        .open_udp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    let client_a = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let client_b = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    client_a
        .send_to(b"remote-udp-a", &listen_endpoint)
        .await
        .unwrap();
    client_b
        .send_to(b"remote-udp-b", &listen_endpoint)
        .await
        .unwrap();

    let mut buf = [0u8; 64];
    let read_a = tokio::time::timeout(Duration::from_secs(2), client_a.recv_from(&mut buf))
        .await
        .expect("client a should receive udp reply")
        .unwrap()
        .0;
    assert_eq!(&buf[..read_a], b"remote-udp-a");
    let read_b = tokio::time::timeout(Duration::from_secs(2), client_b.recv_from(&mut buf))
        .await
        .expect("client b should receive udp reply")
        .unwrap()
        .0;
    assert_eq!(&buf[..read_b], b"remote-udp-b");

    let closed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [forward_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn forward_ports_reconnect_after_live_tunnel_drop_and_accept_new_tcp_connections() {
    let cluster = support::spawn_cluster().await;
    let echo_addr = support::spawn_tcp_echo().await;

    let open = cluster
        .broker
        .open_tcp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    cluster.daemon_a.drop_port_tunnels().await;

    let forward = support::wait_for_forward_ready_after_reconnect(
        &cluster.broker,
        &forward_id,
        Duration::from_secs(5),
    )
    .await;
    assert_eq!(forward["status"], "open");
    assert_eq!(forward["phase"], "ready");

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"after").await.unwrap();
    let mut echoed = [0u8; 5];
    stream.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"after");
}

#[tokio::test]
async fn forward_ports_reconnect_after_connect_side_tunnel_drop_and_accept_new_tcp_connections() {
    let cluster = support::spawn_cluster().await;
    let echo_addr = support::spawn_tcp_echo().await;

    let open = cluster
        .broker
        .open_tcp_forward(
            "local",
            DEFAULT_TEST_TARGET,
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    let mut active = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    active.write_all(b"before").await.unwrap();
    let mut echoed_before = [0u8; 6];
    active.read_exact(&mut echoed_before).await.unwrap();
    assert_eq!(&echoed_before, b"before");

    cluster.daemon_a.drop_port_tunnels().await;

    let read_after_drop = tokio::time::timeout(Duration::from_secs(5), async {
        let mut buf = [0u8; 1];
        active.read(&mut buf).await
    })
    .await
    .expect("active tcp stream should close when connect-side tunnel drops");
    support::assert_stream_closed(read_after_drop, "active tcp stream");

    let forward = support::wait_for_forward_ready_after_reconnect(
        &cluster.broker,
        &forward_id,
        Duration::from_secs(5),
    )
    .await;
    assert_eq!(forward["status"], "open");
    assert_eq!(forward["phase"], "ready");
    assert!(forward["dropped_tcp_streams"].as_u64().unwrap_or_default() >= 1);

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"after").await.unwrap();
    stream.shutdown().await.unwrap();
    let mut echoed = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), stream.read_to_end(&mut echoed))
        .await
        .expect("future tcp connection should succeed after connect-side reconnect")
        .unwrap();
    assert_eq!(echoed, b"after");

    let mut later = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    later.write_all(b"later").await.unwrap();
    later.shutdown().await.unwrap();
    let mut echoed_later = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), later.read_to_end(&mut echoed_later))
        .await
        .expect("forward should stay usable after connect-side reconnect settles")
        .unwrap();
    assert_eq!(echoed_later, b"later");

    let closed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [forward_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn terminal_port_tunnel_corruption_releases_remote_listener_without_waiting_for_resume_timeout()
 {
    let cluster = support::spawn_cluster().await;
    let echo_addr = support::spawn_tcp_echo().await;

    let open = cluster
        .broker
        .open_tcp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let listen_endpoint = open.listen_endpoint();

    cluster.daemon_a.corrupt_port_tunnels().await;

    support::wait_for_daemon_listener_rebind(&listen_endpoint, Duration::from_secs(2)).await;
}

#[tokio::test]
async fn forward_ports_reconnect_after_live_tunnel_drop_and_relays_future_udp_datagrams() {
    let cluster = support::spawn_cluster().await;
    let udp_echo = support::spawn_udp_echo().await;

    let open = cluster
        .broker
        .open_udp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            "127.0.0.1:0",
            &udp_echo.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    cluster.daemon_a.drop_port_tunnels().await;

    let forward = support::wait_for_forward_ready_after_reconnect(
        &cluster.broker,
        &forward_id,
        Duration::from_secs(5),
    )
    .await;
    assert_eq!(forward["status"], "open");
    assert_eq!(forward["phase"], "ready");

    let sender = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    sender.send_to(b"after", &listen_endpoint).await.unwrap();

    let mut buf = [0u8; 16];
    let (read, _) = tokio::time::timeout(Duration::from_secs(5), sender.recv_from(&mut buf))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&buf[..read], b"after");
}

#[tokio::test]
async fn forward_ports_reconnect_after_connect_side_tunnel_drop_and_relays_future_udp_datagrams() {
    let cluster = support::spawn_cluster().await;
    let udp_echo = support::spawn_udp_echo().await;

    let open = cluster
        .broker
        .open_udp_forward(
            "local",
            DEFAULT_TEST_TARGET,
            "127.0.0.1:0",
            &udp_echo.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    let sender = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    sender.send_to(b"before", &listen_endpoint).await.unwrap();
    let mut buf = [0u8; 32];
    let (read_before, _) = tokio::time::timeout(Duration::from_secs(5), sender.recv_from(&mut buf))
        .await
        .expect("initial udp datagram should establish a peer connector")
        .unwrap();
    assert_eq!(&buf[..read_before], b"before");

    cluster.daemon_a.drop_port_tunnels().await;

    sender.send_to(b"trigger", &listen_endpoint).await.unwrap();
    let _ = tokio::time::timeout(Duration::from_millis(250), sender.recv_from(&mut buf)).await;

    let forward = support::wait_for_forward_ready_after_reconnect(
        &cluster.broker,
        &forward_id,
        Duration::from_secs(5),
    )
    .await;
    assert_eq!(forward["status"], "open");
    assert_eq!(forward["phase"], "ready");
    assert!(
        forward["dropped_udp_datagrams"]
            .as_u64()
            .unwrap_or_default()
            >= 1
    );

    sender.send_to(b"after", &listen_endpoint).await.unwrap();
    let (read, _) = tokio::time::timeout(Duration::from_secs(5), sender.recv_from(&mut buf))
        .await
        .expect("future udp datagram should relay after connect-side reconnect")
        .unwrap();
    assert_eq!(&buf[..read], b"after");

    sender.send_to(b"later", &listen_endpoint).await.unwrap();
    let (read_later, _) = tokio::time::timeout(Duration::from_secs(5), sender.recv_from(&mut buf))
        .await
        .expect("udp forward should stay usable after connect-side reconnect settles")
        .unwrap();
    assert_eq!(&buf[..read_later], b"later");

    let closed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [forward_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn forward_ports_release_remote_listeners_when_broker_stops() {
    let mut cluster = support::spawn_cluster().await;

    let open = cluster
        .broker
        .open_tcp_forward(DEFAULT_TEST_TARGET, "local", "127.0.0.1:0", "127.0.0.1:9")
        .await;
    let listen_endpoint = open.listen_endpoint();
    assert_ne!(listen_endpoint, "127.0.0.1:0");

    cluster.broker.stop().await;

    support::wait_for_daemon_listener_rebind(&listen_endpoint, Duration::from_secs(10)).await;
}

#[tokio::test]
async fn forward_ports_release_remote_listeners_after_broker_crash() {
    let daemon_a = support::DaemonFixture::spawn(DEFAULT_TEST_TARGET).await;
    let daemon_b = support::DaemonFixture::spawn("builder-b").await;
    let mut broker = support::HttpBrokerFixture::spawn(&daemon_a, &daemon_b).await;
    let client = RemoteExecClient::connect(Connection::StreamableHttp {
        url: broker.url.clone(),
    })
    .await
    .unwrap();

    let open = client
        .call_tool(
            "forward_ports",
            &ForwardPortsInput::Open {
                listen_side: DEFAULT_TEST_TARGET.to_string(),
                connect_side: "local".to_string(),
                forwards: vec![ForwardPortSpec {
                    listen_endpoint: "127.0.0.1:0".to_string(),
                    connect_endpoint: "127.0.0.1:9".to_string(),
                    protocol: ForwardPortProtocol::Tcp,
                }],
            },
        )
        .await
        .unwrap();
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .expect("listen endpoint")
        .to_string();
    assert_ne!(listen_endpoint, "127.0.0.1:0");

    broker.kill().await;

    support::wait_for_daemon_listener_rebind(&listen_endpoint, Duration::from_secs(15)).await;

    let reopened_broker = support::BrokerFixture::spawn(&daemon_a, &daemon_b).await;
    let reopened = reopened_broker
        .open_tcp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            &listen_endpoint,
            "127.0.0.1:9",
        )
        .await;
    let reopened_forward_id = reopened.forward_id();
    assert_eq!(
        reopened.structured_content["forwards"][0]["listen_endpoint"],
        listen_endpoint
    );

    let closed = reopened_broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [reopened_forward_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn forward_ports_fail_cleanly_after_daemon_restart_and_can_reopen() {
    let mut cluster = support::spawn_cluster().await;
    let echo_addr = support::spawn_tcp_echo().await;

    let open = cluster
        .broker
        .open_tcp_forward(
            DEFAULT_TEST_TARGET,
            "local",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    let mut before_restart = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    before_restart.write_all(b"before").await.unwrap();
    let mut echoed = [0u8; 6];
    before_restart.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"before");
    drop(before_restart);

    cluster.daemon_a.restart().await;

    let failed = support::wait_for_forward_status_timeout(
        &cluster.broker,
        &forward_id,
        "failed",
        Duration::from_secs(5),
    )
    .await;
    let failed = failed.expect("forward should fail after daemon restart");
    assert_eq!(failed["status"], "failed");
    let last_error = failed["last_error"].as_str().unwrap_or_default();
    assert!(
        last_error.contains("daemon transport error")
            || last_error.contains("port tunnel closed")
            || last_error.contains("reading tcp listen tunnel")
            || last_error.contains("port_bind_closed")
            || last_error.contains("port_accept_failed")
            || last_error.contains("unknown_port_tunnel_session"),
        "unexpected restart failure error: {last_error}"
    );

    wait_for_stale_forward_to_stop_accepting(&listen_endpoint, Duration::from_secs(12)).await;

    let reopened = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "open",
                "listen_side": DEFAULT_TEST_TARGET,
                "connect_side": "local",
                "forwards": [{
                    "listen_endpoint": "127.0.0.1:0",
                    "connect_endpoint": echo_addr.to_string(),
                    "protocol": "tcp"
                }]
            }),
        )
        .await;
    let reopened_id = reopened.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let reopened_endpoint = reopened.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

    let mut after_reopen = tokio::net::TcpStream::connect(&reopened_endpoint)
        .await
        .unwrap();
    after_reopen.write_all(b"after").await.unwrap();
    let mut echoed = [0u8; 5];
    after_reopen.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"after");

    let closed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [reopened_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn exec_command_preserves_output_after_external_pipeline_steps() {
    let cluster = support::spawn_cluster().await;

    let result = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": PIPE_MODE_OUTPUT_CMD,
                "shell": PIPE_MODE_SHELL,
                "login": false,
                "tty": false,
                "yield_time_ms": 10_000
            }),
        )
        .await;

    assert_eq!(result.structured_content["target"], DEFAULT_TEST_TARGET);
    assert_eq!(result.structured_content["exit_code"], 0);
    #[cfg(unix)]
    assert_eq!(
        result.structured_content["output"],
        serde_json::Value::String("marker\nexternal\ndone\n".to_string())
    );
    #[cfg(windows)]
    assert_eq!(
        result.structured_content["output"]
            .as_str()
            .unwrap()
            .replace("\r\n", "\n"),
        "marker\nexternal\ndone\n"
    );
}

#[tokio::test]
async fn transfer_files_copies_local_file_to_remote_exact_destination_path() {
    let cluster = support::spawn_mux_cluster().await;
    let local_dir = tempfile::tempdir().unwrap();
    let source = local_dir.path().join("artifact.txt");
    std::fs::write(&source, "artifact\n").unwrap();
    let destination = cluster.daemon_a.workdir.join("releases/current.txt");

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": DEFAULT_TEST_TARGET,
                    "path": destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "artifact\n");
    assert_eq!(
        result.structured_content["destination"]["target"],
        DEFAULT_TEST_TARGET
    );
    assert!(
        !cluster
            .daemon_a
            .workdir
            .join("releases/artifact.txt")
            .exists()
    );
}

#[tokio::test]
async fn transfer_files_copies_remote_file_back_to_local() {
    let cluster = support::spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("build.log");
    std::fs::write(&source, "done\n").unwrap();
    let local_dir = tempfile::tempdir().unwrap();
    let destination = local_dir.path().join("logs/build.log");

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": DEFAULT_TEST_TARGET,
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "done\n");
    assert_eq!(
        result.structured_content["source"]["target"],
        DEFAULT_TEST_TARGET
    );
}

#[tokio::test]
async fn transfer_files_moves_remote_directory_between_targets_without_basename_inference() {
    let cluster = support::spawn_mux_cluster().await;
    let source_root = cluster.daemon_a.workdir.join("dist");
    std::fs::create_dir_all(source_root.join("empty")).unwrap();
    std::fs::create_dir_all(source_root.join("bin")).unwrap();
    std::fs::write(source_root.join("bin/tool.sh"), "#!/bin/sh\necho hi\n").unwrap();
    #[cfg(unix)]
    {
        let mut perms = std::fs::metadata(source_root.join("bin/tool.sh"))
            .unwrap()
            .permissions();
        perms.set_mode(0o755);
        std::fs::set_permissions(source_root.join("bin/tool.sh"), perms).unwrap();
    }
    let destination = cluster.daemon_b.workdir.join("release");

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": DEFAULT_TEST_TARGET,
                    "path": source_root.display().to_string()
                },
                "destination": {
                    "target": "builder-b",
                    "path": destination.display().to_string()
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    assert!(destination.join("empty").is_dir());
    #[cfg(unix)]
    assert_eq!(
        std::fs::metadata(destination.join("bin/tool.sh"))
            .unwrap()
            .permissions()
            .mode()
            & 0o111,
        0o111
    );
    assert!(!destination.join("dist").exists());
    assert_eq!(result.structured_content["source_type"], "directory");
}

#[tokio::test]
async fn transfer_files_bundles_multiple_local_sources_with_zstd_for_remote_destination() {
    let cluster = support::spawn_mux_cluster().await;
    let local_dir = tempfile::tempdir().unwrap();
    let file_source = local_dir.path().join("alpha.txt");
    let directory_source = local_dir.path().join("tree");
    std::fs::write(&file_source, "alpha\n").unwrap();
    std::fs::create_dir_all(&directory_source).unwrap();
    std::fs::write(directory_source.join("nested.txt"), "nested\n").unwrap();
    let destination = cluster.daemon_a.workdir.join("bundle");

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": "local",
                        "path": file_source.display().to_string()
                    },
                    {
                        "target": "local",
                        "path": directory_source.display().to_string()
                    }
                ],
                "destination": {
                    "target": DEFAULT_TEST_TARGET,
                    "path": destination.display().to_string()
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("alpha.txt")).unwrap(),
        "alpha\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("tree/nested.txt")).unwrap(),
        "nested\n"
    );
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(
        result.structured_content["sources"]
            .as_array()
            .unwrap()
            .len(),
        2
    );
}

async fn wait_for_stale_forward_to_stop_accepting(endpoint: &str, timeout: Duration) {
    const STALE_FORWARD_CONNECT_TIMEOUT: Duration = Duration::from_millis(250);
    const STALE_FORWARD_POLL: Duration = Duration::from_millis(200);

    let started = std::time::Instant::now();
    loop {
        let result = tokio::time::timeout(
            STALE_FORWARD_CONNECT_TIMEOUT,
            tokio::net::TcpStream::connect(endpoint),
        )
        .await;
        if result.is_err() || result.unwrap().is_err() {
            return;
        }
        if started.elapsed() >= timeout {
            panic!("stale forwarded listener at {endpoint} kept accepting after daemon restart");
        }
        tokio::time::sleep(STALE_FORWARD_POLL).await;
    }
}

#[tokio::test]
async fn mux_cluster_runs_exec_and_file_tools() {
    let cluster = support::spawn_mux_cluster().await;

    let result = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf mux-cluster-ok",
                "login": false,
                "yield_time_ms": 5_000,
            }),
        )
        .await;
    assert!(
        result.text_output.contains("mux-cluster-ok"),
        "{}",
        result.text_output
    );
}

#[tokio::test]
async fn mux_cluster_forwards_tcp_and_closes_cleanly() {
    let cluster = support::spawn_mux_cluster().await;
    let echo_addr = support::spawn_tcp_echo().await;
    let open = cluster
        .broker
        .open_tcp_forward(
            DEFAULT_TEST_TARGET,
            "builder-b",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.forward_id();
    let listen_endpoint = open.listen_endpoint();

    let mut socket = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    socket.write_all(b"mux-tcp").await.unwrap();
    let mut buffer = [0u8; 7];
    socket.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"mux-tcp");

    let closed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "close",
                "forward_ids": [forward_id]
            }),
        )
        .await;
    assert_eq!(closed.structured_content["forwards"][0]["status"], "closed");
}

#[tokio::test]
async fn mux_cluster_forwards_udp_between_two_peers() {
    let cluster = support::spawn_mux_cluster().await;
    let echo_addr = support::spawn_udp_echo().await;
    let open = cluster
        .broker
        .open_udp_forward(
            DEFAULT_TEST_TARGET,
            "builder-b",
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let listen_endpoint = open.listen_endpoint();

    let client_a = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let client_b = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    client_a
        .send_to(b"mux-udp-a", &listen_endpoint)
        .await
        .unwrap();
    client_b
        .send_to(b"mux-udp-b", &listen_endpoint)
        .await
        .unwrap();

    let mut buffer = [0u8; 64];
    let read_a = tokio::time::timeout(Duration::from_secs(2), client_a.recv_from(&mut buffer))
        .await
        .expect("client a should receive a reply")
        .unwrap()
        .0;
    assert_eq!(&buffer[..read_a], b"mux-udp-a");
    let read_b = tokio::time::timeout(Duration::from_secs(2), client_b.recv_from(&mut buffer))
        .await
        .expect("client b should receive a reply")
        .unwrap()
        .0;
    assert_eq!(&buffer[..read_b], b"mux-udp-b");
}

#[tokio::test]
async fn mux_cluster_reconnects_after_daemon_restart() {
    let mut cluster = support::spawn_mux_cluster().await;

    let first = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf mux-before",
                "login": false,
                "yield_time_ms": 5_000,
            }),
        )
        .await;
    assert!(first.text_output.contains("mux-before"));

    cluster.daemon_a.restart().await;

    let started = std::time::Instant::now();
    loop {
        let result = cluster
            .broker
            .raw_call_tool(
                "exec_command",
                serde_json::json!({
                    "target": DEFAULT_TEST_TARGET,
                    "cmd": "printf mux-after",
                    "login": false,
                    "yield_time_ms": 5_000,
                }),
            )
            .await;
        if !result.is_error && result.text_output.contains("mux-after") {
            break;
        }
        assert!(
            started.elapsed() < Duration::from_secs(20),
            "mux target did not reconnect: {}",
            result.text_output
        );
        tokio::time::sleep(Duration::from_millis(200)).await;
    }
}

#[tokio::test]
async fn remote_exec_output_streams_into_a_transcript() {
    let cluster = support::spawn_mux_cluster().await;
    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf first; sleep 1.5; printf second",
                "yield_time_ms": 250
            }),
        )
        .await;

    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running remote session")
        .to_string();
    assert_eq!(started.structured_content["status"], "running");
    let output_path = started.structured_content["output_path"]
        .as_str()
        .expect("transcript path")
        .to_string();
    assert!(std::path::Path::new(&output_path).exists());

    let mut polled = started;
    for _ in 0..20 {
        polled = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "target": DEFAULT_TEST_TARGET,
                    "chars": "",
                    "yield_time_ms": 1000
                }),
            )
            .await;
        if polled.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(polled.structured_content["status"], "exited");
    assert_eq!(polled.structured_content["exit_code"], 0);
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert!(transcript.contains("first"), "transcript: {transcript}");
    assert!(transcript.contains("second"), "transcript: {transcript}");
}

#[tokio::test]
async fn exec_stream_reattaches_after_transport_loss() {
    let cluster = support::spawn_mux_cluster().await;
    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "i=0; while [ $i -lt 10 ]; do printf tick; i=$((i+1)); sleep 0.2; done",
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running remote session")
        .to_string();
    let output_path = started.structured_content["output_path"]
        .as_str()
        .expect("transcript path")
        .to_string();

    cluster.daemon_a.drop_connections().await;

    let mut polled = started;
    for _ in 0..50 {
        polled = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "target": DEFAULT_TEST_TARGET,
                    "chars": "",
                    "yield_time_ms": 500
                }),
            )
            .await;
        if polled.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(polled.structured_content["exit_code"], 0);
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert_eq!(
        transcript.matches("tick").count(),
        10,
        "unexpected transcript: {transcript}"
    );
}

#[tokio::test]
async fn exec_stream_survives_connection_rotation() {
    let cluster = support::spawn_mux_cluster_with_extra_config(
        "connection_rotate_after_ms = 100\n[health_refresh]\nhealthy_interval_ms = 100\nunhealthy_interval_ms = 100\n",
    )
    .await;
    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "i=0; while [ $i -lt 12 ]; do printf tick; i=$((i+1)); sleep 0.15; done",
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .unwrap_or_else(|| panic!("running remote session: {:?}", started.structured_content))
        .to_string();
    let output_path = started.structured_content["output_path"]
        .as_str()
        .expect("transcript path")
        .to_string();

    let mut polled = started;
    for _ in 0..60 {
        polled = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "target": DEFAULT_TEST_TARGET,
                    "chars": "",
                    "yield_time_ms": 500
                }),
            )
            .await;
        if polled.structured_content["exit_code"].as_i64() == Some(0) {
            break;
        }
    }

    assert_eq!(polled.structured_content["exit_code"], 0);
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert_eq!(
        transcript.matches("tick").count(),
        12,
        "unexpected transcript: {transcript}"
    );
}

#[tokio::test]
async fn rotation_defers_while_a_forward_is_open() {
    let cluster = support::spawn_mux_cluster_with_extra_config(
        "connection_rotate_after_ms = 100\n[health_refresh]\nhealthy_interval_ms = 100\nunhealthy_interval_ms = 100\n",
    )
    .await;
    let echo_addr = support::spawn_tcp_echo().await;
    let open = cluster
        .broker
        .open_tcp_forward(
            "local",
            DEFAULT_TEST_TARGET,
            "127.0.0.1:0",
            &echo_addr.to_string(),
        )
        .await;
    let forward_id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .expect("forward id")
        .to_string();
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .expect("listen endpoint")
        .to_string();

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"ping").await.unwrap();
    let mut buffer = [0u8; 4];
    stream.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"ping");

    // Rotation is due several times over, but the open forward defers it.
    tokio::time::sleep(Duration::from_millis(800)).await;
    stream.write_all(b"pong").await.unwrap();
    stream.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"pong");

    let listed = cluster
        .broker
        .call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "list",
                "forward_ids": [forward_id]
            }),
        )
        .await;
    assert_eq!(listed.structured_content["forwards"][0]["phase"], "ready");
    assert_eq!(
        listed.structured_content["forwards"][0]["listen_state"]["generation"],
        1
    );
}

#[cfg(unix)]
#[tokio::test]
async fn replay_window_gap_is_reported_after_an_outage() {
    let mut cluster =
        support::spawn_mux_cluster_with_replay_window("connection_rotate_after_ms = 0\n", 16).await;
    let started = cluster
        .broker
        .call_tool(
            "exec_command",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "cmd": "printf start; sleep 1; head -c 200 /dev/zero | tr '\\0' 'x'; sleep 0.5",
                "yield_time_ms": 250
            }),
        )
        .await;
    let session_id = started.structured_content["session_id"]
        .as_str()
        .expect("running remote session")
        .to_string();
    let output_path = started.structured_content["output_path"]
        .as_str()
        .expect("transcript path")
        .to_string();

    // Ensure the pre-outage bytes are archived before the target goes away.
    let mut pre_outage = started.structured_content["output"]
        .as_str()
        .unwrap_or_default()
        .to_string();
    let mut last = started;
    for _ in 0..20 {
        if pre_outage.contains("start") {
            break;
        }
        last = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "target": DEFAULT_TEST_TARGET,
                    "chars": "",
                    "yield_time_ms": 100
                }),
            )
            .await;
        pre_outage.push_str(
            last.structured_content["output"]
                .as_str()
                .unwrap_or_default(),
        );
    }
    assert!(
        pre_outage.contains("start"),
        "pre-outage output was not archived: {pre_outage:?}"
    );

    cluster.daemon_a.stop_proxy();
    tokio::time::sleep(Duration::from_millis(1500)).await;
    cluster.daemon_a.start_proxy().await;

    let mut saw_gap = false;
    let mut collected = String::new();
    let mut saw_exit = false;
    for _ in 0..60 {
        last = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id,
                    "target": DEFAULT_TEST_TARGET,
                    "chars": "",
                    "yield_time_ms": 500
                }),
            )
            .await;
        if last.structured_content["gap"].as_bool() == Some(true) {
            saw_gap = true;
        }
        if let Some(output) = last.structured_content["output"].as_str() {
            collected.push_str(output);
        }
        if last.structured_content["exit_code"].as_i64() == Some(0) {
            saw_exit = true;
            break;
        }
    }

    assert!(
        saw_exit,
        "session did not finish after reattach; last={:?}",
        last.structured_content
    );
    assert!(
        saw_gap,
        "expected a replay gap after the outage; last={:?} collected={collected:?}",
        last.structured_content
    );
    assert!(
        last.structured_content["earliest_offset"]
            .as_u64()
            .is_some_and(|offset| offset > 5),
        "earliest_offset did not advance: {:?}",
        last.structured_content
    );
    let transcript = std::fs::read_to_string(&output_path).unwrap();
    assert!(transcript.contains("start"), "transcript: {transcript}");
}

#[tokio::test]
async fn local_relay_archives_on_the_local_endpoint() {
    let cluster = support::spawn_mux_cluster_with_extra_config("local = \"builder-a\"\n").await;
    let local_transcript_dir = cluster.daemon_a.transcript_dir();

    for target in ["local", "builder-b"] {
        let started = cluster
            .broker
            .call_tool(
                "exec_command",
                serde_json::json!({
                    "target": target,
                    "cmd": "printf relayed; sleep 1",
                    "yield_time_ms": 250
                }),
            )
            .await;
        let session_id = started.structured_content["session_id"]
            .as_str()
            .unwrap_or_else(|| {
                panic!(
                    "running session on {target}: {:?}",
                    started.structured_content
                )
            })
            .to_string();
        let output_path = started.structured_content["output_path"]
            .as_str()
            .unwrap_or_else(|| panic!("transcript path on {target}"))
            .to_string();
        assert!(
            std::path::Path::new(&output_path).starts_with(&local_transcript_dir),
            "{target} transcript {output_path} is not under {}",
            local_transcript_dir.display()
        );

        let mut last = started;
        for _ in 0..20 {
            last = cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id,
                        "chars": "",
                        "yield_time_ms": 500
                    }),
                )
                .await;
            if last.structured_content["exit_code"].as_i64() == Some(0) {
                break;
            }
        }
        assert_eq!(
            last.structured_content["exit_code"], 0,
            "session on {target} did not finish"
        );
        let transcript = std::fs::read_to_string(&output_path).unwrap();
        assert!(transcript.contains("relayed"), "{target}: {transcript}");
    }
}
