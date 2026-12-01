use remote_exec_mux::read_frame;
use remote_exec_mux::write_message;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::wire_contract::{
    DatagramHeader, ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister,
    ForwardRegisterAck, ForwardRemove, ForwardRemoveAck, ForwardRole,
};
use remote_exec_test_support::wire;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream, UdpSocket};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn free_port() -> u16 {
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    listener.local_addr().unwrap().port()
}

fn free_udp_port() -> u16 {
    let socket = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    socket.local_addr().unwrap().port()
}

async fn register(
    mux: &mut support::mux_client::TestMux,
    role: ForwardRole,
    protocol: ForwardProtocol,
    listen_endpoint: String,
    connect_endpoint: String,
) {
    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        forward_id: "fwd-test".to_string(),
        role,
        protocol,
        listen_endpoint,
        connect_endpoint,
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert_eq!(ack.forward_id, "fwd-test");
    assert!(ack.error.is_none(), "{:?}", ack.error);
}

async fn remove(mux: &mut support::mux_client::TestMux) {
    mux.send_control::<msg::ForwardRemove>(&ForwardRemove {
        forward_id: "fwd-test".into(),
    })
    .await;
    let ack: ForwardRemoveAck = mux.read_control::<msg::ForwardRemoveAck>().await;
    assert_eq!(ack.forward_id, "fwd-test");
}

async fn dial(mux: &support::mux_client::TestMux) -> remote_exec_mux::MuxStream {
    let mut stream = mux.open_stream().await.unwrap();
    write_message::<msg::ForwardDial>(
        &mut stream,
        &ForwardDial {
            forward_id: "fwd-test".into(),
            stream_seq: 1,
            peer: String::new(),
        },
    )
    .await
    .unwrap();
    stream
}

async fn send_datagram(stream: &mut remote_exec_mux::MuxStream, peer: &str, bytes: &[u8]) {
    write_message::<msg::DatagramHeader>(
        stream,
        &DatagramHeader {
            peer: peer.into(),
            length: bytes.len() as u32,
        },
    )
    .await
    .unwrap();
    remote_exec_mux::write_frame(stream, MessageKind::RawData, bytes)
        .await
        .unwrap();
}

#[tokio::test]
async fn reusing_a_forward_id_with_different_settings_preserves_the_listener() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mut mux = fixture.connect_mux().await;
    let original = ForwardRegister {
        forward_id: "fwd-test".into(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: "127.0.0.1:0".into(),
        connect_endpoint: "127.0.0.1:1234".into(),
    };
    mux.send_control::<msg::ForwardRegister>(&original).await;
    let active: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert!(active.error.is_none());
    for (protocol, connect_endpoint) in [
        (ForwardProtocol::Udp, "127.0.0.1:1234"),
        (ForwardProtocol::Tcp, "127.0.0.1:4321"),
    ] {
        let changed = ForwardRegister {
            protocol,
            connect_endpoint: connect_endpoint.into(),
            ..original.clone()
        };
        mux.send_control::<msg::ForwardRegister>(&changed).await;
        let rejected: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
        assert_eq!(rejected.error.unwrap().code, "forward_already_attached");
    }
    mux.send_control::<msg::ForwardRegister>(&original).await;
    let repeated: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert_eq!(repeated, active);
    remove(&mut mux).await;
}

#[tokio::test]
async fn tcp_forward_relays_through_both_daemon_roles() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let connect_minor = connect_mux.welcome.protocol_minor;
    let listen_minor = listen_mux.welcome.protocol_minor;
    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut accepted = inbound
            .recv()
            .await
            .expect("forward accept stream")
            .with_protocol_minor(listen_minor);
        let (kind, body) = read_frame(&mut accepted).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let accept: ForwardAccept = wire::decode(&body, accepted.protocol_minor()).unwrap();
        assert_eq!(accept.forward_id, "fwd-test");

        let mut dialed = connect_client
            .open_stream()
            .await
            .unwrap()
            .with_protocol_minor(connect_minor);
        write_message::<msg::ForwardDial>(
            &mut dialed,
            &ForwardDial {
                forward_id: accept.forward_id,
                stream_seq: accept.stream_seq,
                peer: accept.peer,
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
    });

    let mut socket = TcpStream::connect(listen_endpoint).await.unwrap();
    socket.write_all(b"hello-forward").await.unwrap();
    let mut buffer = [0u8; 13];
    socket.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"hello-forward");

    drop(socket);
    relay.abort();
}

