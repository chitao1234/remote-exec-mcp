#[path = "support/mod.rs"]
mod support;

use std::time::Duration;

use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{ExecCommandInput, WriteStdinInput};
use remote_exec_proto::public::{ForwardPortProtocol, ForwardPortsInput};
use support::cpp_daemon::{
    CPP_MUX_TARGET_A, CPP_MUX_TARGET_B, CppDaemonBrokerFixture, CppMuxPairBrokerFixture,
    CrashableCppDaemonBrokerFixture, wait_for_forward_ready,
};
use support::{assert_stream_closed, spawn_tcp_echo, spawn_udp_echo};
use tokio::io::{AsyncReadExt, AsyncWriteExt};

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn broker_forwards_ports_through_real_cpp_daemon_and_handles_port_conflicts() {
    let fixture = CppDaemonBrokerFixture::spawn().await;
    let echo_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let (mut stream, _) = match echo_listener.accept().await {
                Ok(value) => value,
                Err(_) => return,
            };
            tokio::spawn(async move {
                let mut buf = [0u8; 1024];
                loop {
                    let read = match stream.read(&mut buf).await {
                        Ok(0) => return,
                        Ok(read) => read,
                        Err(_) => return,
                    };
                    if stream.write_all(&buf[..read]).await.is_err() {
                        return;
                    }
                }
            });
        }
    });

    let open = fixture.open_tcp_forward(&echo_addr.to_string()).await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    assert_eq!(opened["phase"], "ready");
    assert!(opened.get("listen_state").is_none());
    assert!(opened.get("connect_state").is_none());
    let opened_forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let opened_listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut stream = tokio::net::TcpStream::connect(&opened_listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"cpp-forward").await.unwrap();
    let mut echoed = [0u8; 11];
    stream.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"cpp-forward");

    let occupied = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let occupied_addr = occupied.local_addr().unwrap();
    let occupied_open = fixture
        .client
        .call_tool(
            "forward_ports",
            &ForwardPortsInput::Open {
                listen_side: "builder-cpp".to_string(),
                connect_side: "local".to_string(),
                forwards: vec![remote_exec_proto::public::ForwardPortSpec {
                    listen_endpoint: occupied_addr.to_string(),
                    connect_endpoint: echo_addr.to_string(),
                    protocol: ForwardPortProtocol::Tcp,
                }],
            },
        )
        .await
        .unwrap();
    assert!(occupied_open.is_error, "expected occupied port failure");
    assert_eq!(
        occupied_open.structured_content["error"]["code"],
        "port_in_use"
    );
    assert_eq!(
        occupied_open.structured_content["error"]["kind"],
        "conflict"
    );
    assert_eq!(
        occupied_open.structured_content["error"]["details"]["address_in_use"],
        occupied_addr.to_string()
    );

    let close = fixture.close_forward(opened_forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    assert_eq!(close.structured_content["forwards"][0]["phase"], "closed");
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn list_targets_reports_version_checked_port_forward_support_for_real_cpp_daemon() {
    let fixture = CppDaemonBrokerFixture::spawn().await;
    let result = fixture
        .client
        .call_tool("list_targets", &serde_json::json!({}))
        .await
        .unwrap();
    assert!(
        !result.is_error,
        "list_targets failed: {}",
        result.text_output
    );
    assert_eq!(result.structured_content["targets"][0]["healthy"], true);
    let version = result.structured_content["targets"][0]["daemon_info"]["daemon_version"]
        .as_str()
        .expect("C++ daemon version should be reported through MCP");
    let (_, metadata) = version
        .split_once('+')
        .expect("C++ daemon version should include build metadata");
    let date = if let Some(revision_and_date) = metadata.strip_prefix('g') {
        let (revision, date) = revision_and_date
            .split_once('.')
            .expect("Git build metadata should include the UTC build date");
        assert!(revision.len() >= 12 && revision.bytes().all(|byte| byte.is_ascii_hexdigit()));
        date
    } else {
        metadata
    };
    assert!(date.len() == 8 && date.bytes().all(|byte| byte.is_ascii_digit()));
    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_port_forward"],
        true
    );
    assert!(
        result.structured_content["targets"][0]["daemon_info"]
            .get("port_forward_protocol_version")
            .is_none()
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn daemon_capacity_evicts_its_live_owner_without_deleting_broker_history() {
    for (global, owner) in [(2, 8), (8, 2)] {
        let fixture = CppDaemonBrokerFixture::spawn_mux_with_daemon_config(&format!(
            "max_open_sessions = {global}\nmax_sessions_per_broker = {owner}\n\
yield_time_exec_command_default_ms = 1\n\
yield_time_exec_command_max_ms = 1000\n\
yield_time_exec_command_min_ms = 1\n\
yield_time_write_stdin_poll_default_ms = 1\n\
yield_time_write_stdin_poll_max_ms = 1000\n\
yield_time_write_stdin_poll_min_ms = 1\n\
yield_time_write_stdin_input_default_ms = 1\n\
yield_time_write_stdin_input_max_ms = 1000\n\
yield_time_write_stdin_input_min_ms = 1\n"
        ))
        .await;

        let history = fixture
            .client
            .call_tool("exec_command", &exec_request("printf history; sleep 1"))
            .await
            .unwrap();
        assert!(!history.is_error, "{}", history.text_output);
        let history_id = history.structured_content["session_id"]
            .as_str()
            .expect("history starts running")
            .to_owned();
        let history_path = history.structured_content["output_path"].as_str().unwrap();
        let archived = support::test_helpers::poll_until_ready(
            Duration::from_millis(1500),
            Duration::from_millis(10),
            || async {
                remote_exec_test_support::store_fixture::transcript_metadata(
                    &std::path::Path::new(history_path).with_extension("tlv"),
                )
                .ok()
                .is_some_and(|metadata| {
                    metadata["seal"]["completion"]["kind"] == "captured"
                        && metadata["seal"]["completion"]["value"]["outcome"]["kind"] == "exited"
                })
            },
            || false,
        )
        .await;
        assert_eq!(archived, support::test_helpers::ReadinessWaitOutcome::Ready);

        let first = fixture
            .client
            .call_tool(
                "exec_command",
                &exec_request(&session_limit_command("first")),
            )
            .await
            .unwrap();
        assert!(!first.is_error, "first exec failed: {}", first.text_output);
        let first_session_id = first.structured_content["session_id"]
            .as_str()
            .unwrap()
            .to_string();
        let first_output_path = first.structured_content["output_path"]
            .as_str()
            .unwrap()
            .to_string();

        let second = fixture
            .client
            .call_tool(
                "exec_command",
                &exec_request(&session_limit_command("second")),
            )
            .await
            .unwrap();
        assert!(
            !second.is_error,
            "second exec failed: {}",
            second.text_output
        );
        let second_session_id = second.structured_content["session_id"]
            .as_str()
            .unwrap()
            .to_string();

        let third = fixture
            .client
            .call_tool(
                "exec_command",
                &exec_request(&session_limit_command("third")),
            )
            .await
            .unwrap();
        assert!(
            !third.is_error,
            "daemon should retire its own oldest live session and admit the new exec: {} ({:?})",
            third.text_output, third.structured_content
        );
        assert!(
            third
                .structured_content
                .get("warnings")
                .and_then(serde_json::Value::as_array)
                .is_none_or(|warnings| warnings
                    .iter()
                    .all(|warning| warning["code"] != "exec_session_evicted")),
            "daemon pressure must not delete broker mappings"
        );
        let history = fixture
            .client
            .call_tool("write_stdin", &poll_request(&history_id))
            .await
            .unwrap();
        assert!(
            !history.is_error,
            "unread finished history was lost: {}",
            history.text_output
        );
        assert_eq!(history.structured_content["status"], "exited");
        assert_eq!(history.structured_content["exit_code"], 0);
        assert!(
            std::fs::read_to_string(first_output_path)
                .unwrap()
                .contains("first"),
            "daemon retirement should retain the archived transcript"
        );

        let first_poll = fixture
            .client
            .call_tool("write_stdin", &poll_request(&first_session_id))
            .await
            .unwrap();
        assert!(
            !first_poll.is_error,
            "daemon-retired session should retain its broker outcome: {}",
            first_poll.text_output
        );
        assert_ne!(first_poll.structured_content["status"], "running");
        assert!(first_poll.structured_content["session_id"].is_null());

        let second_poll = fixture
            .client
            .call_tool("write_stdin", &poll_request(&second_session_id))
            .await
            .unwrap();
        assert!(
            !second_poll.is_error,
            "second poll failed: {}",
            second_poll.text_output
        );
        assert_eq!(second_poll.structured_content["target"], "builder-cpp");
        fixture.shutdown().await;
    }
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn broker_forwards_udp_datagrams_through_real_cpp_daemon_full_duplex() {
    let fixture = CppDaemonBrokerFixture::spawn().await;
    let echo_socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_socket.local_addr().unwrap();
    tokio::spawn(async move {
        let mut buf = [0u8; 1024];
        for _ in 0..2 {
            let (read, peer) = match echo_socket.recv_from(&mut buf).await {
                Ok(value) => value,
                Err(_) => return,
            };
            if echo_socket.send_to(&buf[..read], peer).await.is_err() {
                return;
            }
        }
    });

    let open = fixture
        .open_forward(
            "builder-cpp",
            "local",
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Udp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let forward_id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

    let client_a = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let client_b = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    client_a
        .send_to(b"cpp-udp-a", &listen_endpoint)
        .await
        .unwrap();
    client_b
        .send_to(b"cpp-udp-b", &listen_endpoint)
        .await
        .unwrap();

    let mut buf = [0u8; 1024];
    let read_a = tokio::time::timeout(Duration::from_secs(5), client_a.recv(&mut buf))
        .await
        .expect("client a should receive udp reply")
        .unwrap();
    assert_eq!(&buf[..read_a], b"cpp-udp-a");
    let read_b = tokio::time::timeout(Duration::from_secs(5), client_b.recv(&mut buf))
        .await
        .expect("client b should receive udp reply")
        .unwrap();
    assert_eq!(&buf[..read_b], b"cpp-udp-b");

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    assert_eq!(close.structured_content["forwards"][0]["phase"], "closed");
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_between_two_daemons_relays_and_half_closes() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;

    let echo_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let (mut stream, _) = match echo_listener.accept().await {
                Ok(value) => value,
                Err(_) => return,
            };
            tokio::spawn(async move {
                let mut total = 0usize;
                let mut buf = [0u8; 1024];
                loop {
                    let read = match stream.read(&mut buf).await {
                        Ok(0) => break,
                        Ok(read) => read,
                        Err(_) => return,
                    };
                    total += read;
                    if stream.write_all(&buf[..read]).await.is_err() {
                        return;
                    }
                }
                let summary = format!("bye:{total}");
                let _ = stream.write_all(summary.as_bytes()).await;
            });
        }
    });

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    assert_eq!(opened["phase"], "ready");
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();
    assert_ne!(listen_endpoint, "127.0.0.1:0");

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"mux-hello").await.unwrap();
    let mut echoed = [0u8; 9];
    tokio::time::timeout(Duration::from_secs(5), stream.read_exact(&mut echoed))
        .await
        .expect("mux tcp echo timed out")
        .unwrap();
    assert_eq!(&echoed, b"mux-hello");

    stream.shutdown().await.unwrap();
    let mut summary = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), stream.read_to_end(&mut summary))
        .await
        .expect("mux tcp half-close timed out")
        .unwrap();
    assert_eq!(summary, b"bye:9");

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    assert_eq!(close.structured_content["forwards"][0]["phase"], "closed");
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_on_the_same_daemon_relays() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;

    let echo_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let (mut stream, _) = match echo_listener.accept().await {
                Ok(value) => value,
                Err(_) => return,
            };
            tokio::spawn(async move {
                let mut buf = [0u8; 1024];
                loop {
                    let read = match stream.read(&mut buf).await {
                        Ok(0) => return,
                        Ok(read) => read,
                        Err(_) => return,
                    };
                    if stream.write_all(&buf[..read]).await.is_err() {
                        return;
                    }
                }
            });
        }
    });

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_A,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"same-cpp").await.unwrap();
    let mut echoed = [0u8; 8];
    tokio::time::timeout(Duration::from_secs(5), stream.read_exact(&mut echoed))
        .await
        .expect("same-daemon cpp echo timed out")
        .unwrap();
    assert_eq!(&echoed, b"same-cpp");

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_udp_forward_between_two_daemons_relays_datagrams() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;

    let echo_socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_socket.local_addr().unwrap();
    tokio::spawn(async move {
        let mut buf = [0u8; 1024];
        loop {
            let (read, peer) = match echo_socket.recv_from(&mut buf).await {
                Ok(value) => value,
                Err(_) => return,
            };
            if echo_socket.send_to(&buf[..read], peer).await.is_err() {
                return;
            }
        }
    });

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Udp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let forward_id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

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

    let mut buf = [0u8; 1024];
    let read_a = tokio::time::timeout(Duration::from_secs(5), client_a.recv(&mut buf))
        .await
        .expect("client a should receive mux udp reply")
        .unwrap();
    assert_eq!(&buf[..read_a], b"mux-udp-a");
    let read_b = tokio::time::timeout(Duration::from_secs(5), client_b.recv(&mut buf))
        .await
        .expect("client b should receive mux udp reply")
        .unwrap();
    assert_eq!(&buf[..read_b], b"mux-udp-b");

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    assert_eq!(close.structured_content["forwards"][0]["phase"], "closed");
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_rejects_streams_at_daemon_limit() {
    let fixture = CppMuxPairBrokerFixture::spawn_with_extra_config(
        "port_forward_max_active_tcp_streams = 1\n",
        "",
    )
    .await;

    let echo_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let (mut stream, _) = match echo_listener.accept().await {
                Ok(value) => value,
                Err(_) => return,
            };
            tokio::spawn(async move {
                let mut buf = [0u8; 1024];
                loop {
                    let read = match stream.read(&mut buf).await {
                        Ok(0) => return,
                        Ok(read) => read,
                        Err(_) => return,
                    };
                    if stream.write_all(&buf[..read]).await.is_err() {
                        return;
                    }
                }
            });
        }
    });

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let forward_id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

    let mut first = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    first.write_all(b"one").await.unwrap();
    let mut echoed = [0u8; 3];
    tokio::time::timeout(Duration::from_secs(5), first.read_exact(&mut echoed))
        .await
        .expect("first stream should relay")
        .unwrap();
    assert_eq!(&echoed, b"one");

    let mut rejected = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    let _ = rejected.write_all(b"two").await;
    let mut buffer = [0u8; 1];
    match tokio::time::timeout(Duration::from_secs(2), rejected.read(&mut buffer)).await {
        Ok(Ok(0)) | Ok(Err(_)) => {}
        Ok(Ok(read)) => panic!("stream over the daemon cap relayed {read} bytes"),
        Err(_) => panic!("stream over the daemon cap was not rejected"),
    }

    drop(first);
    let mut recovered = false;
    for _ in 0..40 {
        let Ok(mut stream) = tokio::net::TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"three").await.is_err() {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        }
        let mut echoed = [0u8; 5];
        match tokio::time::timeout(Duration::from_millis(500), stream.read_exact(&mut echoed)).await
        {
            Ok(Ok(_)) if &echoed == b"three" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "stream capacity did not return after the relay closed"
    );

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_udp_forward_reuses_bounded_peer_capacity_with_lru_eviction() {
    let fixture =
        CppMuxPairBrokerFixture::spawn_with_extra_config("", "port_forward_max_udp_binds = 1\n")
            .await;

    let echo_socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let echo_addr = echo_socket.local_addr().unwrap();
    tokio::spawn(async move {
        let mut buf = [0u8; 1024];
        loop {
            let (read, peer) = match echo_socket.recv_from(&mut buf).await {
                Ok(value) => value,
                Err(_) => return,
            };
            if echo_socket.send_to(&buf[..read], peer).await.is_err() {
                return;
            }
        }
    });

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Udp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let forward_id = open.structured_content["forwards"][0]["forward_id"]
        .as_str()
        .unwrap()
        .to_string();
    let listen_endpoint = open.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

    let first = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    first.send_to(b"peer-one", &listen_endpoint).await.unwrap();
    let mut buf = [0u8; 1024];
    let read = tokio::time::timeout(Duration::from_secs(5), first.recv(&mut buf))
        .await
        .expect("first UDP peer should relay")
        .unwrap();
    assert_eq!(&buf[..read], b"peer-one");

    let second = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    // The connector holds one peer at a time. Each completed exchange makes
    // that peer idle, so another source can replace it; an evicted source must
    // also be able to return without leaking or exhausting the same one slot.
    for (peer, payload) in [
        (&second, b"peer-two".as_slice()),
        (&first, b"peer-one-again".as_slice()),
        (&second, b"peer-two-again".as_slice()),
        (&first, b"peer-one-final".as_slice()),
    ] {
        peer.send_to(payload, &listen_endpoint).await.unwrap();
        let read = tokio::time::timeout(Duration::from_secs(5), peer.recv(&mut buf))
            .await
            .expect("the bounded UDP peer slot must admit a new or previously evicted source")
            .unwrap();
        assert_eq!(&buf[..read], payload);
    }

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_recovers_on_the_same_listener_after_link_drop() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_tcp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut before = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    before.write_all(b"before-drop").await.unwrap();
    let mut echoed = [0u8; 11];
    tokio::time::timeout(Duration::from_secs(5), before.read_exact(&mut echoed))
        .await
        .expect("initial forward should relay")
        .unwrap();
    assert_eq!(&echoed, b"before-drop");
    drop(before);

    fixture.drop_connections().await;
    let entry = wait_for_forward_ready(&fixture.client, &forward_id, Duration::from_secs(20)).await;
    assert_eq!(entry["phase"], "ready");
    assert_eq!(entry["listen_endpoint"], listen_endpoint);

    let mut recovered = false;
    for _ in 0..100 {
        let Ok(mut stream) = tokio::net::TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"after-drop").await.is_err() {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        }
        let mut echoed = [0u8; 10];
        match tokio::time::timeout(Duration::from_secs(1), stream.read_exact(&mut echoed)).await {
            Ok(Ok(_)) if &echoed == b"after-drop" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "forward did not relay after the broker-daemon link recovered"
    );

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_udp_forward_recovers_on_the_same_listener_after_link_drop() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_udp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Udp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let before = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    before
        .send_to(b"before-drop", &listen_endpoint)
        .await
        .unwrap();
    let mut buffer = [0u8; 1024];
    let read = tokio::time::timeout(Duration::from_secs(5), before.recv(&mut buffer))
        .await
        .expect("initial UDP forward should relay")
        .unwrap();
    assert_eq!(&buffer[..read], b"before-drop");

    fixture.drop_connections().await;
    let entry = wait_for_forward_ready(&fixture.client, &forward_id, Duration::from_secs(20)).await;
    assert_eq!(entry["phase"], "ready");
    assert_eq!(entry["listen_endpoint"], listen_endpoint);

    let after = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut recovered = false;
    for _ in 0..100 {
        after
            .send_to(b"after-drop", listen_endpoint.as_str())
            .await
            .unwrap();
        match tokio::time::timeout(Duration::from_millis(200), after.recv(&mut buffer)).await {
            Ok(Ok(read)) if &buffer[..read] == b"after-drop" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "UDP forward did not relay after the broker-daemon link recovered"
    );

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_resets_active_streams_on_link_drop() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_tcp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut active = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    active.write_all(b"hold").await.unwrap();
    let mut echoed = [0u8; 4];
    tokio::time::timeout(Duration::from_secs(5), active.read_exact(&mut echoed))
        .await
        .expect("active forward should relay")
        .unwrap();
    assert_eq!(&echoed, b"hold");

    fixture.drop_connections().await;
    let mut byte = [0u8; 1];
    let read = tokio::time::timeout(Duration::from_secs(5), active.read(&mut byte))
        .await
        .expect("active forwarded stream should close when the link drops");
    assert_stream_closed(read, "active forwarded stream");

    wait_for_forward_ready(&fixture.client, &forward_id, Duration::from_secs(20)).await;
    let mut recovered = false;
    for _ in 0..100 {
        let Ok(mut stream) = tokio::net::TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"fresh").await.is_err() {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        }
        let mut echoed = [0u8; 5];
        match tokio::time::timeout(Duration::from_secs(1), stream.read_exact(&mut echoed)).await {
            Ok(Ok(_)) if &echoed == b"fresh" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "fresh streams did not relay after the link recovered"
    );

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_connect_side_link_loss_keeps_the_listen_listener() {
    let mut fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_tcp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut before = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    before.write_all(b"before").await.unwrap();
    let mut echoed = [0u8; 6];
    tokio::time::timeout(Duration::from_secs(5), before.read_exact(&mut echoed))
        .await
        .expect("initial forward should relay")
        .unwrap();
    assert_eq!(&echoed, b"before");
    drop(before);

    fixture.stop_target_proxy(1);
    fixture.drop_target_connections(1).await;

    let started = std::time::Instant::now();
    loop {
        let listed = fixture
            .client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::List {
                    listen_side: None,
                    connect_side: None,
                    forward_ids: vec![ForwardId::new(forward_id.clone())],
                },
            )
            .await
            .unwrap();
        let entry = &listed.structured_content["forwards"][0];
        if entry["phase"] == "reconnecting" {
            assert_eq!(entry["forward_id"], forward_id, "{entry}");
            assert_eq!(entry["listen_endpoint"], listen_endpoint, "{entry}");
            assert_eq!(entry["error"]["code"], "forward_unavailable", "{entry}");
            assert_eq!(entry["error"]["retryable"], true, "{entry}");
            break;
        }
        assert!(
            started.elapsed() < Duration::from_secs(10),
            "forward did not enter reconnecting: {entry}"
        );
        tokio::time::sleep(Duration::from_millis(25)).await;
    }

    let probe = tokio::time::timeout(
        Duration::from_secs(2),
        tokio::net::TcpStream::connect(&listen_endpoint),
    )
    .await
    .expect("listener should remain bound while the connect link is down")
    .expect("listener should accept while the connect link is down");
    drop(probe);

    fixture.start_target_proxy(1).await;
    wait_for_forward_ready(&fixture.client, &forward_id, Duration::from_secs(20)).await;

    let mut recovered = false;
    for _ in 0..100 {
        let Ok(mut stream) = tokio::net::TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"after").await.is_err() {
            tokio::time::sleep(Duration::from_millis(25)).await;
            continue;
        }
        let mut echoed = [0u8; 5];
        match tokio::time::timeout(Duration::from_secs(1), stream.read_exact(&mut echoed)).await {
            Ok(Ok(_)) if &echoed == b"after" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "forward did not recover after connect-side link loss"
    );

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_connect_side_link_loss_recovers_udp_forward() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_udp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Udp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let client = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut buffer = [0u8; 1024];
    client
        .send_to(b"udp-before", &listen_endpoint)
        .await
        .unwrap();
    let read = tokio::time::timeout(Duration::from_secs(5), client.recv(&mut buffer))
        .await
        .expect("initial UDP forward should relay")
        .unwrap();
    assert_eq!(&buffer[..read], b"udp-before");

    fixture.drop_target_connections(1).await;

    let started = std::time::Instant::now();
    loop {
        client
            .send_to(b"udp-after", listen_endpoint.as_str())
            .await
            .unwrap();
        match tokio::time::timeout(Duration::from_millis(500), client.recv(&mut buffer)).await {
            Ok(Ok(read)) if &buffer[..read] == b"udp-after" => break,
            _ => {}
        }
        assert!(
            started.elapsed() < Duration::from_secs(20),
            "UDP forward did not recover after connect-side link loss"
        );
    }

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_reconnect_queue_does_not_stall_sibling_forward() {
    let mut fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_a = spawn_tcp_echo().await;
    let echo_b = spawn_tcp_echo().await;

    let down = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_b.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!down.is_error, "open failed: {}", down.text_output);
    let down_listen = down.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();
    let healthy = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_A,
            "127.0.0.1:0".to_string(),
            echo_a.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!healthy.is_error, "open failed: {}", healthy.text_output);
    let healthy_listen = healthy.structured_content["forwards"][0]["listen_endpoint"]
        .as_str()
        .unwrap()
        .to_string();

    let mut socket = tokio::net::TcpStream::connect(&healthy_listen)
        .await
        .unwrap();
    socket.write_all(b"before").await.unwrap();
    let mut buffer = [0u8; 6];
    socket.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"before");
    drop(socket);

    fixture.stop_target_proxy(1);
    fixture.drop_target_connections(1).await;
    tokio::time::sleep(Duration::from_millis(100)).await;

    let mut flooded = Vec::new();
    for _ in 0..80 {
        if let Ok(stream) = tokio::net::TcpStream::connect(&down_listen).await {
            flooded.push(stream);
        }
    }

    let mut socket = tokio::net::TcpStream::connect(&healthy_listen)
        .await
        .unwrap();
    socket.write_all(b"after").await.unwrap();
    let mut buffer = [0u8; 5];
    tokio::time::timeout(Duration::from_secs(5), socket.read_exact(&mut buffer))
        .await
        .expect("healthy C++ forward should not stall behind a reconnecting forward")
        .unwrap();
    assert_eq!(&buffer, b"after");
    drop(flooded);

    fixture.start_target_proxy(1).await;
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_close_during_connect_side_outage_releases_the_listener() {
    let mut fixture = CppMuxPairBrokerFixture::spawn().await;
    let echo_addr = spawn_tcp_echo().await;

    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            "127.0.0.1:0".to_string(),
            echo_addr.to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut socket = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    socket.write_all(b"before").await.unwrap();
    let mut echoed = [0u8; 6];
    socket.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"before");
    drop(socket);

    fixture.stop_target_proxy(1);
    fixture.drop_target_connections(1).await;

    let started = std::time::Instant::now();
    loop {
        let listed = fixture
            .client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::List {
                    listen_side: None,
                    connect_side: None,
                    forward_ids: vec![ForwardId::new(forward_id.clone())],
                },
            )
            .await
            .unwrap();
        let entry = &listed.structured_content["forwards"][0];
        if entry["phase"] == "reconnecting" {
            break;
        }
        assert!(
            started.elapsed() < Duration::from_secs(10),
            "forward did not enter reconnecting: {entry}"
        );
        tokio::time::sleep(Duration::from_millis(25)).await;
    }

    let close = fixture.close_forward(forward_id.clone()).await;
    if close.is_error {
        assert_eq!(close.structured_content["error"]["code"], "request_timeout");
    }
    let terminal_deadline = std::time::Instant::now() + Duration::from_secs(2);
    let terminal = loop {
        assert!(
            std::time::Instant::now() < terminal_deadline,
            "close owner did not finish"
        );
        let listed = fixture
            .client
            .call_tool(
                "forward_ports",
                &ForwardPortsInput::List {
                    listen_side: None,
                    connect_side: None,
                    forward_ids: vec![ForwardId::new(forward_id.clone())],
                },
            )
            .await
            .unwrap();
        if listed.structured_content["forwards"][0]["phase"] == "failed" {
            break listed;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    };
    assert_eq!(
        terminal.structured_content["forwards"][0]["error"]["code"],
        "forward_cleanup_unconfirmed"
    );

    let started = std::time::Instant::now();
    loop {
        match tokio::net::TcpListener::bind(&listen_endpoint).await {
            Ok(listener) => {
                drop(listener);
                break;
            }
            Err(_) => {
                assert!(
                    started.elapsed() < Duration::from_secs(5),
                    "listener `{listen_endpoint}` was not released after close"
                );
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
        }
    }

    fixture.start_target_proxy(1).await;
    let recovery_deadline = std::time::Instant::now() + Duration::from_secs(10);
    let recovered = loop {
        let open = fixture
            .open_forward(
                CPP_MUX_TARGET_B,
                CPP_MUX_TARGET_B,
                "127.0.0.1:0".into(),
                echo_addr.to_string(),
                ForwardPortProtocol::Tcp,
            )
            .await;
        if !open.is_error {
            break open;
        }
        assert!(
            std::time::Instant::now() < recovery_deadline,
            "recovered open failed: {}",
            open.text_output
        );
        tokio::time::sleep(Duration::from_millis(25)).await;
    };
    let listed = fixture
        .client
        .call_tool(
            "forward_ports",
            &ForwardPortsInput::List {
                listen_side: None,
                connect_side: None,
                forward_ids: vec![ForwardId::new(forward_id.clone())],
            },
        )
        .await
        .unwrap();
    assert_eq!(
        listed.structured_content["forwards"],
        terminal.structured_content["forwards"]
    );
    fixture
        .close_forward(
            recovered.structured_content["forwards"][0]["forward_id"]
                .as_str()
                .unwrap()
                .to_owned(),
        )
        .await;
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn cpp_mux_tcp_forward_reports_bind_conflict() {
    let fixture = CppMuxPairBrokerFixture::spawn().await;

    let occupied = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let occupied_addr = occupied.local_addr().unwrap();
    let open = fixture
        .open_forward(
            CPP_MUX_TARGET_A,
            CPP_MUX_TARGET_B,
            occupied_addr.to_string(),
            "127.0.0.1:9".to_string(),
            ForwardPortProtocol::Tcp,
        )
        .await;
    assert!(open.is_error, "expected occupied port failure");
    assert_eq!(open.structured_content["error"]["code"], "port_in_use");
    assert_eq!(open.structured_content["error"]["kind"], "conflict");
    assert_eq!(
        open.structured_content["error"]["details"]["address_in_use"],
        occupied_addr.to_string()
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn real_cpp_daemon_releases_listener_after_broker_crash() {
    let mut fixture = CrashableCppDaemonBrokerFixture::spawn_with_daemon_config(
        "broker_disconnect_ttl_seconds = 1\n",
    )
    .await;

    let open = fixture
        .client
        .call_tool(
            "forward_ports",
            &ForwardPortsInput::Open {
                listen_side: "builder-cpp".to_string(),
                connect_side: "local".to_string(),
                forwards: vec![remote_exec_proto::public::ForwardPortSpec {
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

    fixture.kill_broker().await;

    // Use the configured short retention, then wait for the actual socket
    // to be released rather than depending on the old hardcoded grace.
    support::wait_for_daemon_listener_rebind(&listen_endpoint, Duration::from_secs(5)).await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
#[cfg(not(windows))]
async fn cpp_forward_capability_and_tcp_smoke() {
    let fixture = CppDaemonBrokerFixture::spawn().await;

    let target_info = fixture
        .client
        .call_tool("list_targets", &serde_json::json!({}))
        .await
        .unwrap();
    assert!(
        !target_info.is_error,
        "list_targets failed: {}",
        target_info.text_output
    );
    assert_eq!(
        target_info.structured_content["targets"][0]["healthy"],
        true
    );
    assert_eq!(
        target_info.structured_content["targets"][0]["daemon_info"]["supports_port_forward"],
        true
    );
    assert!(
        target_info.structured_content["targets"][0]["daemon_info"]
            .get("port_forward_protocol_version")
            .is_none()
    );

    let echo_addr = support::spawn_tcp_echo().await;

    let open = fixture.open_tcp_forward(&echo_addr.to_string()).await;
    assert!(!open.is_error, "open failed: {}", open.text_output);
    let opened = &open.structured_content["forwards"][0];
    let forward_id = opened["forward_id"].as_str().unwrap().to_string();
    let listen_endpoint = opened["listen_endpoint"].as_str().unwrap().to_string();

    let mut stream = tokio::net::TcpStream::connect(&listen_endpoint)
        .await
        .unwrap();
    stream.write_all(b"cpp-forward").await.unwrap();
    let mut echoed = [0u8; 11];
    stream.read_exact(&mut echoed).await.unwrap();
    assert_eq!(&echoed, b"cpp-forward");

    let close = fixture.close_forward(forward_id).await;
    assert!(!close.is_error, "close failed: {}", close.text_output);
    assert_eq!(close.structured_content["forwards"][0]["phase"], "closed");
    fixture.shutdown().await;
}

fn exec_request(cmd: &str) -> ExecCommandInput {
    ExecCommandInput {
        target: "builder-cpp".to_string(),
        cmd: cmd.to_string(),
        workdir: None,
        shell: Some(test_shell().to_string()),
        tty: false,
        yield_time_ms: Some(1),
        max_output_tokens: None,
        login: Some(false),
    }
}

fn poll_request(session_id: &str) -> WriteStdinInput {
    WriteStdinInput {
        session_id: session_id.to_string(),
        chars: Some(String::new()),
        yield_time_ms: Some(1),
        max_output_tokens: None,
        pty_size: None,
        target: None,
    }
}

#[cfg(windows)]
fn session_limit_command(label: &str) -> String {
    format!("echo {label} & ping -n 30 127.0.0.1 >nul")
}

#[cfg(not(windows))]
fn session_limit_command(label: &str) -> String {
    format!("printf {label}; sleep 30")
}

#[cfg(windows)]
fn test_shell() -> &'static str {
    "cmd.exe"
}

#[cfg(not(windows))]
fn test_shell() -> &'static str {
    "/bin/sh"
}
