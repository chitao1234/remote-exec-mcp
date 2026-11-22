#[path = "multi_target/support.rs"]
mod support;

use remote_exec_test_support::test_helpers::within;
use std::time::Duration;
use support::forward_io::{
    IO_TIMEOUT, connect_tcp_echo, tcp_echo, wait_for_value, wait_listener_released, wait_tcp_echo,
    wait_udp_echo,
};

use remote_exec_broker::{Connection, RemoteExecClient};
use remote_exec_proto::public::{ForwardPortProtocol, ForwardPortSpec, ForwardPortsInput};
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
#[cfg(unix)]
use std::os::unix::fs::PermissionsExt;
use tokio::io::{AsyncReadExt, AsyncWriteExt};

// Reconnect and restored-identity reconciliation use backoff. This is a hang
// guard for eventual recovery, not a performance assertion about that retry.
const RECONCILE_TIMEOUT: Duration = Duration::from_secs(20);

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
    within(
        Duration::from_secs(90),
        "sessions_are_isolated_per_target",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn patch_and_image_calls_only_touch_the_selected_target() {
    within(Duration::from_secs(90), "patch_and_image_calls_only_touch_the_selected_target", async {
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
        assert!(image.structured_content.is_null());
        assert_eq!(image.raw_content.len(), 1);
        assert_eq!(image.raw_content[0]["type"], "input_image");
        let image_url = image.raw_content[0]["image_url"].as_str().unwrap();
        assert_eq!(
            remote_exec_broker::cli::decode_data_url(image_url).unwrap(),
            std::fs::read(cluster.daemon_b.workdir.join("builder-b.png")).unwrap()
        );
        assert!(!cluster.daemon_a.workdir.join("builder-b.png").exists());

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
        cluster.shutdown().await;
    }).await;
}

#[tokio::test]
async fn forward_ports_reports_daemon_listen_port_conflicts_cleanly() {
    within(
        Duration::from_secs(90),
        "forward_ports_reports_daemon_listen_port_conflicts_cleanly",
        async {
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
                error.contains("Address already in use")
                    || (error.contains(&occupied_addr.to_string())
                        && error.contains("opening tcp listener on `builder-a`")),
                "expected clean bind failure, got: {error}"
            );
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn forward_ports_relays_remote_udp_datagrams_from_two_peers_full_duplex() {
    within(
        Duration::from_secs(90),
        "forward_ports_relays_remote_udp_datagrams_from_two_peers_full_duplex",
        async {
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
            assert_eq!(closed.structured_content["forwards"][0]["phase"], "closed");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn forward_ports_release_remote_listeners_when_broker_stops() {
    within(
        Duration::from_secs(90),
        "forward_ports_release_remote_listeners_when_broker_stops",
        async {
            let mut cluster = support::spawn_cluster().await;

            let open = cluster
                .broker
                .open_tcp_forward(DEFAULT_TEST_TARGET, "local", "127.0.0.1:0", "127.0.0.1:9")
                .await;
            let listen_endpoint = open.listen_endpoint();
            assert_ne!(listen_endpoint, "127.0.0.1:0");

            cluster.broker.stop().await;

            support::wait_for_daemon_listener_rebind(&listen_endpoint, Duration::from_secs(10))
                .await;
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn forward_ports_release_remote_listeners_after_broker_crash() {
    within(
        Duration::from_secs(90),
        "forward_ports_release_remote_listeners_after_broker_crash",
        async {
            let mut daemon_a =
                support::DaemonFixture::spawn_with_disconnect_ttl(DEFAULT_TEST_TARGET, 1).await;
            let mut daemon_b = support::DaemonFixture::spawn("builder-b").await;
            let mut broker = support::HttpBrokerFixture::spawn(&daemon_a, &daemon_b).await;
            let mut client = RemoteExecClient::connect(Connection::StreamableHttp {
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
            assert!(!open.is_error, "open failed: {}", open.text_output());
            let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
                .as_str()
                .expect("listen endpoint")
                .to_string();
            assert_ne!(listen_endpoint, "127.0.0.1:0");

            broker.kill().await;

            // Holding this bind proves the crashed owner's listener was released
            // without leaving a free-port race before the replacement broker opens.
            let released_listener = wait_listener_released(&listen_endpoint).await;

            let mut reopened_broker = support::BrokerFixture::spawn(&daemon_a, &daemon_b).await;
            let reopened = reopened_broker
                .open_tcp_forward(DEFAULT_TEST_TARGET, "local", "127.0.0.1:0", "127.0.0.1:9")
                .await;
            let reopened_forward_id = reopened.forward_id();
            assert_ne!(reopened.listen_endpoint(), listen_endpoint);

            let closed = reopened_broker
                .call_tool(
                    "forward_ports",
                    serde_json::json!({
                        "action": "close",
                        "forward_ids": [reopened_forward_id]
                    }),
                )
                .await;
            assert_eq!(closed.structured_content["forwards"][0]["phase"], "closed");
            client.close().await.unwrap();
            reopened_broker.stop().await;
            daemon_a.stop().await;
            daemon_b.stop().await;
            drop(released_listener);
        },
    )
    .await;
}

#[tokio::test]
async fn exec_command_preserves_output_after_external_pipeline_steps() {
    within(
        Duration::from_secs(90),
        "exec_command_preserves_output_after_external_pipeline_steps",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transfer_files_copies_local_file_to_remote_exact_destination_path() {
    within(
        Duration::from_secs(90),
        "transfer_files_copies_local_file_to_remote_exact_destination_path",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transfer_files_copies_remote_file_back_to_local() {
    within(
        Duration::from_secs(90),
        "transfer_files_copies_remote_file_back_to_local",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transfer_files_moves_remote_directory_between_targets_without_basename_inference() {
    within(
        Duration::from_secs(90),
        "transfer_files_moves_remote_directory_between_targets_without_basename_inference",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn transfer_files_bundles_multiple_local_sources_with_zstd_for_remote_destination() {
    within(
        Duration::from_secs(90),
        "transfer_files_bundles_multiple_local_sources_with_zstd_for_remote_destination",
        async {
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_cluster_runs_exec_and_file_tools() {
    within(
        Duration::from_secs(90),
        "mux_cluster_runs_exec_and_file_tools",
        async {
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
                result.text_output().contains("mux-cluster-ok"),
                "{}",
                result.text_output()
            );
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_cluster_forwards_tcp_and_closes_cleanly() {
    within(
        Duration::from_secs(90),
        "mux_cluster_forwards_tcp_and_closes_cleanly",
        async {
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

            let _socket = connect_tcp_echo(&listen_endpoint, b"mux-tcp").await;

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
            assert_eq!(closed.structured_content["forwards"][0]["phase"], "closed");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_cluster_forwards_tcp_on_the_same_daemon() {
    within(
        Duration::from_secs(90),
        "mux_cluster_forwards_tcp_on_the_same_daemon",
        async {
            let cluster = support::spawn_mux_cluster().await;
            let echo_addr = support::spawn_tcp_echo().await;
            let open = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    DEFAULT_TEST_TARGET,
                    "127.0.0.1:0",
                    &echo_addr.to_string(),
                )
                .await;
            let forward_id = open.forward_id();
            let listen_endpoint = open.listen_endpoint();

            let _socket = connect_tcp_echo(&listen_endpoint, b"same-daemon").await;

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
            assert_eq!(closed.structured_content["forwards"][0]["phase"], "closed");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn failed_forward_remains_observable_after_cleanup_and_releases_live_capacity() {
    within(
        Duration::from_secs(90),
        "failed_forward_remains_observable_after_cleanup_and_releases_live_capacity",
        async {
            let mut cluster = support::spawn_mux_cluster_with_extra_config(
                "[port_forward_limits]\nmax_open_forwards_total = 1\n",
            )
            .await;
            let echo = support::spawn_tcp_echo().await;
            let opened = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    "builder-b",
                    "127.0.0.1:0",
                    &echo.to_string(),
                )
                .await;
            let id = opened.forward_id();
            cluster.daemon_a.restart().await;

            let finished = remote_exec_test_support::test_helpers::poll_until_ready(
                Duration::from_secs(5),
                Duration::from_millis(25),
                || async {
                    let listed = cluster
                        .broker
                        .call_tool(
                            "forward_ports",
                            serde_json::json!({"action": "list", "forward_ids": [id]}),
                        )
                        .await;
                    let entry = &listed.structured_content["forwards"][0];
                    assert!(
                        entry.is_object(),
                        "failed forward disappeared: {}",
                        listed.text_output()
                    );
                    entry["phase"] == "failed"
                },
                || false,
            )
            .await;
            assert_eq!(
                finished,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );
            for _ in 0..3 {
                let listed = cluster
                    .broker
                    .call_tool(
                        "forward_ports",
                        serde_json::json!({"action": "list", "forward_ids": [id]}),
                    )
                    .await;
                let entry = &listed.structured_content["forwards"][0];
                assert_eq!(entry["phase"], "failed");
                assert!(entry["error"]["code"].is_string());
                assert!(entry["error"]["message"].is_string());
            }
            // The terminal history must not consume the only live slot. Let the
            // daemon choose a new port: after restart the released old port may
            // already belong to another parallel test.
            let next = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    "builder-b",
                    "127.0.0.1:0",
                    &echo.to_string(),
                )
                .await;
            let mut socket = tokio::net::TcpStream::connect(next.listen_endpoint())
                .await
                .unwrap();
            socket.write_all(b"reused").await.unwrap();
            let mut bytes = [0; 6];
            tokio::time::timeout(Duration::from_secs(2), socket.read_exact(&mut bytes))
                .await
                .unwrap()
                .unwrap();
            assert_eq!(&bytes, b"reused");
            cluster
                .broker
                .call_tool(
                    "forward_ports",
                    serde_json::json!({"action":"close", "forward_ids":[next.forward_id()]}),
                )
                .await;
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_cluster_forwards_udp_between_two_peers() {
    within(
        Duration::from_secs(90),
        "mux_cluster_forwards_udp_between_two_peers",
        async {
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
            let read_a =
                tokio::time::timeout(Duration::from_secs(2), client_a.recv_from(&mut buffer))
                    .await
                    .expect("client a should receive a reply")
                    .unwrap()
                    .0;
            assert_eq!(&buffer[..read_a], b"mux-udp-a");
            let read_b =
                tokio::time::timeout(Duration::from_secs(2), client_b.recv_from(&mut buffer))
                    .await
                    .expect("client b should receive a reply")
                    .unwrap()
                    .0;
            assert_eq!(&buffer[..read_b], b"mux-udp-b");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_cluster_reconnects_after_daemon_restart() {
    within(
        Duration::from_secs(90),
        "mux_cluster_reconnects_after_daemon_restart",
        async {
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
            assert!(first.text_output().contains("mux-before"));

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
                if !result.is_error && result.text_output().contains("mux-after") {
                    break;
                }
                assert!(
                    started.elapsed() < Duration::from_secs(20),
                    "mux target did not reconnect: {}",
                    result.text_output()
                );
                tokio::time::sleep(Duration::from_millis(200)).await;
            }
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn remote_exec_output_streams_into_a_transcript() {
    within(
        Duration::from_secs(90),
        "remote_exec_output_streams_into_a_transcript",
        async {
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
            assert_eq!(
                polled.structured_content["exit_code"],
                0,
                "last write_stdin response: {:?}\ntext: {}",
                polled.structured_content,
                polled.text_output()
            );
            let transcript = std::fs::read_to_string(&output_path).unwrap();
            assert!(transcript.contains("first"), "transcript: {transcript}");
            assert!(transcript.contains("second"), "transcript: {transcript}");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn exec_stream_reattaches_after_transport_loss() {
    within(
        Duration::from_secs(90),
        "exec_stream_reattaches_after_transport_loss",
        async {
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

            assert_eq!(
                polled.structured_content["exit_code"],
                0,
                "last write_stdin response: {:?}\ntext: {}",
                polled.structured_content,
                polled.text_output()
            );
            let transcript = std::fs::read_to_string(&output_path).unwrap();
            assert_eq!(
                transcript.matches("tick").count(),
                10,
                "unexpected transcript: {transcript}"
            );
            cluster.shutdown().await;
        },
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn broker_restart_rebinds_exec_to_the_verified_daemon_after_target_rename() {
    within(
        Duration::from_secs(90),
        "broker_restart_rebinds_exec_to_the_verified_daemon_after_target_rename",
        async {
            let mut cluster = support::spawn_mux_cluster().await;
            let started = cluster.broker.call_tool("exec_command", serde_json::json!({
            "target": DEFAULT_TEST_TARGET,
            "cmd": "printf ready; IFS= read -r line; printf 'got:%s' \"$line\"; IFS= read -r line",
            "tty": true, "login": false,
            "shell": "/bin/sh",
            "yield_time_ms": 250,
        })).await;
            let session_id = started.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_string();
            let output_path = started.structured_content["output_path"]
                .as_str()
                .unwrap()
                .to_string();
            cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "chars": "", "yield_time_ms": 250,
                    }),
                )
                .await;

            let config_path = cluster.broker._tempdir.path().join("broker.toml");
            let config = std::fs::read_to_string(&config_path).unwrap();
            // The former name now selects a different verified daemon. Only the pinned
            // principal may receive the session's input or provide its yield policy.
            let config = config
                .replace(
                    &format!("[targets.{DEFAULT_TEST_TARGET}]"),
                    "[targets.renamed]",
                )
                .replace(
                    "[targets.builder-b]",
                    &format!("[targets.{DEFAULT_TEST_TARGET}]"),
                );
            std::fs::write(&config_path, config).unwrap();
            cluster.broker.restart().await;

            let empty = cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "chars": "", "yield_time_ms": 250,
                    }),
                )
                .await;
            assert_eq!(empty.structured_content["status"], "running");
            assert_eq!(empty.structured_content["target"], "renamed");
            assert_eq!(empty.structured_content["output_path"], output_path);
            let rejected = cluster
                .broker
                .raw_call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "target": DEFAULT_TEST_TARGET,
                        "chars": "wrong\n", "yield_time_ms": 250,
                    }),
                )
                .await;
            assert!(rejected.is_error && rejected.text_output().contains("does not belong"));
            let written = cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "target": "renamed",
                        "chars": "right\n", "yield_time_ms": 250,
                    }),
                )
                .await;
            assert!(
                written.structured_content["output"]
                    .as_str()
                    .unwrap()
                    .contains("got:right")
            );
            cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "chars": "done\n", "yield_time_ms": 1000,
                    }),
                )
                .await;
            let transcript = std::fs::read_to_string(output_path).unwrap();
            assert!(transcript.contains("got:right") && !transcript.contains("got:wrong"));
            cluster.shutdown().await;
        },
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn embedded_restart_publishes_lost_before_retiring_the_mapping() {
    within(
        Duration::from_secs(90),
        "embedded_restart_publishes_lost_before_retiring_the_mapping",
        async {
            use remote_exec_test_support::test_helpers::toml_string;

            let local = tempfile::tempdir().unwrap();
            let mut cluster = support::spawn_mux_cluster_with_extra_config(&format!(
                "[local]\ndefault_workdir = {}\nexec_replay = {{ dir = {} }}\n",
                toml_string(&local.path().display().to_string()),
                toml_string(&local.path().join("replay").display().to_string()),
            ))
            .await;
            let started = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": "local", "cmd": "printf embedded; IFS= read -r line",
                        "tty": true, "login": false, "shell": "/bin/sh", "yield_time_ms": 250,
                    }),
                )
                .await;
            let session_id = started.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_string();
            let output_path = std::path::PathBuf::from(
                started.structured_content["output_path"].as_str().unwrap(),
            );
            assert_eq!(std::fs::read_to_string(&output_path).unwrap(), "embedded");
            let metadata_path = output_path.with_extension("tlv");
            cluster.broker.restart().await;

            let lost = cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "chars": "", "yield_time_ms": 250,
                    }),
                )
                .await;
            assert_eq!(lost.structured_content["status"], "lost");
            assert!(lost.structured_content["exit_code"].is_null());
            assert_eq!(
                lost.structured_content["output_path"].as_str(),
                output_path.to_str()
            );
            let metadata: serde_json::Value =
                remote_exec_test_support::store_fixture::transcript_metadata(&metadata_path)
                    .unwrap();
            assert_eq!(metadata["seal"]["completion"]["kind"], "source_lost");
            assert_eq!(std::fs::read_to_string(output_path).unwrap(), "embedded");
            // A terminal result has been accepted, so the existing retirement owner may
            // now remove the mapping. The first caller did not get a retryable fiction.
            let retired = remote_exec_test_support::test_helpers::poll_until_ready(
                RECONCILE_TIMEOUT,
                Duration::from_millis(20),
                || async {
                    let result = cluster
                        .broker
                        .raw_call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "session_id": session_id, "chars": "", "yield_time_ms": 250,
                            }),
                        )
                        .await;
                    result.structured_content["error"]["code"] == "unknown_session"
                },
                || false,
            )
            .await;
            assert_eq!(
                retired,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );
            cluster.shutdown().await;
        },
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn unavailable_execution_endpoint_after_restart_keeps_the_session_recoverable() {
    within(Duration::from_secs(90), "unavailable_execution_endpoint_after_restart_keeps_the_session_recoverable", async {
        let mut cluster = support::spawn_mux_cluster().await;
        let started = cluster.broker.call_tool("exec_command", serde_json::json!({
            "target": DEFAULT_TEST_TARGET, "cmd": "printf ready; IFS= read -r line; printf 'restored:%s' \"$line\"",
            "tty": true, "login": false, "shell": "/bin/sh", "yield_time_ms": 250,
        })).await;
        let session_id = started.structured_content["session_id"]
            .as_str()
            .unwrap()
            .to_string();
        cluster.daemon_a.stop_proxy();
        cluster.broker.restart().await;
        let unavailable = cluster
            .broker
            .raw_call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id, "chars": "", "yield_time_ms": 250,
                }),
            )
            .await;
        assert!(unavailable.is_error);
        assert_eq!(
            unavailable.structured_content["error"]["kind"],
            "unavailable"
        );
        assert_eq!(unavailable.structured_content["error"]["retryable"], true);
        cluster.daemon_a.start_proxy().await;
        let recovered = remote_exec_test_support::test_helpers::poll_until_ready(
            RECONCILE_TIMEOUT,
            Duration::from_millis(50),
            || async {
                let result = cluster
                    .broker
                    .raw_call_tool(
                        "write_stdin",
                        serde_json::json!({
                            "session_id": session_id, "chars": "", "yield_time_ms": 250,
                        }),
                    )
                    .await;
                !result.is_error && result.structured_content["status"] == "running"
            },
            || false,
        )
        .await;
        assert_eq!(
            recovered,
            remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
        );
        let written = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id": session_id, "chars": "yes\n", "yield_time_ms": 1000,
                }),
            )
            .await;
        assert!(
            written.structured_content["output"]
                .as_str()
                .unwrap()
                .contains("restored:yes")
        );
        cluster.shutdown().await;
    }).await;
}

#[cfg(unix)]
#[tokio::test]
async fn daemon_instance_change_publishes_lost_without_discarding_the_archive() {
    within(
        Duration::from_secs(90),
        "daemon_instance_change_publishes_lost_without_discarding_the_archive",
        async {
            let mut cluster = support::spawn_mux_cluster().await;
            let started = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": DEFAULT_TEST_TARGET, "cmd": "printf retained; sleep 300",
                        "tty": false, "login": false, "yield_time_ms": 250,
                    }),
                )
                .await;
            let session_id = started.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_string();
            let output_path = std::path::PathBuf::from(
                started.structured_content["output_path"].as_str().unwrap(),
            );
            let wrong_target = cluster
                .broker
                .raw_call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id, "target": cluster.daemon_b.target,
                        "chars": "wrong target\n", "yield_time_ms": 250,
                    }),
                )
                .await;
            assert!(wrong_target.is_error, "{}", wrong_target.text_output());
            assert!(
                wrong_target.text_output().contains("session does not belong to target"),
                "{}",
                wrong_target.text_output()
            );
            cluster.daemon_a.restart().await;
            let rejected = remote_exec_test_support::test_helpers::poll_until_ready(
                RECONCILE_TIMEOUT,
                Duration::from_millis(50),
                || async {
                    let result = cluster
                        .broker
                        .raw_call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "session_id": session_id, "chars": "stale input\n", "yield_time_ms": 250,
                            }),
                        )
                        .await;
                    assert!(result.is_error, "{}", result.text_output());
                    if result.structured_content["error"]["code"] == "stdin_closed" {
                        assert!(result.text_output().contains("poll without input"));
                        true
                    } else {
                        false
                    }
                },
                || false,
            )
            .await;
            assert_eq!(rejected, remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready);
            let lost = remote_exec_test_support::test_helpers::poll_until_ready(
                RECONCILE_TIMEOUT,
                Duration::from_millis(50),
                || async {
                    let result = cluster
                        .broker
                        .raw_call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "session_id": session_id, "chars": "", "yield_time_ms": 250,
                            }),
                        )
                        .await;
                    assert_ne!(
                        result.structured_content["error"]["code"],
                        "unknown_session",
                        "{}",
                        result.text_output()
                    );
                    !result.is_error && result.structured_content["status"] == "lost"
                },
                || false,
            )
            .await;
            assert_eq!(
                lost,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );
            assert_eq!(std::fs::read_to_string(&output_path).unwrap(), "retained");
            let metadata: serde_json::Value =
                remote_exec_test_support::store_fixture::transcript_metadata(
                    &output_path.with_extension("tlv"),
                )
                .unwrap();
            assert_eq!(metadata["seal"]["completion"]["kind"], "source_lost");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn broker_restart_resumes_running_exec_session_from_delivered_offset() {
    within(
        Duration::from_secs(90),
        "broker_restart_resumes_running_exec_session_from_delivered_offset",
        async {
            let mut cluster =
                support::spawn_mux_cluster_with_extra_config("local = \"builder-a\"\n").await;
            let started = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": "local",
                        "cmd": "sleep 1; printf first; sleep 1; printf second; sleep 300",
                        "yield_time_ms": 250
                    }),
                )
                .await;
            let session_id = started.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_string();
            let output_path = started.structured_content["output_path"]
                .as_str()
                .expect("remote transcript path")
                .to_string();

            let first = remote_exec_test_support::test_helpers::poll_until_ready(
                RECONCILE_TIMEOUT,
                Duration::from_millis(100),
                || async {
                    let result = cluster
                        .broker
                        .call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "target": "local",
                                "session_id": session_id,
                                "chars": "",
                                "yield_time_ms": 1000
                            }),
                        )
                        .await;
                    result.structured_content["output"]
                        .as_str()
                        .is_some_and(|output| output.contains("first"))
                },
                || false,
            )
            .await;
            assert_eq!(
                first,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );

            let transcript_ready = remote_exec_test_support::test_helpers::poll_until_ready(
                Duration::from_secs(5),
                Duration::from_millis(100),
                || async {
                    std::fs::read_to_string(&output_path)
                        .is_ok_and(|transcript| transcript.contains("second"))
                },
                || false,
            )
            .await;
            assert_eq!(
                transcript_ready,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );

            cluster.broker.restart().await;

            let second = remote_exec_test_support::test_helpers::poll_until_ready(
                RECONCILE_TIMEOUT,
                Duration::from_millis(100),
                || async {
                    let result = cluster
                        .broker
                        .call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "target": "local",
                                "session_id": session_id,
                                "chars": "",
                                "yield_time_ms": 1000
                            }),
                        )
                        .await;
                    result.structured_content["output"]
                        .as_str()
                        .is_some_and(|output| output.contains("second"))
                },
                || false,
            )
            .await;
            assert_eq!(
                second,
                remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
            );
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn broker_mapping_capacity_evicts_oldest_live_session_and_keeps_transcript() {
    within(
        Duration::from_secs(90),
        "broker_mapping_capacity_evicts_oldest_live_session_and_keeps_transcript",
        async {
            let cluster =
                support::spawn_mux_cluster_with_extra_config("max_exec_sessions = 1\n").await;
            let first = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": DEFAULT_TEST_TARGET,
                        "cmd": "printf retained; sleep 300",
                        "yield_time_ms": 250
                    }),
                )
                .await;
            let first_id = first.structured_content["session_id"]
                .as_str()
                .unwrap()
                .to_string();
            let first_path = first.structured_content["output_path"]
                .as_str()
                .unwrap()
                .to_string();

            let second = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": DEFAULT_TEST_TARGET,
                        "cmd": "sleep 300",
                        "yield_time_ms": 250
                    }),
                )
                .await;
            let warnings = second.structured_content["warnings"].as_array().unwrap();
            assert!(warnings.iter().any(|warning| {
                warning["code"] == "exec_session_evicted"
                    && warning["message"]
                        .as_str()
                        .is_some_and(|message| message.contains(&first_id))
            }));
            assert_eq!(std::fs::read_to_string(first_path).unwrap(), "retained");

            let unknown = cluster
                .broker
                .call_tool_error(
                    "write_stdin",
                    serde_json::json!({
                        "target": DEFAULT_TEST_TARGET,
                        "session_id": first_id,
                        "chars": "",
                        "yield_time_ms": 0
                    }),
                )
                .await;
            assert!(unknown.contains("unknown_session"), "{unknown}");
            cluster.shutdown().await;
        },
    )
    .await;
}