#[tokio::test]
async fn udp_forward_relays_datagrams_and_replies() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_udp_echo().await;
    let port = free_udp_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let connect_minor = connect_mux.welcome.protocol_minor;
    let listen_minor = listen_mux.welcome.protocol_minor;
    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut listen_stream = inbound
            .recv()
            .await
            .expect("UDP forward stream")
            .with_protocol_minor(listen_minor);
        let (kind, body) = read_frame(&mut listen_stream).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let _: ForwardAccept = wire::decode(&body, listen_stream.protocol_minor()).unwrap();

        let mut connect_stream = connect_client
            .open_stream()
            .await
            .unwrap()
            .with_protocol_minor(connect_minor);
        write_message::<msg::ForwardDial>(
            &mut connect_stream,
            &ForwardDial {
                forward_id: "fwd-test".to_string(),
                stream_seq: 0,
                peer: String::new(),
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut listen_stream, &mut connect_stream).await;
    });

    let client = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    client
        .send_to(b"udp-forward", listen_endpoint.as_str())
        .await
        .unwrap();
    let mut buffer = [0u8; 32];
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        client.recv_from(&mut buffer),
    )
    .await
    .expect("UDP reply timed out")
    .unwrap();
    assert_eq!(&buffer[..length], b"udp-forward");

    relay.abort();
}

#[tokio::test]
async fn tcp_forward_rejects_streams_at_the_daemon_limit() {
    let listen_fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[port_forward_limits]\nmax_active_tcp_streams = 1\n",
    )
    .await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let connect_minor = connect_mux.welcome.protocol_minor;
    let listen_minor = listen_mux.welcome.protocol_minor;
    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        while let Some(accepted) = inbound.recv().await {
            let mut accepted = accepted.with_protocol_minor(listen_minor);
            let (kind, body) = read_frame(&mut accepted).await.unwrap();
            assert_eq!(kind, MessageKind::ForwardAccept);
            let accept: ForwardAccept = wire::decode(&body, accepted.protocol_minor()).unwrap();
            let mut dialed = connect_client
                .open_stream()
                .await
                .unwrap()
                .with_protocol_minor(connect_minor);
            write_message::<msg::ForwardDial>(
                &mut dialed,
                &ForwardDial {
                    forward_id: accept.forward_id,
                    stream_seq: accept.stream_seq,
                    peer: accept.peer,
                },
            )
            .await
            .unwrap();
            tokio::spawn(async move {
                let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
            });
        }
    });

    let mut first = TcpStream::connect(&listen_endpoint).await.unwrap();
    first.write_all(b"one").await.unwrap();
    let mut buffer = [0u8; 3];
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.read_exact(&mut buffer),
    )
    .await
    .expect("first stream should relay")
    .unwrap();
    assert_eq!(&buffer, b"one");

    let mut rejected = TcpStream::connect(&listen_endpoint).await.unwrap();
    let _ = rejected.write_all(b"two").await;
    let mut byte = [0u8; 1];
    match tokio::time::timeout(std::time::Duration::from_secs(2), rejected.read(&mut byte)).await {
        Ok(Ok(0)) | Ok(Err(_)) => {}
        Ok(Ok(read)) => panic!("stream over the daemon limit relayed {read} bytes"),
        Err(_) => panic!("stream over the daemon limit was not rejected"),
    }

    first.write_all(b"ok!").await.unwrap();
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.read_exact(&mut buffer),
    )
    .await
    .unwrap()
    .unwrap();
    assert_eq!(&buffer, b"ok!");
    drop(first);
    let mut recovered = false;
    for _ in 0..40 {
        let Ok(mut stream) = TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"three").await.is_err() {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        }
        let mut buffer = [0u8; 5];
        match tokio::time::timeout(
            std::time::Duration::from_millis(500),
            stream.read_exact(&mut buffer),
        )
        .await
        {
            Ok(Ok(_)) if &buffer == b"three" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(std::time::Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "stream capacity did not return after the relay closed"
    );
    relay.abort();
}

#[tokio::test]
async fn udp_forward_reuses_bounded_peer_capacity_for_new_addresses() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon_with_extra_config(
        "builder-b",
        "[port_forward_limits]\nmax_udp_binds = 1\n",
    )
    .await;
    let echo = support::spawn_udp_echo().await;
    let port = free_udp_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let connect_minor = connect_mux.welcome.protocol_minor;
    let listen_minor = listen_mux.welcome.protocol_minor;
    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut listen_stream = inbound
            .recv()
            .await
            .expect("UDP forward stream")
            .with_protocol_minor(listen_minor);
        let (kind, body) = read_frame(&mut listen_stream).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let _: ForwardAccept = wire::decode(&body, listen_stream.protocol_minor()).unwrap();

        let mut connect_stream = connect_client
            .open_stream()
            .await
            .unwrap()
            .with_protocol_minor(connect_minor);
        write_message::<msg::ForwardDial>(
            &mut connect_stream,
            &ForwardDial {
                forward_id: "fwd-test".to_string(),
                stream_seq: 0,
                peer: String::new(),
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut listen_stream, &mut connect_stream).await;
    });

    let first = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    first
        .send_to(b"peer-one", listen_endpoint.as_str())
        .await
        .unwrap();
    let mut buffer = [0u8; 32];
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.recv_from(&mut buffer),
    )
    .await
    .expect("first UDP peer should relay")
    .unwrap();
    assert_eq!(&buffer[..length], b"peer-one");

    let second = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    second
        .send_to(b"peer-two", listen_endpoint.as_str())
        .await
        .unwrap();
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        second.recv_from(&mut buffer),
    )
    .await
    .expect("new peer should replace the least recently used mapping")
    .unwrap();
    assert_eq!(&buffer[..length], b"peer-two");

    first
        .send_to(b"peer-one-again", listen_endpoint.as_str())
        .await
        .unwrap();
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.recv_from(&mut buffer),
    )
    .await
    .expect("evicted UDP peer should be able to establish a new mapping")
    .unwrap();
    assert_eq!(&buffer[..length], b"peer-one-again");

    relay.abort();
}

#[tokio::test]
async fn tcp_forward_rejects_streams_at_the_connect_daemon_limit() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon_with_extra_config(
        "builder-b",
        "[port_forward_limits]\nmax_active_tcp_streams = 1\n",
    )
    .await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let connect_minor = connect_mux.welcome.protocol_minor;
    let listen_minor = listen_mux.welcome.protocol_minor;
    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        while let Some(accepted) = inbound.recv().await {
            let mut accepted = accepted.with_protocol_minor(listen_minor);
            let (kind, body) = read_frame(&mut accepted).await.unwrap();
            assert_eq!(kind, MessageKind::ForwardAccept);
            let accept: ForwardAccept = wire::decode(&body, accepted.protocol_minor()).unwrap();
            let mut dialed = connect_client
                .open_stream()
                .await
                .unwrap()
                .with_protocol_minor(connect_minor);
            write_message::<msg::ForwardDial>(
                &mut dialed,
                &ForwardDial {
                    forward_id: accept.forward_id,
                    stream_seq: accept.stream_seq,
                    peer: accept.peer,
                },
            )
            .await
            .unwrap();
            tokio::spawn(async move {
                let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
            });
        }
    });

    let mut first = TcpStream::connect(&listen_endpoint).await.unwrap();
    first.write_all(b"one").await.unwrap();
    let mut buffer = [0u8; 3];
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.read_exact(&mut buffer),
    )
    .await
    .expect("first stream should relay")
    .unwrap();
    assert_eq!(&buffer, b"one");

    let mut rejected = TcpStream::connect(&listen_endpoint).await.unwrap();
    let _ = rejected.write_all(b"two").await;
    let mut byte = [0u8; 1];
    match tokio::time::timeout(std::time::Duration::from_secs(2), rejected.read(&mut byte)).await {
        Ok(Ok(0)) | Ok(Err(_)) => {}
        Ok(Ok(read)) => panic!("connect-side stream over the daemon limit relayed {read} bytes"),
        Err(_) => panic!("connect-side stream over the daemon limit was not rejected"),
    }

    drop(first);
    let mut recovered = false;
    for _ in 0..40 {
        let Ok(mut stream) = TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"three").await.is_err() {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        }
        let mut buffer = [0u8; 5];
        match tokio::time::timeout(
            std::time::Duration::from_millis(500),
            stream.read_exact(&mut buffer),
        )
        .await
        {
            Ok(Ok(_)) if &buffer == b"three" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(std::time::Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "connect-side stream capacity did not return after the relay closed"
    );
    relay.abort();
}