#[cfg(unix)]
#[tokio::test]
async fn daemon_global_and_owner_capacity_preserve_broker_results_when_reclaiming_a_source() {
    within(
        Duration::from_secs(90),
        "daemon_global_and_owner_capacity_preserve_broker_results_when_reclaiming_a_source",
        async {
            for (global, owner) in [(1, 4), (4, 1)] {
                let mut daemon = support::DaemonFixture::spawn_with_session_limits(
                    DEFAULT_TEST_TARGET,
                    global,
                    owner,
                )
                .await;
                let mut other = support::DaemonFixture::spawn("builder-b").await;
                let mut broker = support::BrokerFixture::spawn(&daemon, &other).await;
                let first = broker
                    .call_tool(
                        "exec_command",
                        serde_json::json!({
                            "target": DEFAULT_TEST_TARGET, "cmd": "printf retained; sleep 300",
                            "shell": "/bin/sh", "login": false, "yield_time_ms": 250,
                        }),
                    )
                    .await;
                let id = first.structured_content["session_id"].as_str().unwrap();
                let path = first.structured_content["output_path"].as_str().unwrap();
                let next = broker
                    .call_tool(
                        "exec_command",
                        serde_json::json!({
                            "target": DEFAULT_TEST_TARGET, "cmd": "printf replacement",
                            "shell": "/bin/sh", "login": false, "yield_time_ms": 1000,
                        }),
                    )
                    .await;
                assert_eq!(
                    next.structured_content["output"], "replacement",
                    "global={global}, owner={owner}"
                );
                assert_eq!(next.structured_content["exit_code"], 0);
                assert_eq!(std::fs::read_to_string(path).unwrap(), "retained");
                let history = broker
                    .call_tool(
                        "write_stdin",
                        serde_json::json!({
                            "session_id": id, "chars": "", "yield_time_ms": 1000,
                        }),
                    )
                    .await;
                assert_ne!(history.structured_content["status"], "running");
                assert!(history.structured_content["session_id"].is_null());
                broker.stop().await;
                daemon.stop().await;
                other.stop().await;
            }
        },
    )
    .await;
}