#[tokio::test]
async fn tcp_forward_register_reports_bind_conflict() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let occupied = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let endpoint = occupied.local_addr().unwrap().to_string();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        forward_id: "fwd-conflict".to_string(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: endpoint.clone(),
        connect_endpoint: "127.0.0.1:9".to_string(),
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert_eq!(ack.forward_id, "fwd-conflict");
    let error = ack.error.expect("bind conflict should fail");
    assert_eq!(error.kind, "conflict");
    assert_eq!(error.code, "port_in_use");
    let system = error
        .system
        .expect("bind conflict should carry system context");
    assert_eq!(system.endpoint.as_deref(), Some(endpoint.as_str()));
    assert_eq!(system.kind, "address_in_use");
    assert!(system.os_code.is_some());
    assert!(error.message.is_empty());
    #[cfg(unix)]
    assert_eq!(
        error
            .details
            .get("native_error_domain")
            .and_then(|value| value.as_str()),
        Some("errno")
    );
}

#[tokio::test]
async fn tcp_forward_register_reports_unresolvable_endpoint() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let endpoint = "does-not-exist.invalid:12345".to_string();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        forward_id: "fwd-unresolved".to_string(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: endpoint.clone(),
        connect_endpoint: "127.0.0.1:9".to_string(),
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    let error = ack.error.expect("unresolvable endpoint should fail");
    assert_eq!(error.kind, "not_found");
    assert_eq!(error.code, "unknown_endpoint");
    let system = error
        .system
        .expect("resolution failure should carry system context");
    assert_eq!(system.endpoint.as_deref(), Some(endpoint.as_str()));
    assert!(!system.kind.is_empty());
    assert!(
        error
            .details
            .get("native_message")
            .and_then(|value| value.as_str())
            .is_some_and(|text| !text.is_empty())
    );
}

#[tokio::test]
async fn forward_quota_exhaustion_reports_broker_scope() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_forward_streams_per_broker = 1\n",
    )
    .await;
    let echo = support::spawn_tcp_echo().await;
    let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let listen_endpoint = format!("127.0.0.1:{}", free_port());

    register(
        &mut mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        forward_id: "fwd-over-quota".to_string(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: format!("127.0.0.1:{}", free_port()),
        connect_endpoint: echo.to_string(),
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    let error = ack.error.expect("second forward should exceed quota");
    assert_eq!(error.code, "forward_limit_exceeded");
    let quota = error
        .quota
        .expect("forward limit should carry quota context");
    assert_eq!(quota.scope, "broker");
    assert_eq!(quota.resource, "forward_streams");
    assert_eq!(quota.same_owner_sessions, None);
    assert!(error.details.is_empty());
}

#[tokio::test]
async fn listener_survives_a_broker_reconnect_within_the_grace_window() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let echo = support::spawn_tcp_echo().await;
    let registration = ForwardRegister {
        forward_id: "fwd-grace".to_string(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: "127.0.0.1:0".to_string(),
        connect_endpoint: echo.to_string(),
    };

    let bound = {
        let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
        mux.send_control::<msg::ForwardRegister>(&registration)
            .await;
        let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
        assert!(ack.error.is_none(), "{:?}", ack.error);
        let bound = ack.listen_endpoint.expect("bound listen endpoint");
        drop(mux);
        bound
    };

    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
    let probe = tokio::time::timeout(
        std::time::Duration::from_secs(1),
        TcpStream::connect(&bound),
    )
    .await
    .expect("listener should remain bound during the grace window")
    .expect("listener should accept a connection during the grace window");
    drop(probe);

    let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        listen_endpoint: bound.clone(),
        ..registration
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert!(ack.error.is_none(), "{:?}", ack.error);
    assert_eq!(ack.listen_endpoint.as_deref(), Some(bound.as_str()));
}

#[tokio::test]
async fn reconnected_owner_does_not_renew_an_unclaimed_listener_past_its_configured_ttl() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "broker_disconnect_ttl_seconds = 1\nmax_forward_streams_per_broker = 1\n",
    )
    .await;
    let mut first = support::mux_client::connect(fixture.addr, "unclaimed-forward").await;
    first
        .send_control::<msg::ForwardRegister>(&ForwardRegister {
            forward_id: "orphan".into(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: "127.0.0.1:0".into(),
            connect_endpoint: "127.0.0.1:9".into(),
        })
        .await;
    let ack: ForwardRegisterAck = first.read_control::<msg::ForwardRegisterAck>().await;
    assert!(ack.error.is_none(), "{:?}", ack.error);
    let bound = ack.listen_endpoint.unwrap();
    // Replacement keeps the resource owner alive, but never claims this ID.
    let mut replacement = support::mux_client::connect(fixture.addr, "unclaimed-forward").await;
    first.client.close();
    assert!(TcpListener::bind(&bound).await.is_err());
    tokio::time::timeout(Duration::from_secs(4), async {
        loop {
            if let Ok(listener) = TcpListener::bind(&bound).await {
                drop(listener);
                break;
            }
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    })
    .await
    .expect("detached expiry must run even though the owner reconnected");
    // Actual listener cleanup returns its slot to the same still-connected owner.
    replacement
        .send_control::<msg::ForwardRegister>(&ForwardRegister {
            forward_id: "replacement".into(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: bound.clone(),
            connect_endpoint: "127.0.0.1:9".into(),
        })
        .await;
    let ack: ForwardRegisterAck = replacement.read_control::<msg::ForwardRegisterAck>().await;
    assert!(ack.error.is_none(), "{:?}", ack.error);
    assert_eq!(ack.listen_endpoint, Some(bound));
}

#[tokio::test]
async fn udp_payload_is_delivered_only_after_a_complete_matching_frame() {
    use remote_exec_proto::wire_contract::DatagramHeader;
    use std::time::Duration;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = mux.open_stream().await.unwrap();
    support::mux_client::write_fragmented_frame::<msg::ForwardDial>(
        &mut stream,
        &ForwardDial {
            forward_id: "fwd-test".into(),
            stream_seq: 0,
            peer: "".into(),
        },
    )
    .await;
    let data = [b'x'; 130];
    support::mux_client::write_fragmented_frame::<msg::DatagramHeader>(
        &mut stream,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: data.len() as u32,
        },
    )
    .await;
    let payload = remote_exec_proto::envelope::encode_frame(MessageKind::RawData, &data).unwrap();
    stream
        .write_all(&payload[..payload.len() - 1])
        .await
        .unwrap();
    let mut received = [0u8; 256];
    assert!(
        tokio::time::timeout(
            Duration::from_millis(20),
            destination.recv_from(&mut received)
        )
        .await
        .is_err()
    );
    mux.assert_alive().await;
    stream
        .write_all(&payload[payload.len() - 1..])
        .await
        .unwrap();
    let (length, _) =
        tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut received))
            .await
            .unwrap()
            .unwrap();
    assert_eq!(&received[..length], &data);
    // A declared-length mismatch is a stream error, not a shorter UDP datagram.
    write_message::<msg::DatagramHeader>(
        &mut stream,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: 4,
        },
    )
    .await
    .unwrap();
    remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, b"bad")
        .await
        .unwrap();
    assert!(
        tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream))
            .await
            .unwrap()
            .is_err()
    );
    assert!(
        tokio::time::timeout(
            Duration::from_millis(20),
            destination.recv_from(&mut received)
        )
        .await
        .is_err()
    );
    // The registration remains usable on a clean stream, including empty UDP.
    let mut resumed = mux.open_stream().await.unwrap();
    write_message::<msg::ForwardDial>(
        &mut resumed,
        &ForwardDial {
            forward_id: "fwd-test".into(),
            stream_seq: 1,
            peer: "".into(),
        },
    )
    .await
    .unwrap();
    write_message::<msg::DatagramHeader>(
        &mut resumed,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: 0,
        },
    )
    .await
    .unwrap();
    remote_exec_mux::write_frame(&mut resumed, MessageKind::RawData, b"")
        .await
        .unwrap();
    let (length, _) =
        tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut received))
            .await
            .unwrap()
            .unwrap();
    assert_eq!(length, 0);
    mux.assert_alive().await;
}

#[tokio::test]
async fn remove_ack_closes_an_active_tcp_connector_lane() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let destination = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-remove-tcp").await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = dial(&mux).await;
    let (mut socket, _) = tokio::time::timeout(Duration::from_secs(5), destination.accept())
        .await
        .unwrap()
        .unwrap();
    stream.write_all(b"active").await.unwrap();
    let mut bytes = [0u8; 6];
    tokio::time::timeout(Duration::from_secs(5), socket.read_exact(&mut bytes))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(&bytes, b"active");
    remove(&mut mux).await;
    assert_eq!(
        tokio::time::timeout(Duration::from_secs(1), socket.read(&mut bytes))
            .await
            .unwrap()
            .unwrap(),
        0
    );
    match tokio::time::timeout(Duration::from_secs(1), stream.read(&mut bytes))
        .await
        .unwrap()
    {
        Ok(0) | Err(_) => {}
        Ok(length) => panic!("removed TCP lane still delivered {length} bytes"),
    }
    mux.assert_alive().await;
}