#[tokio::test]
async fn exec_stream_survives_connection_rotation() {
    within(Duration::from_secs(90), "exec_stream_survives_connection_rotation", async {
        let cluster = support::spawn_mux_cluster_with_extra_config(
            "connection_rotate_after_ms = 100\n[liveness]\ninterval_ms = 100\ntimeout_ms = 1000\nmissed_pongs = 3\n",
        )
        .await;
        let started = cluster
            .broker
            .call_tool_when_connected(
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

        let polled = tokio::time::timeout(std::time::Duration::from_secs(20), async {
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
            polled
        })
        .await
        .expect(
            "a ready replacement connection must wake exec recovery without waiting for a retry phase",
        );

        assert_eq!(
            polled.structured_content["exit_code"], 0,
            "last write_stdin response: {:?}\ntext: {}",
            polled.structured_content, polled.text_output()
        );
        let transcript = std::fs::read_to_string(&output_path).unwrap();
        assert_eq!(
            transcript.matches("tick").count(),
            12,
            "unexpected transcript: {transcript}"
        );
        cluster.shutdown().await;
    }).await;
}

#[tokio::test]
async fn write_stdin_input_that_completes_reports_the_exit() {
    within(
        Duration::from_secs(90),
        "write_stdin_input_that_completes_reports_the_exit",
        async {
            let cluster = support::spawn_mux_cluster().await;
            let started = cluster
                .broker
                .call_tool(
                    "exec_command",
                    serde_json::json!({
                        "target": DEFAULT_TEST_TARGET,
                        "cmd": "read line; printf 'got:%s' \"$line\"",
                        "tty": true,
                        "yield_time_ms": 250
                    }),
                )
                .await;
            let session_id = started.structured_content["session_id"]
                .as_str()
                .expect("running session")
                .to_string();
            assert!(started.structured_content["exit_code"].is_null());

            let finished = cluster
                .broker
                .call_tool(
                    "write_stdin",
                    serde_json::json!({
                        "session_id": session_id,
                        "chars": "hello\n",
                        "yield_time_ms": 5000
                    }),
                )
                .await;
            assert!(
                !finished.is_error,
                "write_stdin failed: {}",
                finished.text_output()
            );
            assert_eq!(finished.structured_content["exit_code"], 0);
            assert!(
                finished.structured_content["output"]
                    .as_str()
                    .unwrap_or_default()
                    .contains("got:hello"),
                "unexpected output: {}",
                finished.text_output()
            );
            assert!(finished.structured_content["session_id"].is_null());
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn rotation_defers_while_a_forward_is_open() {
    within(Duration::from_secs(90), "rotation_defers_while_a_forward_is_open", async {
        let cluster = support::spawn_mux_cluster_with_extra_config(
            "connection_rotate_after_ms = 100\n[liveness]\ninterval_ms = 100\ntimeout_ms = 1000\nmissed_pongs = 3\n",
        )
        .await;
        let echo_addr = support::spawn_tcp_echo().await;
        let open = cluster
            .broker
            .call_tool_when_connected(
                "forward_ports",
                serde_json::json!({
                    "action": "open", "listen_side": "local", "connect_side": DEFAULT_TEST_TARGET,
                    "forwards": [{"listen_endpoint": "127.0.0.1:0", "connect_endpoint": echo_addr.to_string(), "protocol": "tcp"}],
                }),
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

        let mut stream = connect_tcp_echo(&listen_endpoint, b"ping").await;

        let active_connections = cluster.daemon_a.connection_count().await;
        let idle_connections = cluster.daemon_b.connection_count().await;
        // The same maintenance scan visits both targets. Two new B links
        // require a full link-age interval after this snapshot, so A must
        // also be due when the later scan preserves its live forward.
        wait_for_value(
            IO_TIMEOUT,
            "maintenance rotated the idle sibling target",
            || cluster.daemon_b.connection_count(),
            |count| *count >= idle_connections + 2,
        )
        .await;
        assert_eq!(
            cluster.daemon_a.connection_count().await,
            active_connections
        );
        tcp_echo(&mut stream, b"pong").await;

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
        for obsolete in ["status", "listen_state", "connect_state", "limits"] {
            assert!(
                listed.structured_content["forwards"][0]
                    .get(obsolete)
                    .is_none()
            );
        }
        cluster.shutdown().await;
    }).await;
}

#[cfg(unix)]
#[tokio::test]
async fn replay_window_gap_is_reported_after_an_outage() {
    within(Duration::from_secs(90), "replay_window_gap_is_reported_after_an_outage", async {
        let mut cluster =
            support::spawn_mux_cluster_with_replay_window("connection_rotate_after_ms = 0\n", 16).await;
        let emit = cluster.daemon_a.workdir.join("emit");
        let finish = cluster.daemon_a.workdir.join("finish");
        let started = cluster.broker.call_tool("exec_command", serde_json::json!({
            "target": DEFAULT_TEST_TARGET,
            "cmd": format!("printf start; while [ ! -f '{}' ]; do sleep 0.02; done; head -c 200 /dev/zero | tr '\\0' x; while [ ! -f '{}' ]; do sleep 0.02; done", emit.display(), finish.display()),
            "shell":"/bin/sh", "login":false, "yield_time_ms":250,
        })).await;
        let session_id = started.structured_content["session_id"]
            .as_str()
            .unwrap()
            .to_string();
        let output_path = started.structured_content["output_path"]
            .as_str()
            .unwrap()
            .to_string();
        let sessions_path = cluster.broker._tempdir.path().join("state/sessions.tlv");
        wait_for_value(
            IO_TIMEOUT,
            "initial output archived before disconnect",
            || async {
                let stored = remote_exec_test_support::store_fixture::sessions(
                    &tokio::fs::read(&sessions_path).await.unwrap(),
                )
                .unwrap();
                stored["sessions"][&session_id].clone()
            },
            |record| {
                record["captured_through"]
                    .as_u64()
                    .is_some_and(|offset| offset >= 5)
            },
        )
        .await;
        assert!(
            std::fs::read_to_string(&output_path)
                .unwrap()
                .contains("start")
        );
        let replay_path = remote_exec_test_support::replay::only_file(
            &cluster.daemon_a.workdir.parent().unwrap().join("exec-replay"),
        );

        cluster.daemon_a.stop_proxy();
        std::fs::write(emit, b"emit").unwrap();
        // Replay is private circular storage. All 19 physical bytes becoming x
        // proves capture actually wrote beyond the configured 16-byte window.
        // Resume takes the same replay lock after append and its trim complete.
        wait_for_value(
            IO_TIMEOUT,
            "daemon captured output beyond the replay window",
            || async { tokio::fs::read(&replay_path).await.unwrap_or_default() },
            |bytes| bytes.len() == 19 && bytes.iter().all(|byte| *byte == b'x'),
        )
        .await;
        cluster.daemon_a.start_proxy().await;
        std::fs::write(finish, b"finish").unwrap();

        let mut saw_gap = false;
        let mut collected = String::new();
        let last = within(
            RECONCILE_TIMEOUT,
            "exec replay completed after reconnect",
            async {
                loop {
                    let result = cluster
                        .broker
                        .call_tool(
                            "write_stdin",
                            serde_json::json!({
                                "session_id":session_id, "target":DEFAULT_TEST_TARGET,
                                "chars":"", "yield_time_ms":500,
                            }),
                        )
                        .await;
                    saw_gap |= result.structured_content["gap"].as_bool() == Some(true);
                    if let Some(output) = result.structured_content["output"].as_str() {
                        collected.push_str(output);
                    }
                    if result.structured_content["exit_code"].as_i64() == Some(0) {
                        break result;
                    }
                }
            },
        )
        .await;
        assert!(
            saw_gap,
            "expected replay gap; last={:?} collected={collected:?}",
            last.structured_content
        );
        assert!(
            last.structured_content["earliest_offset"]
                .as_u64()
                .is_some_and(|offset| offset > 5),
            "{:?}",
            last.structured_content
        );
        assert!(
            std::fs::read_to_string(&output_path)
                .unwrap()
                .contains("start")
        );
        cluster.shutdown().await;
    }).await;
}

#[tokio::test]
async fn local_relay_archives_on_the_local_endpoint() {
    within(
        Duration::from_secs(90),
        "local_relay_archives_on_the_local_endpoint",
        async {
            let cluster =
                support::spawn_mux_cluster_with_extra_config("local = \"builder-a\"\n").await;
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
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn daemon_restart_keeps_identity_and_changes_instance() {
    within(
        Duration::from_secs(90),
        "daemon_restart_keeps_identity_and_changes_instance",
        async {
            let mut cluster = support::spawn_mux_cluster().await;
            let before = cluster.daemon_a.target_info().await;
            cluster.daemon_a.restart().await;
            let after = cluster.daemon_a.target_info().await;
            assert_eq!(before.daemon_id, after.daemon_id);
            assert_ne!(before.daemon_instance_id, after.daemon_instance_id);
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn mux_forward_recovers_after_transport_loss_with_an_active_stream() {
    within(
        Duration::from_secs(90),
        "mux_forward_recovers_after_transport_loss_with_an_active_stream",
        async {
            let cluster = support::spawn_mux_cluster().await;
            let echo_addr = support::spawn_tcp_echo().await;
            let open = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    DEFAULT_TEST_TARGET,
                    "127.0.0.1:0",
                    &echo_addr.to_string(),
                )
                .await;
            let listen_endpoint = open.listen_endpoint();

            let mut active = connect_tcp_echo(&listen_endpoint, b"before-loss").await;

            cluster.daemon_a.drop_connections().await;

            let mut byte = [0u8; 1];
            let read = tokio::time::timeout(Duration::from_secs(5), active.read(&mut byte))
                .await
                .expect("active forwarded stream should close when the link drops");
            support::assert_stream_closed(read, "active forwarded stream");

            drop(wait_tcp_echo(&listen_endpoint, b"after-loss").await);
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn connect_side_link_loss_keeps_the_listen_listener() {
    within(
        Duration::from_secs(90),
        "connect_side_link_loss_keeps_the_listen_listener",
        async {
            let mut cluster = support::spawn_mux_cluster().await;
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

            let before = connect_tcp_echo(&listen_endpoint, b"before").await;
            drop(before);

            cluster.daemon_b.stop_proxy();
            cluster.daemon_b.drop_connections().await;

            let entry = wait_for_value(
                IO_TIMEOUT,
                "forward reconnecting phase",
                || async {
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
                    listed.structured_content["forwards"][0].clone()
                },
                |entry| entry["phase"] == "reconnecting",
            )
            .await;
            assert!(entry.get("listen_state").is_none(), "{entry}");
            assert!(entry.get("connect_state").is_none(), "{entry}");

            let probe = tokio::time::timeout(
                Duration::from_secs(2),
                tokio::net::TcpStream::connect(&listen_endpoint),
            )
            .await
            .expect("listener should remain bound while the connect link is down")
            .expect("listener should accept while the connect link is down");
            drop(probe);

            cluster.daemon_b.start_proxy().await;

            drop(wait_tcp_echo(&listen_endpoint, b"after").await);
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn connect_side_link_loss_recovers_udp_forward() {
    within(
        Duration::from_secs(90),
        "connect_side_link_loss_recovers_udp_forward",
        async {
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
            let client = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
            let mut buffer = [0u8; 64];

            client
                .send_to(b"udp-before", &listen_endpoint)
                .await
                .unwrap();
            let (read, _) =
                tokio::time::timeout(Duration::from_secs(2), client.recv_from(&mut buffer))
                    .await
                    .expect("initial UDP reply")
                    .unwrap();
            assert_eq!(&buffer[..read], b"udp-before");

            cluster.daemon_b.drop_connections().await;

            wait_udp_echo(&client, &listen_endpoint, b"udp-after").await;
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn reconnect_queue_does_not_stall_other_forwards_on_the_same_listen_link() {
    within(
        Duration::from_secs(90),
        "reconnect_queue_does_not_stall_other_forwards_on_the_same_listen_link",
        async {
            let mut cluster = support::spawn_mux_cluster().await;
            let echo_b = support::spawn_tcp_echo().await;
            let echo_a = support::spawn_tcp_echo().await;

            let down = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    "builder-b",
                    "127.0.0.1:0",
                    &echo_b.to_string(),
                )
                .await;
            let down_id = down.forward_id();
            let down_listen = down.listen_endpoint();
            let healthy = cluster
                .broker
                .open_tcp_forward(
                    DEFAULT_TEST_TARGET,
                    DEFAULT_TEST_TARGET,
                    "127.0.0.1:0",
                    &echo_a.to_string(),
                )
                .await;
            let healthy_listen = healthy.listen_endpoint();

            let socket = connect_tcp_echo(&healthy_listen, b"before").await;
            drop(socket);

            cluster.daemon_b.stop_proxy();
            cluster.daemon_b.drop_connections().await;
            wait_for_value(
                IO_TIMEOUT,
                "down forward entered reconnecting",
                || async {
                    cluster
                        .broker
                        .call_tool(
                            "forward_ports",
                            serde_json::json!({
                                "action":"list", "forward_ids":[down_id],
                            }),
                        )
                        .await
                        .structured_content["forwards"][0]
                        .clone()
                },
                |entry| entry["phase"] == "reconnecting",
            )
            .await;

            let flooded = within(IO_TIMEOUT, "fill reconnecting listener queue", async {
                let mut streams = Vec::new();
                for _ in 0..80 {
                    if let Ok(stream) = tokio::net::TcpStream::connect(&down_listen).await {
                        streams.push(stream);
                    }
                }
                streams
            })
            .await;

            let _socket = connect_tcp_echo(&healthy_listen, b"after").await;
            drop(flooded);

            cluster.daemon_b.start_proxy().await;
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn close_during_connect_side_outage_releases_the_listener() {
    within(Duration::from_secs(90), "close_during_connect_side_outage_releases_the_listener", async {
        let mut cluster = support::spawn_mux_cluster().await;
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

        let socket = connect_tcp_echo(&listen_endpoint, b"before").await;
        drop(socket);

        cluster.daemon_b.stop_proxy();
        cluster.daemon_b.drop_connections().await;

        let _entry = wait_for_value(
            IO_TIMEOUT,
            "forward reconnecting phase",
            || async {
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
                listed.structured_content["forwards"][0].clone()
            },
            |entry| entry["phase"] == "reconnecting",
        )
        .await;

        let closed = cluster
            .broker
            .raw_call_tool(
                "forward_ports",
                serde_json::json!({
                    "action": "close",
                    "forward_ids": [forward_id]
                }),
            )
            .await;
        if closed.is_error {
            // The caller budget can expire while the owner commits its terminal result.
            assert_eq!(
                closed.structured_content["error"]["code"],
                "request_timeout"
            );
        }
        let terminal = wait_for_value(
            IO_TIMEOUT,
            "forward close terminal",
            || async {
                cluster
                    .broker
                    .call_tool(
                        "forward_ports",
                        serde_json::json!({
                            "action":"list", "forward_ids":[forward_id],
                        }),
                    )
                    .await
            },
            |listed| listed.structured_content["forwards"][0]["phase"] == "failed",
        )
        .await;
        assert_eq!(
            terminal.structured_content["forwards"][0]["error"]["code"],
            "forward_cleanup_unconfirmed"
        );

        drop(wait_listener_released(&listen_endpoint).await);

        // Reconnect recovers normal target operations without reviving or rewriting
        // the failed forward. Actual cleanup is independently owned by that target.
        cluster.daemon_b.start_proxy().await;
        let recovered = cluster.broker.call_tool_when_connected("forward_ports", serde_json::json!({
            "action":"open", "listen_side":"builder-b", "connect_side":"builder-b",
            "forwards":[{"listen_endpoint":"127.0.0.1:0", "connect_endpoint":echo_addr.to_string(), "protocol":"tcp"}]
        })).await;
        let listed = cluster
            .broker
            .call_tool(
                "forward_ports",
                serde_json::json!({
                    "action":"list", "forward_ids":[forward_id],
                }),
            )
            .await;
        assert_eq!(
            listed.structured_content["forwards"],
            terminal.structured_content["forwards"]
        );
        cluster
            .broker
            .call_tool(
                "forward_ports",
                serde_json::json!({"action":"close", "forward_ids":[recovered.forward_id()]}),
            )
            .await;
        cluster.shutdown().await;
    }).await;
}

#[tokio::test]
async fn mux_udp_forward_recovers_after_transport_loss() {
    within(
        Duration::from_secs(90),
        "mux_udp_forward_recovers_after_transport_loss",
        async {
            let cluster = support::spawn_mux_cluster().await;
            let echo_addr = support::spawn_udp_echo().await;
            let open = cluster
                .broker
                .open_udp_forward(
                    DEFAULT_TEST_TARGET,
                    DEFAULT_TEST_TARGET,
                    "127.0.0.1:0",
                    &echo_addr.to_string(),
                )
                .await;
            let listen_endpoint = open.listen_endpoint();
            let client = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();

            client
                .send_to(b"before-loss", &listen_endpoint)
                .await
                .unwrap();
            let mut buffer = [0u8; 64];
            let read = tokio::time::timeout(Duration::from_secs(2), client.recv_from(&mut buffer))
                .await
                .expect("initial UDP reply")
                .unwrap()
                .0;
            assert_eq!(&buffer[..read], b"before-loss");

            cluster.daemon_a.drop_connections().await;

            let after = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
            wait_udp_echo(&after, &listen_endpoint, b"after-loss").await;
            cluster.shutdown().await;
        },
    )
    .await;
}

#[tokio::test]
async fn invalid_target_does_not_evict_a_live_mapping_at_broker_capacity() {
    within(Duration::from_secs(90), "invalid_target_does_not_evict_a_live_mapping_at_broker_capacity", async {
        let cluster = support::spawn_mux_cluster_with_extra_config("max_exec_sessions = 1\n").await;
        let first = cluster.broker.call_tool("exec_command", serde_json::json!({"target":DEFAULT_TEST_TARGET,"cmd":"printf retained; sleep 30","yield_time_ms":1})).await;
        let id = first.structured_content["session_id"].as_str().unwrap();
        let invalid = cluster
            .broker
            .raw_call_tool(
                "exec_command",
                serde_json::json!({"target":"not-configured","cmd":"ignored","yield_time_ms":1}),
            )
            .await;
        assert!(invalid.is_error);
        assert!(invalid.text_output().contains("unknown target"));
        let original = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({"session_id":id,"chars":"","yield_time_ms":1}),
            )
            .await;
        assert_eq!(original.structured_content["status"], "running");
        assert_eq!(original.structured_content["session_id"], id);
        cluster.shutdown().await;
    }).await;
}

#[tokio::test]
async fn unavailable_retirement_does_not_hold_global_admission_for_a_free_slot() {
    within(Duration::from_secs(90), "unavailable_retirement_does_not_hold_global_admission_for_a_free_slot", async {
        use rmcp::model::{CallToolRequest, CallToolRequestParams, ClientRequest};
        let mut cluster = support::spawn_mux_cluster_with_extra_config(
            "max_exec_sessions = 2\nconnection_rotate_after_ms = 0\n",
        )
        .await;
        let old = cluster.broker.call_tool("exec_command", serde_json::json!({"target":DEFAULT_TEST_TARGET,"cmd":"printf old; sleep 30","yield_time_ms":1})).await;
        let old_id = old.structured_content["session_id"].as_str().unwrap();
        let finishing = cluster.broker.call_tool("exec_command", serde_json::json!({"target":"builder-b","cmd":"printf freeing; while [ ! -f release-capacity ]; do sleep 0.02; done","yield_time_ms":1})).await;
        let finishing_id = finishing.structured_content["session_id"].as_str().unwrap();
        cluster.daemon_a.stop_proxy();
        cluster.daemon_a.drop_connections().await;
        let waiting = cluster.broker.client.send_cancellable_request(ClientRequest::CallToolRequest(CallToolRequest::new(CallToolRequestParams::new("remote_exec_command").with_arguments(serde_json::json!({"target":"builder-b","cmd":"printf waiting; sleep 30","yield_time_ms":1}).as_object().unwrap().clone()))), rmcp::service::PeerRequestOptions::no_options()).await.unwrap();
        // Observing persisted retirement does not refresh the victim's LRU.
        // Polling write_stdin here would itself make that mapping newest and race
        // the admission's candidate selection.
        let config =
            remote_exec_broker::BrokerConfig::load(cluster.broker._tempdir.path().join("broker.toml"))
                .await
                .unwrap();
        let sessions_file = config.state_dir().join("sessions.tlv");
        let claimed = remote_exec_test_support::test_helpers::poll_until_ready(
            Duration::from_millis(1500),
            Duration::from_millis(10),
            || async {
                tokio::fs::read(&sessions_file)
                    .await
                    .ok()
                    .and_then(|bytes| remote_exec_test_support::store_fixture::sessions(&bytes).ok())
                    .is_some_and(|store| store["sessions"][old_id]["intent"] == "capacity_evicted")
            },
            || false,
        )
        .await;
        assert_eq!(
            claimed,
            remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
        );
        std::fs::write(
            cluster.daemon_b.workdir.join("release-capacity"),
            b"release",
        )
        .unwrap();
        let finished = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({"session_id":finishing_id,"chars":"","yield_time_ms":1000}),
            )
            .await;
        assert_eq!(finished.structured_content["status"], "exited");
        let admitted = tokio::time::timeout(Duration::from_secs(3), cluster.broker.call_tool("exec_command", serde_json::json!({"target":"builder-b","cmd":"printf free; sleep 30","yield_time_ms":1}))).await.expect("one offline retirement held global admission despite a free mapping slot");
        assert_eq!(admitted.structured_content["status"], "running");
        waiting
            .cancel(Some("stop waiting for offline retirement".into()))
            .await
            .unwrap();
        cluster.daemon_a.start_proxy().await;
        cluster.shutdown().await;
    }).await;
}

#[cfg(unix)]
#[tokio::test]
async fn removed_exec_endpoint_after_restart_returns_lost_with_its_saved_output() {
    within(Duration::from_secs(90), "removed_exec_endpoint_after_restart_returns_lost_with_its_saved_output", async {
        let mut cluster = support::spawn_mux_cluster().await;
        let started = cluster
            .broker
            .call_tool(
                "exec_command",
                serde_json::json!({
                    "target": DEFAULT_TEST_TARGET, "cmd":"printf saved; sleep 30", "yield_time_ms":250,
                }),
            )
            .await;
        let session_id = started.structured_content["session_id"].as_str().unwrap();
        let output_path = started.structured_content["output_path"].as_str().unwrap();
        let config_path = cluster.broker._tempdir.path().join("broker.toml");
        let mut config: toml::Value =
            toml::from_str(&std::fs::read_to_string(&config_path).unwrap()).unwrap();
        config["targets"]
            .as_table_mut()
            .unwrap()
            .remove(DEFAULT_TEST_TARGET);
        std::fs::write(&config_path, toml::to_string(&config).unwrap()).unwrap();
        cluster.broker.restart().await;
        let rejected = cluster.broker.raw_call_tool(
            "write_stdin", serde_json::json!({
                "session_id": session_id, "chars": "stale input", "yield_time_ms": 250,
            }),
        ).await;
        assert!(rejected.is_error, "{}", rejected.text_output());
        assert_eq!(rejected.structured_content["error"]["code"], "stdin_closed", "{}", rejected.text_output());
        let lost = cluster
            .broker
            .call_tool(
                "write_stdin",
                serde_json::json!({
                    "session_id":session_id,"chars":"","yield_time_ms":250,
                }),
            )
            .await;
        assert_eq!(lost.structured_content["status"], "lost");
        assert_eq!(lost.structured_content["error"]["code"], "unavailable");
        assert_eq!(lost.structured_content["next_offset"], 5);
        assert_eq!(std::fs::read_to_string(output_path).unwrap(), "saved");
        let metadata: serde_json::Value = remote_exec_test_support::store_fixture::transcript_metadata(
            &std::path::Path::new(output_path).with_extension("tlv"),
        )
        .unwrap();
        assert_eq!(
            metadata["seal"]["completion"]["value"]["reason"],
            "endpoint_removed"
        );
        cluster.shutdown().await;
    }).await;
}