#[tokio::test]
async fn remove_ack_drops_udp_connector_peer_sockets_and_resets_the_lane() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-remove-udp").await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = dial(&mux).await;
    send_datagram(&mut stream, "peer", b"active").await;
    let mut bytes = [0u8; 32];
    let (length, peer) =
        tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut bytes))
            .await
            .unwrap()
            .unwrap();
    assert_eq!(&bytes[..length], b"active");
    remove(&mut mux).await;
    UdpSocket::bind(peer)
        .await
        .expect("Remove ACK must follow actual peer socket release");
    assert!(
        tokio::time::timeout(Duration::from_secs(1), read_frame(&mut stream))
            .await
            .unwrap()
            .is_err()
    );
    mux.assert_alive().await;
}

#[tokio::test]
async fn udp_peer_eviction_prefers_the_least_recently_used_peer() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[port_forward_limits]\nmax_udp_binds = 2\n",
    )
    .await;
    let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut mux = fixture.connect_mux().await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = dial(&mux).await;
    let mut addresses = std::collections::HashMap::new();
    for peer in ["a", "b", "a", "c", "a"] {
        send_datagram(&mut stream, peer, peer.as_bytes()).await;
        let mut byte = [0];
        let (len, addr) =
            tokio::time::timeout(Duration::from_secs(3), destination.recv_from(&mut byte))
                .await
                .unwrap()
                .unwrap();
        assert_eq!(&byte[..len], peer.as_bytes());
        if let Some(previous) = addresses.insert(peer, addr) {
            assert_eq!(
                addr, previous,
                "recently touched peer must retain its socket"
            );
        }
        if peer == "c" && addresses["b"] != addr {
            UdpSocket::bind(addresses["b"])
                .await
                .expect("B's socket must be released");
        }
    }
    remove(&mut mux).await;
}

#[tokio::test]
async fn udp_lru_releases_evicted_return_sockets_and_keeps_admitting_new_peers() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[port_forward_limits]\nmax_udp_binds = 1\n",
    )
    .await;
    let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-lru").await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = dial(&mux).await;
    let mut previous = None;
    let mut bytes = [0u8; 32];
    for sequence in 0..4 {
        let peer = format!("peer-{sequence}");
        send_datagram(&mut stream, &peer, b"request").await;
        let (length, socket) =
            tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut bytes))
                .await
                .unwrap()
                .unwrap();
        assert_eq!(&bytes[..length], b"request");
        if let Some(previous) = previous {
            if previous != socket {
                UdpSocket::bind(previous)
                    .await
                    .expect("eviction must drop the old return-path socket");
            }
            // The OS may immediately reuse the evicted port for the new peer.
        }
        destination.send_to(b"reply", socket).await.unwrap();
        let (kind, body) = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(kind, MessageKind::DatagramHeader);
        assert_eq!(
            wire::decode::<DatagramHeader>(&body, stream.protocol_minor())
                .unwrap()
                .peer,
            peer
        );
        let (kind, body) = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(kind, MessageKind::RawData);
        assert_eq!(body, b"reply");
        previous = Some(socket);
    }
    remove(&mut mux).await;
    UdpSocket::bind(previous.unwrap())
        .await
        .expect("removal must release the last peer");
}

#[tokio::test]
async fn remove_ack_releases_a_bound_listener_for_immediate_rebind() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mut mux = support::mux_client::connect(fixture.addr, "broker-remove-listener").await;
    mux.send_control::<msg::ForwardRegister>(&ForwardRegister {
        forward_id: "fwd-test".into(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: "127.0.0.1:0".into(),
        connect_endpoint: "127.0.0.1:12345".into(),
    })
    .await;
    let ack: ForwardRegisterAck = mux.read_control::<msg::ForwardRegisterAck>().await;
    assert!(ack.error.is_none());
    let bound = ack.listen_endpoint.unwrap();
    remove(&mut mux).await;
    TcpListener::bind(bound)
        .await
        .expect("Remove ACK must follow listener socket release");
}
